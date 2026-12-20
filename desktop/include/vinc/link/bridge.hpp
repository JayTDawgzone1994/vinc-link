#pragma once

#include <vinc/link/endpoint.hpp>
#include <vinc/module/context.hpp>

#include <algorithm>
#include <array>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace vinc::link::desktop {

// The device route index refers to the approved Route array for this UID.
// The local Topic is independent of the device's wire name.
struct Binding {
    Uid uid;
    std::size_t route;
    std::string local_topic;
};

struct Origin {
    Uid uid;
    std::uint64_t boot;
    Session session;
    std::uint32_t stream;
    std::uint32_t publisher;
    std::uint64_t source_seq;
    std::uint64_t received_ms;
    std::uint64_t generation;
};

enum class Block { None, InvalidBinding, Duplicate, Schema, Conflict, Exhausted };
enum class Change { Applied, PendingCommit };

struct Status {
    Block blocked{};
    bool authorized = false;
    bool confirmed = false;
    bool committing = false;
    bool retiring = false;
    std::size_t readers = 0;
    std::uint64_t generation = 1;
    std::uint64_t local_publisher = 0;
    std::uint64_t committed = 0;
    std::uint64_t superseded = 0;
    std::uint64_t discarded = 0;
    std::uint64_t query_errors = 0;
    std::uint64_t bus_errors = 0;
    std::optional<Error> last_error;
    std::optional<Origin> last_commit;
};

// One Link owner calls Bridge::advance/disconnect. One independent Bus owner
// per mapping services Context, loans and close. Authorization can change on
// either thread. No Context, Publisher or application call runs under mutex_.
class Destination {
    friend class Bridge;
    friend class Deployment;

public:
    const Binding binding;

    // An admitted Bus commit has sole ownership of the old generation.
    // Do not report a completed revocation before its actual outcome is known.
    Change authorize(bool allowed) {
        std::lock_guard lock(mutex_);
        requested_ = allowed;
        if (status_.authorized && !allowed) {
            invalidate_locked(true);
        }

        if (status_.retiring) {
            return Change::PendingCommit;
        }
        status_.authorized = allowed;
        return Change::Applied;
    }

    Status status() const {
        std::lock_guard lock(mutex_);
        return status_;
    }

protected:
    Destination(Binding source, std::uint64_t schema, bool supported)
        : binding(std::move(source)), schema_(schema) {
        const auto& topic = binding.local_topic;
        if (!supported || binding.uid == Uid{} || topic.empty() || topic.front() == '@' ||
            topic.find('.') != std::string::npos || topic.find('\0') != std::string::npos) {
            status_.blocked = Block::InvalidBinding;
        }
    }

    ~Destination() = default;

    struct Candidate {
        Origin origin;
        std::size_t size;
        std::array<std::uint8_t, wire_max_body> body;
    };

    // A failed paged query supplies no partial demand. Keep the last decision,
    // but never recreate a Publisher using an unconfirmed topology.
    Result<void> query(Context& context, MID owner, Deadline deadline, bool registered) {
        const auto readers = context.subscribers_info(binding.local_topic, deadline);
        if (!readers) {
            return query_failure(readers.error());
        }

        const auto info = context.inspect_topic(binding.local_topic, deadline);
        if (!info) {
            return query_failure(info.error());
        }

        std::lock_guard lock(mutex_);
        if (disabled_locked()) {
            return {};
        }

        std::uint64_t local_id = 0;
        bool conflict = registered;
        if (*info) {
            const auto& topic = **info;
            const auto& sources = topic.publishers;
            if (registered && sources.size() == 1 && sources.front().owner == owner) {
                local_id = sources.front().id;
                conflict = status_.local_publisher != 0 && local_id != status_.local_publisher;
            } else {
                conflict = registered || !sources.empty();
            }

            conflict = conflict || topic.schema != schema_;
        }

        const bool lost_demand = status_.readers != 0 && readers->empty();
        if (lost_demand || (conflict && status_.blocked != Block::Conflict)) {
            invalidate_locked(true);
        }

        if (!disabled_locked()) {
            status_.blocked = conflict ? Block::Conflict : Block::None;
        }

        status_.confirmed = true;
        status_.readers = readers->size();
        status_.local_publisher = local_id;
        return {};
    }

    std::optional<Candidate> take(std::uint64_t registered_generation) {
        std::lock_guard lock(mutex_);
        // Invalidation may race a Context query. Leave a newer candidate for
        // the next cycle while the Bus owner closes the previous Publisher.
        if (!eligible_locked() || (registered_generation && registered_generation != status_.generation)) {
            return {};
        }

        return std::exchange(pending_, std::nullopt);
    }

    // The last check is after the (potentially unbounded) Writer reservation
    // and conversion. A commit admitted here owns the ordering until finish().
    // A concurrent withdrawal drops queued work immediately and must observe
    // !committing before claiming the earlier commit has finished.
    bool begin_commit(const Candidate& candidate) {
        std::lock_guard lock(mutex_);
        if (candidate.origin.generation != status_.generation || !eligible_locked()) {
            ++status_.discarded;
            return false;
        }

        status_.committing = true;
        return true;
    }

    void finish(const Origin& origin, const Result<void>& result) {
        std::lock_guard lock(mutex_);
        status_.committing = false;
        if (result) {
            status_.last_commit = origin;
            ++status_.committed;
        } else {
            record_error_locked(result.error());
        }
        if (status_.retiring) {
            status_.retiring = false;
            invalidate_locked(false);
            status_.authorized = requested_;
        }
    }

    void bus_error(const Error& error) {
        std::lock_guard lock(mutex_);
        record_error_locked(error);
    }

    void closed() {
        std::lock_guard lock(mutex_);
        status_.local_publisher = 0;
    }

    bool disabled() const {
        std::lock_guard lock(mutex_);
        return disabled_locked();
    }

private:
    const std::uint64_t schema_;
    mutable std::mutex mutex_;
    Status status_;
    bool requested_ = false;
    bool cancel_ = false;
    std::optional<Candidate> pending_;

    bool disabled_locked() const {
        return status_.blocked != Block::None && status_.blocked != Block::Conflict;
    }

    bool eligible_locked() const {
        return !cancel_ && !status_.retiring && status_.authorized && status_.confirmed &&
               status_.readers != 0 && status_.blocked == Block::None;
    }

    void record_error_locked(const Error& error) {
        ++status_.bus_errors;
        status_.last_error = error;
    }

    Result<void> query_failure(const Error& error) {
        std::lock_guard lock(mutex_);
        ++status_.query_errors;
        status_.last_error = error;
        status_.confirmed = false;
        discard_locked();
        return std::unexpected(error);
    }

    void discard_locked() {
        if (pending_) {
            ++status_.discarded;
            pending_.reset();
        }
    }

    void invalidate_locked(bool cancel) {
        cancel_ = cancel_ || cancel;
        discard_locked();
        if (status_.committing) {
            status_.retiring = true;
            return;
        }
        if (status_.generation == std::numeric_limits<std::uint64_t>::max()) {
            status_.blocked = Block::Exhausted;
            return;
        }

        ++status_.generation;
    }

    void withdraw() {
        std::lock_guard lock(mutex_);
        invalidate_locked(false);
    }

    void receive(const Delivery& sample) {
        std::lock_guard lock(mutex_);
        if (!eligible_locked() || sample.size > wire_max_body) {
            ++status_.discarded;
            return;
        }

        if (pending_) {
            ++status_.superseded;
        }

        auto& next = pending_.emplace();
        next.origin = {sample.uid, sample.boot, sample.session, sample.stream, sample.publisher,
                       sample.source_seq, sample.received_ms, status_.generation};
        next.size = sample.size;
        std::copy_n(sample.body, sample.size, next.body.begin());
    }

    void sync(Endpoint& host) {
        // Do not hold the mutex across demand(): it can invoke withdraw().
        bool cancel;
        bool allowed;
        bool wanted;
        {
            std::lock_guard lock(mutex_);
            cancel = std::exchange(cancel_, false);
            allowed = status_.authorized && !status_.retiring && status_.blocked == Block::None;
            wanted = status_.readers != 0;
        }

        // Reauthorization between ticks must not erase an earlier revocation.
        if (cancel) {
            host.demand(binding.route, false, false);
        }

        host.demand(binding.route, wanted, allowed);
    }
};

template<message_bus::Message Message>
class Mapping final : public Destination {
public:
    using Convert = std::function<Result<void>(std::span<const std::uint8_t>, Message&)>;

    // A committed sample has to remain readable until the route is retired.
    // The converter borrows the input and the reserved message for this call.
    Mapping(Binding source, Convert convert, message_bus::PublisherOptions options = {})
        : Destination(std::move(source), Message::schema().hash,
                      convert && options.allocation == message_bus::Allocation::Eager),
          convert_(std::move(convert)), options_(options) {}

    // Call regularly on the Bus owner, including while there is no Publisher.
    // Reuse one finite absolute deadline for all read-only queries in a
    // cycle. Advertise, Writer reservation and close obey their own SDK
    // waiting rules. The Link owner must never wait for this method.
    Result<void> service(Context& context, MID owner, Deadline deadline) {
        auto retired = close_if_retired();
        if (!retired || disabled()) {
            return retired;
        }

        auto checked = query(context, owner, deadline, publisher_.has_value());
        if (!checked) {
            auto cleanup = close_if_retired();
            return cleanup ? checked : cleanup;
        }

        auto candidate = take(publisher_generation_);
        if (!candidate) {
            return close_if_retired();
        }

        if (!publisher_) {
            auto registered = context.advertise<Message>(binding.local_topic, options_);
            if (!registered) {
                bus_error(registered.error());
                return std::unexpected(registered.error());
            }

            publisher_.emplace(std::move(*registered));
            publisher_generation_ = candidate->origin.generation;
            // Another local source may have appeared during registration.
            checked = query(context, owner, deadline, true);
            if (!checked || status().blocked != Block::None) {
                auto closed = close();
                return checked ? closed : checked;
            }
        }

        return publish(*candidate);
    }

    // Bus owner only. Revoke and stop the Link owner before final shutdown.
    Result<void> close() {
        if (!publisher_) {
            return {};
        }

        auto result = publisher_->close();
        publisher_.reset();
        publisher_generation_ = 0;
        closed();
        if (!result) {
            bus_error(result.error());
        }

        return result;
    }

private:
    Convert convert_;
    message_bus::PublisherOptions options_;
    std::optional<message_bus::Publisher<Message>> publisher_;
    std::uint64_t publisher_generation_ = 0;

    Result<void> close_if_retired() {
        const auto current = status();
        if (publisher_ && (publisher_generation_ != current.generation || current.blocked != Block::None)) {
            return close();
        }

        return {};
    }

    Result<void> publish(const Candidate& candidate) {
        auto loan = publisher_->get_next();
        if (!loan) {
            bus_error(loan.error());
            return std::unexpected(loan.error());
        }

        if (!loan->available()) {
            return close();
        }

        const auto body = std::span(candidate.body).first(candidate.size);
        auto converted = convert_(body, **loan);
        if (!converted) {
            bus_error(converted.error());
            // Dropping a WriteLoan leaves an outstanding reservation. The
            // Publisher must be retired on all paths that cannot commit it.
            auto cleanup = close();
            return cleanup ? converted : cleanup;
        }

        if (!begin_commit(candidate)) {
            return close();
        }

        auto result = publisher_->commit(*loan);
        finish(candidate.origin, result);
        if (!result) {
            auto cleanup = close();
            return cleanup ? result : cleanup;
        }

        return close_if_retired();
    }
};

// Construct once, before starting any workers. The application retains all
// mappings and their non-null pointer array for the lifetime of every Bridge.
class Deployment {
    friend class Bridge;
    std::span<Destination* const> mappings_;

public:
    explicit Deployment(std::span<Destination* const> mappings) : mappings_(mappings) {
        for (std::size_t i = 0; i < mappings.size(); ++i) {
            for (std::size_t j = 0; j < i; ++j) {
                const auto& a = mappings[i]->binding;
                const auto& b = mappings[j]->binding;
                if (a.local_topic == b.local_topic || (a.uid == b.uid && a.route == b.route)) {
                    mappings[i]->status_.blocked = Block::Duplicate;
                    mappings[j]->status_.blocked = Block::Duplicate;
                }
            }
        }
    }
};

// One instance per device. The caller owns transport, entropy, clock and Route
// storage. Keep the configured route order, topics and schemas fixed for this
// deployment. HostConfig's deliver/withdraw slots are supplied by this adapter.
class Bridge {
public:
    Bridge(Deployment& deployment, HostConfig config, std::span<Route> routes)
        : deployment_(deployment), config_(config), endpoint_(hooks(), routes.data(), routes.size()) {
        for (std::size_t index = 0; index < routes.size(); ++index) {
            endpoint_.demand(index, false, false);
        }

        for (auto* mapping : deployment_.mappings_) {
            const auto& source = mapping->binding;
            if (source.uid != config.uid || mapping->disabled()) {
                continue;
            }

            if (source.route >= routes.size() || !routes[source.route].enabled) {
                mapping->status_.blocked = Block::InvalidBinding;
            } else if (routes[source.route].config.schema != mapping->schema_) {
                mapping->status_.blocked = Block::Schema;
            }
        }
    }

    Progress advance(std::uint64_t now_ms, const std::uint8_t* data = nullptr,
                     std::size_t size = 0, Writer writer = {}, Budget budget = {}) {
        for (auto* mapping : deployment_.mappings_) {
            if (mapping->binding.uid == config_.uid && !mapping->disabled()) {
                mapping->sync(endpoint_);
            }
        }

        return endpoint_.advance(now_ms, data, size, writer, budget);
    }

    void disconnect() {
        endpoint_.disconnect();
    }

    const Endpoint& endpoint() const {
        return endpoint_;
    }

private:
    Deployment& deployment_;
    HostConfig config_;
    Endpoint endpoint_;

    Destination* destination(std::size_t route) {
        for (auto* target : deployment_.mappings_) {
            if (target->binding.uid == config_.uid && target->binding.route == route) {
                return target;
            }
        }

        return nullptr;
    }

    HostConfig hooks() {
        auto config = config_;
        config.user = this;
        config.random = [](void* user, Session& session) {
            auto& source = static_cast<Bridge*>(user)->config_;
            return source.random && source.random(source.user, session);
        };
        config.deliver = [](void* user, const Delivery& sample) {
            if (auto* target = static_cast<Bridge*>(user)->destination(sample.route)) {
                target->receive(sample);
            }
        };
        config.withdraw = [](void* user, std::size_t route) {
            if (auto* target = static_cast<Bridge*>(user)->destination(route)) {
                target->withdraw();
            }
        };
        return config;
    }
};

} // namespace vinc::link::desktop

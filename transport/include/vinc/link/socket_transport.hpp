#pragma once

#include <vinc/link/endpoint.hpp>
#include <vinc/osal/random.hpp>
#include <vinc/osal/socket.hpp>

#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

namespace vinc::link::desktop {

// HostConfig::random can preserve the original OSAL error at its call site.
// Never expose the partially filled buffer of a failed entropy request.
[[nodiscard]] inline Result<Session> random_session() {
    Session session{};
    auto result = osal::random_bytes(std::as_writable_bytes(std::span(session)));
    if (!result) {
        return std::unexpected(result.error());
    }

    return session;
}

struct SocketProgress {
    Progress link{};
    bool buffered = false;
    bool eof = false;
    bool closed = false;
};

// One owner serializes access to the peer, its transport and route storage.
// Peer is Endpoint or Bridge and must outlive the transport. Pass a connected,
// unregistered stream socket on a trusted channel. Reconnect with a new
// transport after close. OSAL retains no pointer after try_send/try_receive.
template<class Peer>
class SocketTransport {
public:
    SocketTransport(Peer& peer, osal::Socket socket)
        : peer_(peer), socket_(std::move(socket)) {}

    SocketTransport(const SocketTransport&) = delete;
    SocketTransport& operator=(const SocketTransport&) = delete;

    ~SocketTransport() {
        (void)close();
    }

    [[nodiscard]] Result<void> close() {
        if (socket_) {
            peer_.disconnect();
            return release();
        }

        return {};
    }

    // Report cleanup separately when a failed socket operation is the main
    // error. OSAL closes the handle even when close() itself reports failure.
    const std::optional<Error>& close_error() const {
        return close_error_;
    }

    // Call regularly, even without readability. At most one socket read and
    // one socket write per turn. A buffered suffix precedes any new read.
    [[nodiscard]] Result<SocketProgress> advance(std::uint64_t now_ms, Budget budget = {}) {
        SocketProgress result;
        if (!socket_) {
            result.closed = true;
            return result;
        }

        if (begin_ == end_ && budget.input && budget.frames) {
            const auto count = std::min(input_.size(), budget.input);
            auto buffer = std::as_writable_bytes(std::span(input_).first(count));
            auto received = socket_.try_receive(buffer);
            if (!received && !received.error().is(osal::ErrorCode::WouldBlock)) {
                (void)close();
                return std::unexpected(received.error());
            }

            if (received && received->eof) {
                auto stopped = close();
                if (!stopped) {
                    return std::unexpected(stopped.error());
                }

                result.eof = true;
                result.closed = true;
                result.link.fault = Fault::Offline;
                return result;
            }

            begin_ = 0;
            end_ = received ? received->bytes : 0;
        }

        // EOF takes priority over timers. Check timers before exposing bytes
        // from the old socket: even a valid new HELLO must not create a
        // selection in a turn that is already closing this transport.
        const auto generation = endpoint().session();
        auto& link = result.link;
        link = peer_.advance(now_ms, nullptr, 0, {}, {0, 0, 0});
        if (terminal(generation, link.fault)) {
            return finish(result);
        }

        if (begin_ != end_ && budget.input && budget.frames) {
            const auto input = peer_.advance(now_ms, input_.data() + begin_, end_ - begin_, {}, budget);
            begin_ += input.consumed;
            link.consumed = input.consumed;
            link.pending = input.pending;
            if (link.fault == Fault::None) {
                link.fault = input.fault;
                link.wire = input.wire;
            }

            if (terminal(generation, input.fault)) {
                return finish(result);
            }
        }
        result.buffered = begin_ != end_;

        if (budget.output && link.pending) {
            const Budget output_only{0, budget.output, 0};
            const auto sent = peer_.advance(now_ms, nullptr, 0, Writer{this, write}, output_only);
            if (write_error_) {
                (void)close();
                return std::unexpected(*write_error_);
            }

            link.written = sent.written;
            link.pending = sent.pending;
            if (link.fault == Fault::None) {
                link.fault = sent.fault;
                link.wire = sent.wire;
            }

            if (terminal(generation, sent.fault)) {
                return finish(result);
            }
        }

        return result;
    }

private:
    Peer& peer_;
    osal::Socket socket_;
    std::array<std::uint8_t, wire_max_size> input_{};
    std::size_t begin_{};
    std::size_t end_{};
    std::optional<Error> write_error_;
    std::optional<Error> close_error_;

    const Endpoint& endpoint() const {
        if constexpr (std::is_same_v<Peer, Endpoint>) {
            return peer_;
        } else {
            return peer_.endpoint();
        }
    }

    bool terminal(const Session& generation, Fault fault) const {
        if (fault == Fault::TxTimeout || fault == Fault::TimeRegression ||
            fault == Fault::HandshakeTimeout || fault == Fault::Configuration ||
            fault == Fault::Transport || fault == Fault::Exhausted) {
            return true;
        }

        return generation != Session{} && generation != endpoint().session();
    }

    Result<void> release() {
        begin_ = 0;
        end_ = 0;
        auto status = socket_.close();
        if (!status) {
            close_error_ = status.error();
        }
        return status;
    }

    Result<SocketProgress> finish(SocketProgress result) {
        // Multiple frames in one input budget may have started a replacement
        // session after the original was invalidated by a protocol error.
        if (endpoint().session() != Session{}) {
            peer_.disconnect();
        }

        auto status = release();
        if (!status) {
            return std::unexpected(status.error());
        }

        result.closed = true;
        result.buffered = false;
        result.link.pending = false;
        return result;
    }

    static std::size_t write(void* user, const std::uint8_t* data, std::size_t size) {
        auto& self = *static_cast<SocketTransport*>(user);
        auto sent = self.socket_.try_send(std::as_bytes(std::span(data, size)));
        if (!sent) {
            if (!sent.error().is(osal::ErrorCode::WouldBlock)) {
                self.write_error_ = sent.error();
            }
            return 0;
        }

        return *sent;
    }
};

} // namespace vinc::link::desktop

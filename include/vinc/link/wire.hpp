#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace vinc::link {

inline constexpr std::size_t wire_max_raw = 1024;
inline constexpr std::size_t wire_max_payload = wire_max_raw - 36;
inline constexpr std::size_t wire_max_body = wire_max_payload - 8;
inline constexpr std::size_t wire_max_size = wire_max_raw + wire_max_raw / 254 + 3;

// Local diagnostics only. None of these numbers are transmitted.
enum class WireError : std::uint8_t {
    None,
    OutputLimit,
    EncodedLimit,
    Timeout,
    Cobs,
    DecodedLimit,
    Short,
    CRC,
    Magic,
    Version,
    Flags,
    Length,
    Kind,
    Direction,
    ControlLimit,
    PayloadLength,
    Session,
    Stream,
    Sequence,
    Offer,
    Codec,
    Caps,
    RawLimit,
    Streams,
    Schema,
    BodyLimit,
    Topic,
    Publisher,
    Reason
};

enum class Kind : std::uint8_t {
    Hello = 0x01,
    Select = 0x02,
    Ready = 0x03,
    Beat = 0x04,
    Open = 0x10,
    Opened = 0x11,
    Refuse = 0x12,
    Close = 0x13,
    Closed = 0x14,
    Data = 0x20,
    Invalid = 0x21
};

using Session = std::array<std::uint8_t, 16>;

// Native storage only. The wire format always uses explicit byte offsets.
struct Frame {
    Kind kind{};
    Session session{};
    std::uint32_t stream{};
    std::uint32_t seq{};
    std::uint16_t size{};
    std::array<std::uint8_t, wire_max_payload> payload{};
};

bool valid_topic(const std::uint8_t* data, std::size_t size) noexcept;

// Output must be disjoint from frame. Only transmit on success. On failure,
// written is zero and the contents of the output buffer are unspecified.
WireError encode(const Frame& frame, std::uint8_t* out, std::size_t capacity,
                 std::size_t& written) noexcept;

class Decoder {
public:
    // Start unsynchronized and discard through the next delimiter.
    void reset(std::uint16_t rx_raw = wire_max_raw) noexcept;

    // Supply nondecreasing time, including idle ticks. A timeout or overlong
    // segment produces a single error and waits for the next delimiter.
    WireError expire(std::uint64_t now_ms) noexcept;

    // Always consumes byte. Only a complete, structurally valid frame changes
    // frame and sets ready. Only payload[0..size) belongs to this frame.
    WireError feed(std::uint8_t byte, std::uint64_t now_ms, bool receiving_on_host,
                   Frame& frame, bool& ready) noexcept;

private:
    std::array<std::uint8_t, wire_max_size - 2> segment_{};
    std::uint64_t started_ms_{};
    std::uint16_t rx_raw_{wire_max_raw};
    std::uint16_t used_{};
    bool synchronized_{};
};

} // namespace vinc::link

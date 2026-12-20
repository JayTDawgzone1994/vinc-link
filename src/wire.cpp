#include <vinc/link/wire.hpp>

namespace vinc::link {
namespace {

using std::size_t;
using std::uint8_t;
using std::uint16_t;
using std::uint32_t;
using std::uint64_t;

constexpr size_t header_size = 32;
constexpr size_t crc_size = 4;
constexpr size_t control_limit = 128;
constexpr size_t topic_limit = 64;
constexpr uint64_t partial_timeout_ms = 200;
constexpr uint8_t version = 2;
constexpr uint8_t codec = 1;
constexpr uint8_t read_only = 1;
static_assert(header_size + wire_max_payload + crc_size == wire_max_raw);

uint16_t read16(const uint8_t* bytes) noexcept {
    return static_cast<uint16_t>(bytes[0] | (uint16_t{bytes[1]} << 8));
}

uint32_t read32(const uint8_t* bytes) noexcept {
    return read16(bytes) | (uint32_t{read16(bytes + 2)} << 16);
}

void write16(uint8_t* bytes, uint16_t value) noexcept {
    bytes[0] = static_cast<uint8_t>(value);
    bytes[1] = static_cast<uint8_t>(value >> 8);
}

void write32(uint8_t* bytes, uint32_t value) noexcept {
    write16(bytes, static_cast<uint16_t>(value));
    write16(bytes + 2, static_cast<uint16_t>(value >> 16));
}

bool all_zero(const uint8_t* bytes, size_t size) noexcept {
    for (size_t i = 0; i < size; ++i) {
        if (bytes[i] != 0) {
            return false;
        }
    }

    return true;
}

// Two lookups per byte keep the constant table at 64 bytes on small targets.
constexpr auto crc_table() noexcept {
    constexpr uint32_t polynomial = 0x82F63B78u;
    std::array<uint32_t, 16> table{};
    for (uint32_t i = 0; i < table.size(); ++i) {
        uint32_t value = i;
        for (unsigned bit = 0; bit < 4; ++bit) {
            value = (value >> 1) ^ ((value & 1u) ? polynomial : 0u);
        }
        table[i] = value;
    }

    return table;
}

constexpr auto nibbles = crc_table();
constexpr uint32_t crc_seed = 0xFFFFFFFFu;

constexpr uint32_t update_crc(uint32_t crc, const uint8_t* bytes, size_t size) noexcept {
    for (size_t i = 0; i < size; ++i) {
        crc ^= bytes[i];
        crc = (crc >> 4) ^ nibbles[crc & 15u];
        crc = (crc >> 4) ^ nibbles[crc & 15u];
    }

    return crc;
}

constexpr uint8_t crc_check[] = "123456789";
static_assert((update_crc(crc_seed, crc_check, 9) ^ crc_seed) == 0xE3069283u);

// Stream the three raw spans directly to the caller's output. A full block
// reserves its successor immediately, even when that successor will be empty.
class CobsWriter {
public:
    CobsWriter(uint8_t* out, size_t capacity) noexcept : out_(out), capacity_(capacity) {
        out_[0] = 0;
    }

    bool append(const uint8_t* bytes, size_t size) noexcept {
        for (size_t i = 0; i < size; ++i) {
            if (used_ >= capacity_) {
                return false;
            }

            if (bytes[i] != 0) {
                out_[used_++] = bytes[i];
                if (used_ - code_ < 255) {
                    continue;
                }
            }

            out_[code_] = static_cast<uint8_t>(used_ - code_);
            code_ = used_++;
        }

        return true;
    }

    bool finish(size_t& written) noexcept {
        if (used_ >= capacity_) {
            return false;
        }

        out_[code_] = static_cast<uint8_t>(used_ - code_);
        out_[used_++] = 0;
        written = used_;
        return true;
    }

private:
    uint8_t* out_;
    size_t capacity_;
    size_t code_{1};
    size_t used_{2};
};

// Decode only after a delimiter. Output never overtakes unread input, and a
// malformed final block takes precedence over the local decoded length limit.
WireError unstuff(uint8_t* bytes, size_t size, size_t& raw_size) noexcept {
    size_t next = 0;
    raw_size = 0;
    while (next < size) {
        const uint8_t code = bytes[next++];
        const size_t count = code - 1u;
        if (count > size - next) {
            return WireError::Cobs;
        }

        for (size_t i = 0; i < count; ++i) {
            bytes[raw_size++] = bytes[next++];
        }

        if (next == size && code == 255) {
            return WireError::Cobs;
        }

        if (code != 255 && next < size) {
            bytes[raw_size++] = 0;
        }
    }

    return WireError::None;
}

enum class Receiver { Host, Device, Either, Unknown };

Receiver destination(Kind kind) noexcept {
    switch (kind) {
    case Kind::Hello:
    case Kind::Ready:
    case Kind::Opened:
    case Kind::Refuse:
    case Kind::Closed:
    case Kind::Data:
    case Kind::Invalid:
        return Receiver::Host;
    case Kind::Select:
    case Kind::Open:
    case Kind::Close:
        return Receiver::Device;
    case Kind::Beat:
        return Receiver::Either;
    }

    return Receiver::Unknown;
}

bool valid_length(Kind kind, const uint8_t* payload, size_t size) noexcept {
    switch (kind) {
    case Kind::Hello:
        return size == 36;
    case Kind::Select:
        return size == 32;
    case Kind::Ready:
    case Kind::Beat:
    case Kind::Close:
    case Kind::Closed:
        return size == 0;
    case Kind::Open:
        return size >= 11 && size == 11u + payload[10];
    case Kind::Opened:
        return size == 22;
    case Kind::Refuse:
        return size == 11;
    case Kind::Data:
        return size >= 8;
    case Kind::Invalid:
        return size == 1;
    }

    return false;
}

WireError check_handshake(Kind kind, const uint8_t* payload) noexcept {
    if (all_zero(payload + 20, 8)) {
        return WireError::Offer;
    }

    const size_t codec_index = kind == Kind::Hello ? 30 : 28;
    if (payload[codec_index] != codec) {
        return WireError::Codec;
    }

    if (payload[codec_index + 1] != read_only) {
        return WireError::Caps;
    }

    const uint16_t rx_raw = read16(payload + codec_index + 2);
    if (rx_raw < control_limit || rx_raw > wire_max_raw) {
        return WireError::RawLimit;
    }

    if (kind == Kind::Hello && read16(payload + 34) == 0) {
        return WireError::Streams;
    }

    return WireError::None;
}

WireError check_refusal(const uint8_t* payload) noexcept {
    const uint8_t reason = payload[0];
    if (reason < 1 || reason > 5) {
        return WireError::Reason;
    }

    if (reason == 2 || reason == 3) {
        if (all_zero(payload + 1, 8)) {
            return WireError::Schema;
        }
    } else if (!all_zero(payload + 1, 10)) {
        return WireError::Reason;
    }

    return WireError::None;
}

WireError check_fields(Kind kind, const uint8_t* payload) noexcept {
    switch (kind) {
    case Kind::Hello:
    case Kind::Select:
        return check_handshake(kind, payload);
    case Kind::Open:
    case Kind::Opened: {
        if (all_zero(payload, 8)) {
            return WireError::Schema;
        }

        if (kind == Kind::Opened && read32(payload + 8) == 0) {
            return WireError::Publisher;
        }

        const size_t body_index = kind == Kind::Open ? 8 : 20;
        if (read16(payload + body_index) > wire_max_body) {
            return WireError::BodyLimit;
        }

        if (kind == Kind::Open && !valid_topic(payload + 11, payload[10])) {
            return WireError::Topic;
        }

        break;
    }
    case Kind::Refuse:
        return check_refusal(payload);
    case Kind::Invalid:
        if (payload[0] != 1 && payload[0] != 2) {
            return WireError::Reason;
        }

        break;
    default:
        break;
    }

    return WireError::None;
}

WireError validate(Kind kind, Receiver receiver, const uint8_t* session, uint32_t stream,
                   uint32_t seq, const uint8_t* payload, size_t size) noexcept {
    const Receiver target = destination(kind);
    if (target == Receiver::Unknown) {
        return WireError::Kind;
    }

    if (receiver != Receiver::Either && target != Receiver::Either && receiver != target) {
        return WireError::Direction;
    }

    if (kind != Kind::Data && size + header_size + crc_size > control_limit) {
        return WireError::ControlLimit;
    }

    if (!valid_length(kind, payload, size)) {
        return WireError::PayloadLength;
    }

    if (all_zero(session, 16) != (kind == Kind::Hello)) {
        return WireError::Session;
    }

    const bool routed = kind != Kind::Hello && kind != Kind::Select &&
                        kind != Kind::Ready && kind != Kind::Beat;
    if ((stream != 0) != routed) {
        return WireError::Stream;
    }

    const bool sequenced = kind == Kind::Beat || kind == Kind::Data;
    if ((seq != 0) != sequenced) {
        return WireError::Sequence;
    }

    return check_fields(kind, payload);
}

WireError parse(uint8_t* bytes, size_t size, uint16_t rx_raw, Receiver receiver,
                Frame& frame) noexcept {
    size_t raw_size = 0;
    const auto framing = unstuff(bytes, size, raw_size);
    if (framing != WireError::None) {
        return framing;
    }

    if (raw_size > wire_max_raw || raw_size > rx_raw) {
        return WireError::DecodedLimit;
    }

    if (raw_size < header_size + crc_size) {
        return WireError::Short;
    }

    const size_t crc_index = raw_size - crc_size;
    const uint32_t crc = update_crc(crc_seed, bytes, crc_index) ^ crc_seed;
    if (crc != read32(bytes + crc_index)) {
        return WireError::CRC;
    }

    if (bytes[0] != 0x56 || bytes[1] != 0x4C) {
        return WireError::Magic;
    }

    if (bytes[2] != version) {
        return WireError::Version;
    }

    if (read16(bytes + 6) != 0) {
        return WireError::Flags;
    }

    const uint16_t length = read16(bytes + 4);
    if (length != crc_index - header_size) {
        return WireError::Length;
    }

    const auto kind = static_cast<Kind>(bytes[3]);
    const uint32_t stream = read32(bytes + 24);
    const uint32_t seq = read32(bytes + 28);
    const auto error = validate(kind, receiver, bytes + 8, stream, seq, bytes + header_size, length);
    if (error != WireError::None) {
        return error;
    }

    frame.kind = kind;
    for (size_t i = 0; i < frame.session.size(); ++i) {
        frame.session[i] = bytes[8 + i];
    }
    frame.stream = stream;
    frame.seq = seq;
    frame.size = length;
    for (size_t i = 0; i < length; ++i) {
        frame.payload[i] = bytes[header_size + i];
    }
    return WireError::None;
}

} // namespace

bool valid_topic(const uint8_t* data, size_t size) noexcept {
    if (!data || size == 0 || size > topic_limit) {
        return false;
    }

    bool start = true;
    for (size_t i = 0; i < size; ++i) {
        const uint8_t ch = data[i];
        if (ch == '/') {
            if (start) {
                return false;
            }

            start = true;
            continue;
        }

        const bool letter = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
        const bool digit = ch >= '0' && ch <= '9';
        if (!letter && !digit && ch != '-' && ch != '_') {
            return false;
        }

        start = false;
    }

    return !start;
}

WireError encode(const Frame& frame, uint8_t* out, size_t capacity, size_t& written) noexcept {
    written = 0;
    if (frame.size > frame.payload.size()) {
        return WireError::PayloadLength;
    }

    const auto result = validate(frame.kind, Receiver::Either, frame.session.data(),
                                 frame.stream, frame.seq, frame.payload.data(), frame.size);
    if (result != WireError::None) {
        return result;
    }

    if (!out || capacity < header_size + frame.size + crc_size + 3) {
        return WireError::OutputLimit;
    }

    uint8_t header[header_size] = {0x56, 0x4C, version, static_cast<uint8_t>(frame.kind)};
    write16(header + 4, frame.size);
    for (size_t i = 0; i < frame.session.size(); ++i) {
        header[8 + i] = frame.session[i];
    }
    write32(header + 24, frame.stream);
    write32(header + 28, frame.seq);

    uint32_t crc = update_crc(crc_seed, header, header_size);
    crc = update_crc(crc, frame.payload.data(), frame.size);
    uint8_t trailer[crc_size];
    write32(trailer, crc ^ crc_seed);

    CobsWriter writer(out, capacity);
    if (!writer.append(header, header_size) ||
        !writer.append(frame.payload.data(), frame.size) ||
        !writer.append(trailer, crc_size) ||
        !writer.finish(written)) {
        return WireError::OutputLimit;
    }

    return WireError::None;
}

void Decoder::reset(uint16_t rx_raw) noexcept {
    rx_raw_ = rx_raw;
    used_ = 0;
    synchronized_ = false;
}

WireError Decoder::expire(uint64_t now_ms) noexcept {
    if (used_ != 0 && now_ms - started_ms_ >= partial_timeout_ms) {
        reset(rx_raw_);
        return WireError::Timeout;
    }

    return WireError::None;
}

WireError Decoder::feed(uint8_t byte, uint64_t now_ms, bool receiving_on_host,
                        Frame& frame, bool& ready) noexcept {
    ready = false;
    const auto timeout = expire(now_ms);
    if (byte == 0) {
        synchronized_ = true;
        if (used_ == 0) {
            return timeout;
        }

        const auto receiver = receiving_on_host ? Receiver::Host : Receiver::Device;
        const auto result = parse(segment_.data(), used_, rx_raw_, receiver, frame);
        used_ = 0;
        ready = result == WireError::None;
        return result;
    }

    if (!synchronized_) {
        return timeout;
    }

    if (used_ == segment_.size()) {
        reset(rx_raw_);
        return WireError::EncodedLimit;
    }

    if (used_ == 0) {
        started_ms_ = now_ms;
    }
    segment_[used_++] = byte;
    return WireError::None;
}

} // namespace vinc::link

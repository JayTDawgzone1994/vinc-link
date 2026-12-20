#include <vinc/link/wire.hpp>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <new>
#include <type_traits>

namespace {

using namespace vinc::link;
using std::size_t;
using std::uint8_t;
using std::uint64_t;

size_t allocations = 0;
const char* current = "startup";

void check(bool condition, int line, const char* expression) {
    if (!condition) {
        std::fprintf(stderr, "%s failed at line %d (%s)\n", current, line, expression);
        std::exit(EXIT_FAILURE);
    }
}

#define CHECK(expr) check((expr), __LINE__, #expr)

struct Fixture {
    const char* name;
    const uint8_t* wire;
    size_t size;
    bool host;
    WireError error;
    Frame expected;
};

struct Negative {
    const char* name;
    const uint8_t* wire;
    size_t size;
    bool host;
    WireError error;
};

#include "wire_vectors.inc"

static_assert(std::size(fixtures) == 87);
static_assert(std::is_trivially_copyable_v<Frame>);
static_assert(std::is_trivially_copyable_v<Decoder>);

template<class T>
struct Guarded {
    static constexpr uint64_t marker = 0xA1B2C3D4E5F67890ULL;
    uint64_t before{marker};
    T value{};
    uint64_t after{marker};

    void verify() const {
        CHECK(before == marker);
        CHECK(after == marker);
    }
};

bool matches(const Frame& frame, const Frame& expected) {
    return frame.kind == expected.kind && frame.session == expected.session &&
           frame.seq == expected.seq && frame.stream == expected.stream &&
           frame.size == expected.size && frame.size <= frame.payload.size() &&
           std::memcmp(frame.payload.data(), expected.payload.data(), frame.size) == 0;
}

void check_encode(const Frame& frame, const uint8_t* wire, size_t size) {
    std::array<uint8_t, wire_max_size + 2> buffer;
    size_t written = 0;
    for (size_t capacity = 0; capacity <= size; ++capacity) {
        buffer.fill(0xA5);
        written = 42;
        const auto error = encode(frame, buffer.data() + 1, capacity, written);
        CHECK(buffer[0] == 0xA5);
        CHECK(buffer[capacity + 1] == 0xA5);
        if (capacity < size) {
            CHECK(error == WireError::OutputLimit);
            CHECK(written == 0);
        } else {
            CHECK(error == WireError::None);
            CHECK(written == size);
            CHECK(std::memcmp(buffer.data() + 1, wire, size) == 0);
        }
    }

    CHECK(encode(frame, nullptr, size, written) == WireError::OutputLimit);
    CHECK(written == 0);
}

void receive(Decoder& decoder, const uint8_t* bytes, size_t size, bool host,
             WireError error, bool complete, uint64_t now = 0, const Frame* expected = nullptr) {
    Guarded<Frame> output;
    auto& frame = output.value;
    frame.seq = 17;
    frame.payload.fill(0xCD);
    const Frame original = frame;
    for (size_t i = 0; i < size; ++i) {
        bool ready = true;
        const auto result = decoder.feed(bytes[i], now, host, frame, ready);
        const bool last = (i + 1 == size);
        // An overlong segment must fail on the 1,030th nonzero byte.
        const bool report = error == WireError::EncodedLimit ? (i == 1030) : last;
        const auto wanted = report ? error : WireError::None;
        if (result != wanted) {
            std::fprintf(stderr, "%s byte %zu expected %u, got %u\n", current, i,
                         static_cast<unsigned>(wanted), static_cast<unsigned>(result));
            std::exit(EXIT_FAILURE);
        }

        CHECK(ready == (last && complete));
        if (!ready) {
            CHECK(matches(frame, original));
            CHECK(frame.payload == original.payload);
        } else if (expected) {
            CHECK(matches(frame, *expected));
        }
    }
    output.verify();
}

void vectors() {
    for (const auto& fixture : fixtures) {
        current = fixture.name;
        Guarded<Decoder> decoder;
        const bool valid = fixture.error == WireError::None;
        receive(decoder.value, fixture.wire, fixture.size, fixture.host, fixture.error,
                valid, 0, &fixture.expected);
        if (valid || fixture.error == WireError::Direction) {
            check_encode(fixture.expected, fixture.wire, fixture.size);
        }
        decoder.verify();
    }

    for (const auto& bad : negatives) {
        current = bad.name;
        Guarded<Decoder> decoder;
        receive(decoder.value, bad.wire, bad.size, bad.host, bad.error, false);
        decoder.verify();
    }
}

void framing() {
    current = "A splits";
    static_assert(sizeof(wire_A) == 59);
    for (size_t cut = 0; cut <= sizeof(wire_A); ++cut) {
        Decoder decoder;
        receive(decoder, wire_A, cut, true, WireError::None, cut == sizeof(wire_A));
        receive(decoder, wire_A + cut, sizeof(wire_A) - cut, true, WireError::None,
                cut != sizeof(wire_A));
    }

    current = "T16 with resumed B";
    Guarded<Decoder> storage;
    auto& decoder = storage.value;
    receive(decoder, segment_encodedOver, sizeof(segment_encodedOver), true,
            WireError::EncodedLimit, false);
    receive(decoder, segment_decodedOver, sizeof(segment_decodedOver), true,
            WireError::DecodedLimit, false);
    receive(decoder, segment_cobs, sizeof(segment_cobs), true, WireError::Cobs, false);
    receive(decoder, segment_short, sizeof(segment_short), true, WireError::Short, false);
    receive(decoder, segment_noCode, sizeof(segment_noCode), true, WireError::None, false);
    receive(decoder, wire_B, sizeof(wire_B), true, WireError::None, true);

    current = "cut and continuation";
    receive(decoder, segment_cut, sizeof(segment_cut), true, WireError::None, false, 100);
    receive(decoder, segment_end, sizeof(segment_end), true, WireError::None, true, 299);
    receive(decoder, segment_cut, sizeof(segment_cut), true, WireError::None, false, 300);
    receive(decoder, wire_B, 1, true, WireError::Cobs, false, 301);
    receive(decoder, wire_B + 1, sizeof(wire_B) - 1, true, WireError::None, true, 301);

    // The pure COBS vectors must pass framing and size, then fail CRC.
    current = "COBS only";
    decoder.reset();
    receive(decoder, segment_cobs254, sizeof(segment_cobs254), true, WireError::CRC, false);
    receive(decoder, segment_cobs1024, sizeof(segment_cobs1024), true, WireError::CRC, false);
    receive(decoder, segment_cobs254, sizeof(segment_cobs254) - 2, true, WireError::None, false);
    receive(decoder, wire_A, 1, true, WireError::Cobs, false);

    current = "local raw limit and malformed final block";
    decoder.reset(128);
    receive(decoder, wire_exampleData, sizeof(wire_exampleData), true,
            WireError::DecodedLimit, false);
    receive(decoder, segment_cobs1024, sizeof(segment_cobs1024) - 2, true,
            WireError::None, false);
    receive(decoder, wire_A, 1, true, WireError::Cobs, false);
    receive(decoder, wire_A + 1, sizeof(wire_A) - 1, true, WireError::None, true);
    storage.verify();
}

void deadlines() {
    current = "200 ms from first nonzero byte";
    Decoder decoder;
    receive(decoder, segment_cut, sizeof(segment_cut), true, WireError::None, false, 100);
    receive(decoder, segment_end, 18, true, WireError::None, false, 299);
    CHECK(decoder.expire(300) == WireError::Timeout);
    CHECK(decoder.expire(300) == WireError::None);
    receive(decoder, segment_end + 18, sizeof(segment_end) - 18, true,
            WireError::None, false, 300);
    receive(decoder, wire_B + 1, sizeof(wire_B) - 1, true, WireError::None, true, 301);

    current = "timeout coincides with delimiter";
    receive(decoder, wire_B, sizeof(wire_B) - 1, true, WireError::None, false, 400);
    receive(decoder, wire_A, 1, true, WireError::Timeout, false, 600);
    receive(decoder, wire_A + 1, sizeof(wire_A) - 1, true, WireError::None, true, 601);

    current = "initial noise, repeated oversize and reset";
    decoder.reset();
    receive(decoder, wire_B + 1, sizeof(wire_B) - 1, true, WireError::None, false);
    receive(decoder, segment_encodedOver, sizeof(segment_encodedOver) - 1, true,
            WireError::EncodedLimit, false);
    CHECK(decoder.expire(1000) == WireError::None);
    for (int i = 0; i < 100; ++i) {
        receive(decoder, segment_encodedOver + 1, sizeof(segment_encodedOver) - 2, true,
                WireError::None, false, 1000);
    }
    receive(decoder, wire_A, sizeof(wire_A), true, WireError::None, true, 1001);
    receive(decoder, segment_cut, sizeof(segment_cut), true, WireError::None, false, 1010);
    decoder.reset();
    receive(decoder, segment_end, sizeof(segment_end), true, WireError::None, false, 1011);
    receive(decoder, wire_hello2, sizeof(wire_hello2), true, WireError::None, true, 1012);
}

void maximum_frame() {
    current = "exactly four complete nonzero COBS blocks";
    Frame frame;
    frame.kind = Kind::Data;
    frame.session.fill(0x55);
    frame.stream = 0x55555555;
    frame.seq = 0x55555555;
    frame.payload.fill(0x55);
    frame.size = wire_max_payload;

    std::array<uint8_t, wire_max_size> wire{};
    const uint8_t prefix[] = {0, 7, 0x56, 0x4C, 2, 0x20, 0xDC, 3, 1};
    std::memcpy(wire.data(), prefix, sizeof(prefix));
    size_t offset = sizeof(prefix);
    for (int block = 0; block < 4; ++block) {
        wire[offset++] = 0xFF;
        std::memset(wire.data() + offset, 0x55, 254);
        offset += 254;
    }
    CHECK(offset + 2 == wire.size());
    const uint8_t suffix[] = {0xBB, 0x06, 0x1D, 0x59, 1, 0};
    std::memcpy(wire.data() + offset - 4, suffix, sizeof(suffix));
    check_encode(frame, wire.data(), wire.size());

    Guarded<Decoder> decoder;
    receive(decoder.value, wire.data(), wire.size(), true, WireError::None, true, 0, &frame);
    decoder.verify();

    size_t written = 0;
    frame.size = 0xFFFF;
    CHECK(encode(frame, wire.data(), wire.size(), written) == WireError::PayloadLength);
    CHECK(written == 0);
    frame.size = 8;
    frame.kind = static_cast<Kind>(0xFF);
    CHECK(encode(frame, wire.data(), wire.size(), written) == WireError::Kind);
    CHECK(written == 0);
}

} // namespace

// Monitor ordinary scalar and array new, including construction of the decoder.
void* operator new(std::size_t size) {
    ++allocations;
    void* ptr = std::malloc(size == 0 ? 1 : size);
    if (!ptr) {
        std::abort();
    }

    return ptr;
}

void* operator new[](std::size_t size) {
    return ::operator new(size);
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete[](void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

void operator delete[](void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

int main() {
    const auto initial = allocations;
    vectors();
    framing();
    deadlines();
    maximum_frame();
    CHECK(initial == allocations);
    std::printf("58 + 29 frames, 9 framing vectors, 60 splits, %zu field negatives, "
                "0 new/new[] calls, Frame %zu B, Decoder %zu B\n",
                std::size(negatives), sizeof(Frame), sizeof(Decoder));
    return 0;
}

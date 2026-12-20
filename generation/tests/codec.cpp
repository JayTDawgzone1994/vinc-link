#include <vinc_link_wire/GimbalState.hpp>
#include <vinc_link_wire/UserExampleFrame.hpp>
#include <vinc_link_wire/UserExampleItem.hpp>
#include "bodies.hpp"
#ifdef CHECK_DESKTOP_MESSAGES
#include <vinc_messages/GimbalState.hpp>
#include <vinc_messages/UserExampleFrame.hpp>
#endif
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
using Gimbal = vinc_link::wire::GimbalState;
using Frame = vinc_link::wire::UserExampleFrame;
using Item = vinc_link::wire::UserExampleItem;
using Bytes = std::array<std::uint8_t, Frame::max_body>;

static_assert(Gimbal::schema == 0xA12EAD5A40EF7D58ULL && Gimbal::max_body == 12);
static_assert(Item::schema == 0xFFCFB6DD9D79AF44ULL && Item::max_body == 32);
static_assert(Frame::schema == 0xEE2E1EF8861261F5ULL && Frame::max_body == 836);
static_assert(Frame::Value::protocol == 1);
static_assert(Frame::limits.size() == 8);
static_assert(Frame::manifest.accepts(Frame::manifest));
static_assert(!Frame::manifest.accepts(Item::manifest));

void check(bool passed, int line) {
    if (!passed) {
        std::fprintf(stderr, "Codec check failed at line %d\n", line);
        std::exit(1);
    }
}

#define CHECK(expression) check(static_cast<bool>(expression), __LINE__)

template<class T>
bool valid_item(const T& item) {
    if (item.id != 73 || item.score != -0.5 || item.label.size != 16) {
        return false;
    }

    for (std::size_t i = 0; i < 16; ++i) {
        if (item.label[i] != i) {
            return false;
        }
    }
    return true;
}

void check_frame(const Frame::Value& value, bool full) {
    CHECK(value.sequence == 1);
    CHECK(value.samples.size == 128);
    for (std::size_t i = 0; i < value.samples.size; ++i) {
        CHECK(value.samples[i] == static_cast<int>(i) - 64);
    }

    if (!full) {
        CHECK(value.note.size == 0 && value.flags.size == 0);
        CHECK(value.items.size == 0 && value.groups.size == 0);
        return;
    }

    CHECK(value.note.size == 64 && value.flags.size == 32);
    for (std::size_t i = 0; i < value.note.size; ++i) {
        CHECK(value.note[i] == i);
    }
    for (std::size_t i = 0; i < value.flags.size; ++i) {
        CHECK(value.flags[i] == (i % 2 == 1));
    }

    CHECK(value.items.size == 2 && value.groups.size == 2);
    for (std::size_t i = 0; i < 2; ++i) {
        CHECK(valid_item(value.items[i]));
        CHECK(value.groups[i].size == 2);
        for (std::size_t j = 0; j < 2; ++j) {
            CHECK(valid_item(value.groups[i][j]));
        }
    }
}

template<class Codec, std::size_t N>
typename Codec::Value round_trip(const std::uint8_t (&body)[N]) {
    typename Codec::Value value{};
    CHECK(Codec::validate(body, N));
    CHECK(Codec::decode(body, N, value));
    std::array<std::uint8_t, N + 2> bytes{};
    std::size_t length = 0;
    CHECK(Codec::encode(value, bytes.data() + 1, N, length));
    CHECK(length == N && std::memcmp(body, bytes.data() + 1, length) == 0);
    CHECK(bytes.front() == 0 && bytes.back() == 0);
    return value;
}

template<std::size_t N>
void check_gimbal(const std::uint8_t (&body)[N], std::uint64_t time, float pitch) {
    const auto value = round_trip<Gimbal>(body);
    CHECK(value.sample_us == time && value.pitch_rad == pitch);
}

template<std::size_t N>
void refuse(Frame::Value& value, const std::uint8_t (&body)[N], std::string_view path,
            std::uint32_t observed, std::size_t offset, Frame::Error error = Frame::Error::FieldLimit) {
    CHECK(!Frame::validate(body, N));
    const auto status = Frame::decode(body, N, value);
    CHECK(status.error == error && status.path == path);
    CHECK(status.observed == observed && status.offset == offset);
    check_frame(value, true);
}

void check_manifest() {
    // More room overall cannot compensate for a smaller nested field limit.
    auto limits = Frame::limits;
    CHECK(limits.back().path == "UserExampleFrame.groups[][].label");
    limits.back().capacity = 15;
    auto receiver = Frame::manifest;
    receiver.limits = limits.data();
    receiver.max_body = 980;
    CHECK(!receiver.accepts(Frame::manifest));
    limits.back().capacity = 16;
    CHECK(receiver.accepts(Frame::manifest));
    receiver.count -= 1;
    CHECK(!receiver.accepts(Frame::manifest));
}

void check_boundaries(Frame::Value value) {
    for (std::size_t n = 0; n < sizeof(bodies::all836); ++n) {
        CHECK(!Frame::decode(bodies::all836, n, value));
        check_frame(value, true);
    }

    Bytes output{};
    output.fill(0xA5);
    const auto original = output;
    std::size_t length = 42;
    auto status = Frame::encode(value, output.data(), output.size() - 1, length);
    CHECK(status.error == Frame::Error::OutputTooSmall);
    CHECK(length == 42 && output == original);

    value.samples.size = 129;
    status = Frame::encode(value, output.data(), output.size(), length);
    CHECK(status.error == Frame::Error::FieldLimit);
    CHECK(status.path == "UserExampleFrame.samples" && status.observed == 129);
    CHECK(length == 42 && output == original);

    Frame::Value empty{};
    CHECK(Frame::encode(empty, output.data(), output.size(), length));
    CHECK(length == 28);
    CHECK(Frame::decode(output.data(), length + 1, value).error == Frame::Error::TrailingBytes);
    CHECK(value.samples.size == 129);
    CHECK(Frame::decode(output.data(), length, value));
    CHECK(value.sequence == 0 && value.samples.size == 0 && value.groups.size == 0);
    CHECK(!Frame::validate(nullptr, 1));
    CHECK(!Frame::validate(output.data(), SIZE_MAX));
}

std::FILE* open_payload(const char* file, const char* mode) {
#ifdef _MSC_VER
    std::FILE* stream{};
    CHECK(fopen_s(&stream, file, mode) == 0);
    return stream;
#else
    return std::fopen(file, mode);
#endif
}

void cross_consumer(std::string_view action, const char* file) {
    Bytes payload{};
    Frame::Value value{};
    if (action == "write") {
        CHECK(Frame::decode(bodies::all836, sizeof(bodies::all836), value));
        value.sequence = UINT64_C(0x8000000000000012);
        value.groups[1][1].label[8] = 0xFE;
        value.samples[1] = INT32_MIN;
        value.samples[2] = INT32_MAX;
        std::size_t length{};
        CHECK(Frame::encode(value, payload.data(), payload.size(), length));
        CHECK(length == payload.size());
        auto* output = open_payload(file, "wb");
        CHECK(output);
        CHECK(std::fwrite(payload.data(), 1, length, output) == length);
        CHECK(std::fclose(output) == 0);
        return;
    }

    CHECK(action == "read");
    auto* input = open_payload(file, "rb");
    CHECK(input);
    CHECK(std::fread(payload.data(), 1, payload.size(), input) == payload.size());
    CHECK(std::fgetc(input) == EOF && std::feof(input));
    CHECK(std::fclose(input) == 0);
    CHECK(Frame::decode(payload.data(), payload.size(), value));
    CHECK(value.sequence == UINT64_C(0x8000000000000012));
    CHECK(value.groups[1][1].label[8] == 0xFE);
    CHECK(value.samples[1] == INT32_MIN && value.samples[2] == INT32_MAX);
    value.sequence = 1;
    value.groups[1][1].label[8] = 8;
    value.samples[1] = -63;
    value.samples[2] = -62;
    check_frame(value, true);
}
}

int main(int argc, char** argv) {
    if (argc == 3) {
        cross_consumer(argv[1], argv[2]);
        return 0;
    }

    CHECK(argc == 1);
#ifdef CHECK_DESKTOP_MESSAGES
    CHECK(vinc::GimbalState::schema().hash == Gimbal::schema);
    CHECK(vinc::UserExampleItem::schema().hash == Item::schema);
    CHECK(vinc::UserExampleFrame::schema().hash == Frame::schema);
#endif
    check_manifest();
    check_gimbal(bodies::A, 1, 0.5f);
    check_gimbal(bodies::Aneg, UINT64_C(0x0102030405060708), -0.5f);
    check_gimbal(bodies::B, 50001, -0.5f);
    check_gimbal(bodies::C, 100001, 0.25f);
    CHECK(valid_item(round_trip<Item>(bodies::Item32)));
    check_frame(round_trip<Frame>(bodies::samples128), false);
    auto value = round_trip<Frame>(bodies::all836);
    check_frame(value, true);
    refuse(value, bodies::samples129, "UserExampleFrame.samples", 129, 12);
    refuse(value, bodies::badBool, "UserExampleFrame.flags[]", 2, 20, Frame::Error::InvalidBool);
    refuse(value, bodies::badNested, "UserExampleFrame.groups[]", 3, 28);
    refuse(value, bodies::badLabel, "UserExampleFrame.items[].label", 17, 36);
    refuse(value, bodies::badStr, "UserExampleFrame.note", 65, 8);
    refuse(value, bodies::badCount, "UserExampleFrame.samples", UINT32_MAX, 12);
    check_boundaries(value);
    std::printf("13 bodies and M1/M2 checks passed. Value bytes: %zu, %zu, %zu\n",
                sizeof(Gimbal::Value), sizeof(Item::Value), sizeof(Frame::Value));
}

#include "record_v3_cbor.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <new>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#if defined(_MSC_VER)
#include <malloc.h>
#endif

// The largest single allocation request while a check counts them. Every replaceable form of new and delete (plain,
// array, nothrow, aligned, aligned nothrow, and the sized and aligned-sized deletes) goes to one allocator, so memory
// from any of them is released by the matching delete.
namespace {
std::atomic<bool>        g_count_allocations{false};
std::atomic<std::size_t> g_largest_allocation{0};

void count_allocation(std::size_t size) {
    if (g_count_allocations.load(std::memory_order_relaxed)) {
        std::size_t seen = g_largest_allocation.load(std::memory_order_relaxed);
        while (size > seen && !g_largest_allocation.compare_exchange_weak(seen, size, std::memory_order_relaxed)) {
        }
    }
}

void* counted_allocate(std::size_t size) {
    count_allocation(size);
    if (void* block = std::malloc(size == 0 ? 1 : size)) {
        return block;
    }
    throw std::bad_alloc();
}

void* allocate_aligned(std::size_t size, std::size_t alignment) {
    count_allocation(size);
    if (size == 0) {
        size = 1;
    }
#if defined(_MSC_VER)
    return _aligned_malloc(size, alignment);
#else
    return std::aligned_alloc(alignment, (size + alignment - 1) / alignment * alignment);
#endif
}

void release_aligned(void* block) noexcept {
#if defined(_MSC_VER)
    _aligned_free(block);
#else
    std::free(block);
#endif
}

void* counted_allocate_aligned(std::size_t size, std::align_val_t alignment) {
    if (void* block = allocate_aligned(size, static_cast<std::size_t>(alignment))) {
        return block;
    }
    throw std::bad_alloc();
}
}  // namespace

void* operator new(std::size_t size) { return counted_allocate(size); }
void* operator new[](std::size_t size) { return counted_allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return counted_allocate(size);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return counted_allocate(size);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void* operator new(std::size_t size, std::align_val_t alignment) { return counted_allocate_aligned(size, alignment); }
void* operator new[](std::size_t size, std::align_val_t alignment) { return counted_allocate_aligned(size, alignment); }
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return allocate_aligned(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return allocate_aligned(size, static_cast<std::size_t>(alignment));
}

void operator delete(void* block) noexcept { std::free(block); }
void operator delete[](void* block) noexcept { std::free(block); }
void operator delete(void* block, std::size_t) noexcept { std::free(block); }
void operator delete[](void* block, std::size_t) noexcept { std::free(block); }
void operator delete(void* block, const std::nothrow_t&) noexcept { std::free(block); }
void operator delete[](void* block, const std::nothrow_t&) noexcept { std::free(block); }
void operator delete(void* block, std::align_val_t) noexcept { release_aligned(block); }
void operator delete[](void* block, std::align_val_t) noexcept { release_aligned(block); }
void operator delete(void* block, std::size_t, std::align_val_t) noexcept { release_aligned(block); }
void operator delete[](void* block, std::size_t, std::align_val_t) noexcept { release_aligned(block); }
void operator delete(void* block, std::align_val_t, const std::nothrow_t&) noexcept { release_aligned(block); }
void operator delete[](void* block, std::align_val_t, const std::nothrow_t&) noexcept { release_aligned(block); }

namespace neograph::program::detail::record_v3 {
namespace {

// Counts the largest single allocation request made while it is alive.
class LargestAllocation {
public:
    LargestAllocation() {
        g_largest_allocation.store(0);
        g_count_allocations.store(true);
    }
    ~LargestAllocation() { g_count_allocations.store(false); }
    LargestAllocation(const LargestAllocation&) = delete;
    LargestAllocation& operator=(const LargestAllocation&) = delete;
    [[nodiscard]] std::size_t bytes() const { return g_largest_allocation.load(); }
};

std::uint8_t nibble_of(char c) {
    if (c >= '0' && c <= '9') {
        return static_cast<std::uint8_t>(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return static_cast<std::uint8_t>(10 + (c - 'a'));
    }
    if (c >= 'A' && c <= 'F') {
        return static_cast<std::uint8_t>(10 + (c - 'A'));
    }
    ADD_FAILURE() << "invalid hex digit: " << c;
    return 0;
}

std::string bytes_of_hex(std::string_view hex) {
    std::string out;
    int high = -1;
    for (char c : hex) {
        if (std::isspace(static_cast<unsigned char>(c)) != 0) {
            continue;
        }
        const std::uint8_t v = nibble_of(c);
        if (high < 0) {
            high = static_cast<int>(v);
        } else {
            out.push_back(static_cast<char>((static_cast<std::uint8_t>(high) << 4u) | v));
            high = -1;
        }
    }
    EXPECT_EQ(high, -1) << "odd number of hex digits in: " << hex;
    return out;
}

std::string hex_of(std::string_view bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i > 0) {
            out.push_back(' ');
        }
        const auto b = static_cast<std::uint8_t>(bytes[i]);
        out.push_back(kDigits[(b >> 4u) & 0x0fu]);
        out.push_back(kDigits[b & 0x0fu]);
    }
    return out;
}

template <typename Fn>
void expect_refusal(Fn&& fn, RecordV3ErrorCode expected) {
    try {
        fn();
        FAIL() << "expected RecordV3Error(" << to_string(expected) << "), but nothing was thrown";
    } catch (const RecordV3Error& err) {
        EXPECT_EQ(err.code(), expected)
            << "expected " << to_string(expected) << ", got " << to_string(err.code()) << " (" << err.what() << ")";
    }
}

// The rules the tests share: both codecs are declared and this build encodes and decodes them. Field table versions 1
// and 2 are read; version 1 is written.
ContainerRules rules() {
    ContainerRules r{{1},
                     {{0, CodecConstruction::None, true, true}, {1, CodecConstruction::StreamedZstd, true, true}},
                     4096,
                     4};
    r.field_table_versions = {1, 2};
    r.write_field_table_version = 1;
    r.max_restart_frame_k = 64;
    return r;
}

// The same rules for a build that writes another field table version, for a table that holds profiles of two.
ContainerRules rules_writing(std::uint64_t field_table_version) {
    ContainerRules r = rules();
    r.write_field_table_version = field_table_version;
    return r;
}

// The same rules writing the field table version of the stored profile, to write under a profile of an older readable
// version that a table holds beside the profile of the version the rules write.
ContainerRules rules_writing_profile(const CodecProfileTable& table, std::uint64_t profile_id, ContainerRules r) {
    r.write_field_table_version = table.at(profile_id).field_table_version;
    return r;
}

CodecProfile profile0() {
    return CodecProfile{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL};
}

std::string sample_own_id() {
    std::string id;
    id.resize(kOwnIdBytes);
    for (std::size_t i = 0; i < kOwnIdBytes; ++i) {
        id[i] = static_cast<char>(static_cast<std::uint8_t>(i));
    }
    return id;
}

TEST(RecordV3Cbor, WriterGolden) {
    struct UintCase {
        std::uint64_t value;
        std::string_view hex;
    };
    const UintCase uint_cases[] = {
        {0ULL, "00"},
        {23ULL, "17"},
        {24ULL, "18 18"},
        {255ULL, "18 ff"},
        {256ULL, "19 01 00"},
        {65535ULL, "19 ff ff"},
        {65536ULL, "1a 00 01 00 00"},
        {4294967295ULL, "1a ff ff ff ff"},
        {4294967296ULL, "1b 00 00 00 01 00 00 00 00"},
        {18446744073709551615ULL, "1b ff ff ff ff ff ff ff ff"},
    };
    for (const auto& tc : uint_cases) {
        std::string out;
        cbor_append_uint(out, tc.value);
        EXPECT_EQ(out, bytes_of_hex(tc.hex)) << "uint " << tc.value << " -> " << hex_of(out);
    }

    struct IntCase {
        std::int64_t value;
        std::string_view hex;
    };
    const IntCase int_cases[] = {
        {-1LL, "20"},
        {-24LL, "37"},
        {-25LL, "38 18"},
        {std::numeric_limits<std::int64_t>::min(), "3b 7f ff ff ff ff ff ff ff"},
        {std::numeric_limits<std::int64_t>::max(), "1b 7f ff ff ff ff ff ff ff"},
    };
    for (const auto& tc : int_cases) {
        std::string out;
        cbor_append_int(out, tc.value);
        EXPECT_EQ(out, bytes_of_hex(tc.hex)) << "int " << tc.value << " -> " << hex_of(out);
    }

    {
        std::string out;
        cbor_append_bytes(out, "");
        EXPECT_EQ(out, bytes_of_hex("40")) << hex_of(out);
    }
    {
        std::string out;
        cbor_append_bytes(out, bytes_of_hex("01 02 03"));
        EXPECT_EQ(out, bytes_of_hex("43 01 02 03")) << hex_of(out);
    }

    struct TextCase {
        std::string_view text;
        std::string_view hex;
    };
    const TextCase text_cases[] = {
        {"", "60"},
        {"a", "61 61"},
        {"IETF", "64 49 45 54 46"},
        {"\xc3\xbc", "62 c3 bc"},
    };
    for (const auto& tc : text_cases) {
        std::string out;
        cbor_append_text(out, tc.text);
        EXPECT_EQ(out, bytes_of_hex(tc.hex)) << hex_of(out);
    }

    {
        std::string out;
        cbor_append_array_head(out, 0);
        EXPECT_EQ(out, bytes_of_hex("80")) << hex_of(out);
    }
    {
        std::string out;
        cbor_append_array_head(out, 25);
        EXPECT_EQ(out, bytes_of_hex("98 19")) << hex_of(out);
    }
    {
        std::string out;
        cbor_append_map_head(out, 1);
        EXPECT_EQ(out, bytes_of_hex("a1")) << hex_of(out);
    }
    {
        std::string out_false;
        cbor_append_bool(out_false, false);
        EXPECT_EQ(out_false, bytes_of_hex("f4")) << hex_of(out_false);

        std::string out_true;
        cbor_append_bool(out_true, true);
        EXPECT_EQ(out_true, bytes_of_hex("f5")) << hex_of(out_true);
    }
    {
        std::string out;
        cbor_append_null(out);
        EXPECT_EQ(out, bytes_of_hex("f6")) << hex_of(out);
    }

    struct FloatCase {
        double value;
        std::string_view hex;
    };
    const FloatCase float_cases[] = {
        {1.0, "fb 3f f0 00 00 00 00 00 00"},
        {1.5, "fb 3f f8 00 00 00 00 00 00"},
        {-0.0, "fb 80 00 00 00 00 00 00 00"},
        {100000.0, "fb 40 f8 6a 00 00 00 00 00"},
    };
    for (const auto& tc : float_cases) {
        std::string out;
        cbor_append_float64(out, tc.value);
        EXPECT_EQ(out, bytes_of_hex(tc.hex)) << hex_of(out);
    }
}

TEST(RecordV3Cbor, ReaderReadsEveryGoldenBack) {
    struct UintCase {
        std::uint64_t value;
        std::string_view hex;
    };
    const UintCase uint_cases[] = {
        {0ULL, "00"},
        {23ULL, "17"},
        {24ULL, "18 18"},
        {255ULL, "18 ff"},
        {256ULL, "19 01 00"},
        {65535ULL, "19 ff ff"},
        {65536ULL, "1a 00 01 00 00"},
        {4294967295ULL, "1a ff ff ff ff"},
        {4294967296ULL, "1b 00 00 00 01 00 00 00 00"},
        {18446744073709551615ULL, "1b ff ff ff ff ff ff ff ff"},
    };
    for (const auto& tc : uint_cases) {
        const std::string raw = bytes_of_hex(tc.hex);
        CborReader reader(raw);
        EXPECT_EQ(reader.peek_head().major, 0u);
        EXPECT_EQ(reader.read_uint(), tc.value);
        EXPECT_TRUE(reader.at_end());
    }

    struct IntCase {
        std::int64_t value;
        std::string_view hex;
    };
    const IntCase int_cases[] = {
        {-1LL, "20"},
        {-24LL, "37"},
        {-25LL, "38 18"},
        {std::numeric_limits<std::int64_t>::min(), "3b 7f ff ff ff ff ff ff ff"},
        {std::numeric_limits<std::int64_t>::max(), "1b 7f ff ff ff ff ff ff ff"},
    };
    for (const auto& tc : int_cases) {
        const std::string raw = bytes_of_hex(tc.hex);
        CborReader reader(raw);
        EXPECT_EQ(reader.read_int(), tc.value);
        EXPECT_TRUE(reader.at_end());
    }

    {
        const std::string raw = bytes_of_hex("1b 7f ff ff ff ff ff ff ff");
        CborReader reader(raw);
        EXPECT_EQ(reader.read_int(), std::numeric_limits<std::int64_t>::max());
        EXPECT_TRUE(reader.at_end());
    }

    {
        const std::string raw = bytes_of_hex("40");
        CborReader reader(raw);
        EXPECT_EQ(reader.read_bytes(), "");
        EXPECT_TRUE(reader.at_end());
    }
    {
        const std::string raw = bytes_of_hex("43 01 02 03");
        CborReader reader(raw);
        EXPECT_EQ(reader.read_bytes(), bytes_of_hex("01 02 03"));
        EXPECT_TRUE(reader.at_end());
    }

    struct TextCase {
        std::string_view text;
        std::string_view hex;
    };
    const TextCase text_cases[] = {
        {"", "60"},
        {"a", "61 61"},
        {"IETF", "64 49 45 54 46"},
        {"\xc3\xbc", "62 c3 bc"},
    };
    for (const auto& tc : text_cases) {
        const std::string raw = bytes_of_hex(tc.hex);
        CborReader reader(raw);
        EXPECT_EQ(reader.read_text(), tc.text);
        EXPECT_TRUE(reader.at_end());
    }

    {
        const std::string raw = bytes_of_hex("80");
        CborReader reader(raw);
        EXPECT_EQ(reader.read_array(), 0ULL);
        EXPECT_TRUE(reader.at_end());
    }
    {
        const std::string head_only = bytes_of_hex("98 19");
        expect_refusal([&] { (void)CborReader(head_only).read_array(); }, RecordV3ErrorCode::Truncated);
        CborReader head_reader(head_only);
        const CborHead head = head_reader.read_head();
        EXPECT_EQ(head.major, 4u);
        EXPECT_EQ(head.argument, 25ULL);
        EXPECT_TRUE(head_reader.at_end());

        std::string with_items = head_only + std::string(25, '\x00');
        CborReader array_reader(with_items);
        EXPECT_EQ(array_reader.read_array(), 25ULL);
        for (int i = 0; i < 25; ++i) {
            EXPECT_EQ(array_reader.read_uint(), 0ULL);
        }
        EXPECT_TRUE(array_reader.at_end());
    }
    {
        const std::string head_only = bytes_of_hex("a1");
        expect_refusal([&] { (void)CborReader(head_only).read_map(); }, RecordV3ErrorCode::Truncated);
        CborReader head_reader(head_only);
        const CborHead head = head_reader.read_head();
        EXPECT_EQ(head.major, 5u);
        EXPECT_EQ(head.argument, 1ULL);
        EXPECT_TRUE(head_reader.at_end());

        std::string with_pair = head_only + std::string(2, '\x00');
        CborReader map_reader(with_pair);
        EXPECT_EQ(map_reader.read_map(), 1ULL);
        EXPECT_EQ(map_reader.read_uint(), 0ULL);
        EXPECT_EQ(map_reader.read_uint(), 0ULL);
        EXPECT_TRUE(map_reader.at_end());
    }

    {
        const std::string raw_false = bytes_of_hex("f4");
        CborReader reader_false(raw_false);
        EXPECT_FALSE(reader_false.read_bool());
        EXPECT_TRUE(reader_false.at_end());

        const std::string raw_true = bytes_of_hex("f5");
        CborReader reader_true(raw_true);
        EXPECT_TRUE(reader_true.read_bool());
        EXPECT_TRUE(reader_true.at_end());
    }
    {
        const std::string raw = bytes_of_hex("f6");
        CborReader reader(raw);
        EXPECT_TRUE(reader.next_is_null());
        reader.read_null();
        EXPECT_TRUE(reader.at_end());
    }

    struct FloatCase {
        double value;
        std::string_view hex;
    };
    const FloatCase float_cases[] = {
        {1.0, "fb 3f f0 00 00 00 00 00 00"},
        {1.5, "fb 3f f8 00 00 00 00 00 00"},
        {-0.0, "fb 80 00 00 00 00 00 00 00"},
        {100000.0, "fb 40 f8 6a 00 00 00 00 00"},
    };
    for (const auto& tc : float_cases) {
        const std::string raw = bytes_of_hex(tc.hex);
        CborReader reader(raw);
        const double actual = reader.read_float64();
        EXPECT_EQ(std::bit_cast<std::uint64_t>(actual), std::bit_cast<std::uint64_t>(tc.value));
        EXPECT_TRUE(reader.at_end());
    }
}

TEST(RecordV3Cbor, ReaderRefusals) {
    expect_refusal([] { CborReader("").read_head(); }, RecordV3ErrorCode::Truncated);
    expect_refusal([] { CborReader(bytes_of_hex("18")).read_uint(); }, RecordV3ErrorCode::Truncated);
    expect_refusal([] { CborReader(bytes_of_hex("18 17")).read_uint(); }, RecordV3ErrorCode::NonMinimalHead);
    expect_refusal([] { CborReader(bytes_of_hex("19 00 ff")).read_uint(); }, RecordV3ErrorCode::NonMinimalHead);
    expect_refusal([] { CborReader(bytes_of_hex("1a 00 00 ff ff")).read_uint(); }, RecordV3ErrorCode::NonMinimalHead);
    expect_refusal([] { CborReader(bytes_of_hex("1b 00 00 00 00 ff ff ff ff")).read_uint(); },
                   RecordV3ErrorCode::NonMinimalHead);
    expect_refusal([] { CborReader(bytes_of_hex("1c")).read_uint(); }, RecordV3ErrorCode::ReservedAdditionalInfo);
    expect_refusal([] { CborReader(bytes_of_hex("1f")).read_uint(); }, RecordV3ErrorCode::IndefiniteLength);
    expect_refusal([] { CborReader(bytes_of_hex("5f")).read_bytes(); }, RecordV3ErrorCode::IndefiniteLength);
    expect_refusal([] { CborReader(bytes_of_hex("9f")).read_array(); }, RecordV3ErrorCode::IndefiniteLength);
    expect_refusal([] { CborReader(bytes_of_hex("43 01 02")).read_bytes(); }, RecordV3ErrorCode::Truncated);
    expect_refusal([] { CborReader(bytes_of_hex("61")).read_text(); }, RecordV3ErrorCode::Truncated);
    expect_refusal([] { CborReader(bytes_of_hex("61 61")).read_uint(); }, RecordV3ErrorCode::WrongMajorType);
    expect_refusal([] { CborReader(bytes_of_hex("00")).read_text(); }, RecordV3ErrorCode::WrongMajorType);
    expect_refusal([] { CborReader(bytes_of_hex("f6")).read_bool(); }, RecordV3ErrorCode::WrongMajorType);
    expect_refusal([] { CborReader(bytes_of_hex("1b 80 00 00 00 00 00 00 00")).read_int(); },
                   RecordV3ErrorCode::IntegerOutOfRange);
    expect_refusal([] { CborReader(bytes_of_hex("3b 80 00 00 00 00 00 00 00")).read_int(); },
                   RecordV3ErrorCode::IntegerOutOfRange);
    expect_refusal([] { (void)CborReader(bytes_of_hex("c0 00")).read_item(4); }, RecordV3ErrorCode::UnsupportedTag);
    expect_refusal([] { (void)CborReader(bytes_of_hex("f7")).read_item(4); },
                   RecordV3ErrorCode::UnsupportedSimpleValue);
    expect_refusal([] { (void)CborReader(bytes_of_hex("f8 20")).read_item(4); },
                   RecordV3ErrorCode::UnsupportedSimpleValue);
    expect_refusal([] { (void)CborReader(bytes_of_hex("f9 3c 00")).read_item(4); },
                   RecordV3ErrorCode::UnsupportedSimpleValue);
    expect_refusal([] { (void)CborReader(bytes_of_hex("fa 3f c0 00 00")).read_item(4); },
                   RecordV3ErrorCode::UnsupportedSimpleValue);
    expect_refusal([] { (void)CborReader(bytes_of_hex("fb 3f f0 00")).read_item(4); }, RecordV3ErrorCode::Truncated);
    expect_refusal([] { (void)CborReader(bytes_of_hex("82 01")).read_item(4); }, RecordV3ErrorCode::Truncated);
    expect_refusal([] { (void)CborReader(bytes_of_hex("9b 00 00 00 01 00 00 00 00")).read_item(4); },
                   RecordV3ErrorCode::Truncated);
    expect_refusal([] { (void)CborReader(bytes_of_hex("a1 01")).read_item(4); }, RecordV3ErrorCode::Truncated);
    expect_refusal([] { (void)CborReader(bytes_of_hex("81 81 80")).read_item(2); }, RecordV3ErrorCode::DepthExceeded);

    {
        const std::string raw = bytes_of_hex("1b 80 00 00 00 00 00 00 00");
        CborReader reader(raw);
        EXPECT_EQ(reader.read_uint(), 9223372036854775808ULL);
        EXPECT_TRUE(reader.at_end());
    }
}

TEST(RecordV3Cbor, ReadItemReturnsOneWholeItem) {
    struct GoodCase {
        std::string_view input_hex;
        std::size_t max_depth;
        std::string_view expected_hex;
        std::size_t expected_offset;
    };
    const GoodCase good_cases[] = {
        {"83 01 61 61 f6 00", 2, "83 01 61 61 f6", 5},
        {"a1 61 61 80", 2, "a1 61 61 80", 4},
        {"81 81 80", 3, "81 81 80", 3},
        {"00", 0, "00", 1},
        {"80", 1, "80", 1},
    };
    for (const auto& tc : good_cases) {
        const std::string raw = bytes_of_hex(tc.input_hex);
        CborReader reader(raw);
        const std::string_view item = reader.read_item(tc.max_depth);
        EXPECT_EQ(item, bytes_of_hex(tc.expected_hex)) << hex_of(item);
        EXPECT_EQ(reader.offset(), tc.expected_offset);
    }

    expect_refusal([] { (void)CborReader(bytes_of_hex("80")).read_item(0); }, RecordV3ErrorCode::DepthExceeded);

    {
        constexpr std::size_t kDeep = 5000;
        std::string deep(kDeep, static_cast<char>(0x81u));
        deep.push_back('\x00');
        CborReader ok_reader(deep);
        EXPECT_EQ(ok_reader.read_item(kDeep), deep);
        EXPECT_TRUE(ok_reader.at_end());
        expect_refusal([&] { (void)CborReader(deep).read_item(kDeep - 1); }, RecordV3ErrorCode::DepthExceeded);
    }
}

TEST(RecordV3Segment, HeaderGolden) {
    {
        const SegmentHeader h{0, 0, 1, 38};
        const std::string encoded = encode_segment_header(h);
        EXPECT_EQ(encoded, bytes_of_hex("84 00 00 01 18 26")) << hex_of(encoded);
        EXPECT_EQ(decode_segment_header(encoded), h);
    }
    {
        const SegmentHeader h{3, 7, 300, 70000};
        const std::string encoded = encode_segment_header(h);
        EXPECT_EQ(encoded, bytes_of_hex("84 03 07 19 01 2c 1a 00 01 11 70")) << hex_of(encoded);
        EXPECT_EQ(decode_segment_header(encoded), h);
    }
}

TEST(RecordV3Segment, HeaderRefusals) {
    struct Case {
        std::string_view hex;
        RecordV3ErrorCode code;
    };
    const Case cases[] = {
        {"83 00 00 01", RecordV3ErrorCode::BadHeader},
        {"85 00 00 01 00 00", RecordV3ErrorCode::BadHeader},
        {"a4 00 00 01 00 00 00 00 00", RecordV3ErrorCode::BadHeader},
        {"84 00 00 01 61 61", RecordV3ErrorCode::BadHeader},
        {"84 00 00 01 18 26 00", RecordV3ErrorCode::TrailingBytes},
        {"84 00 00 01 18 05", RecordV3ErrorCode::NonMinimalHead},
        {"84 00 00 01", RecordV3ErrorCode::Truncated},
    };
    for (const auto& tc : cases) {
        const std::string raw = bytes_of_hex(tc.hex);
        expect_refusal([&raw] { (void)decode_segment_header(raw); }, tc.code);
    }
}

TEST(RecordV3Segment, EntryAndSegmentGolden) {
    const std::string id = sample_own_id();
    const SegmentEntry e1{3, 1, id, bytes_of_hex("80")};
    const SegmentEntry e2{12, 8, std::nullopt, bytes_of_hex("82 01 61 61")};
    const SegmentEntry e3{300, 70000, id, bytes_of_hex("82 01 61 61")};

    const std::string e1_expected = bytes_of_hex(
        "84 03 01 58 20 00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f "
        "10 11 12 13 14 15 16 17 18 19 1a 1b 1c 1d 1e 1f 80");
    const std::string e2_expected = bytes_of_hex("84 0c 08 f6 82 01 61 61");
    const std::string e3_expected = bytes_of_hex(
        "84 19 01 2c 1a 00 01 11 70 58 20 "
        "00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f "
        "10 11 12 13 14 15 16 17 18 19 1a 1b 1c 1d 1e 1f "
        "82 01 61 61");

    {
        std::string b1;
        append_segment_entry(b1, e1, rules());
        EXPECT_EQ(b1.size(), 38u);
        EXPECT_EQ(b1, e1_expected) << hex_of(b1);

        std::string b2;
        append_segment_entry(b2, e2, rules());
        EXPECT_EQ(b2, e2_expected) << hex_of(b2);

        std::string b3;
        append_segment_entry(b3, e3, rules());
        EXPECT_EQ(b3.size(), 47u);
        EXPECT_EQ(b3, e3_expected) << hex_of(b3);
    }

    CodecProfileTable table;
    EXPECT_EQ(table.intern(profile0(), rules()), 0ULL);

    const Segment seg = encode_segment(0, 0, {e1, e2}, table, rules());
    EXPECT_EQ(seg.body, e1_expected + e2_expected);
    EXPECT_EQ(seg.body.size(), 46u);
    EXPECT_EQ(seg.header, bytes_of_hex("84 00 00 02 18 2e")) << hex_of(seg.header);

    const DecodedSegment decoded = decode_segment(seg, table, rules());
    EXPECT_EQ(decoded.header, (SegmentHeader{0, 0, 2, 46}));
    EXPECT_EQ(decoded.profile, profile0());
    ASSERT_EQ(decoded.entries.size(), 2u);
    EXPECT_EQ(decoded.entries[0], e1);
    EXPECT_EQ(decoded.entries[1], e2);
}

TEST(RecordV3Segment, ProfileTable) {
    const ContainerRules r = rules();
    CodecProfileTable table;

    const CodecProfile p0{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL};
    const CodecProfile p1{1, 2, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL};
    const CodecProfile p2{1, 1, 1, 7ULL, 19ULL, 3, 4ULL};

    EXPECT_EQ(table.intern(p0, r), 0ULL);
    EXPECT_EQ(table.intern(p0, r), 0ULL);
    EXPECT_EQ(table.profiles().size(), 1u);
    EXPECT_EQ(table.intern(p1, rules_writing(2)), 1ULL);

    expect_refusal([&] { (void)table.intern(CodecProfile{2, 1, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL}, r); },
                   RecordV3ErrorCode::UnknownContainerVersion);
    expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 9, std::nullopt, std::nullopt}, r); },
                   RecordV3ErrorCode::UnknownCodec);
    expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 0, 5ULL, std::nullopt, std::nullopt, 8ULL}, r); },
                   RecordV3ErrorCode::BadProfile);
    expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 0, std::nullopt, 19ULL, std::nullopt, 8ULL}, r); },
                   RecordV3ErrorCode::BadProfile);
    expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 1, std::nullopt, std::nullopt, 3, 4ULL}, r); },
                   RecordV3ErrorCode::BadProfile);

    // The level belongs to a profile of the streamed construction and to no other.
    expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt, 3, 8ULL}, r); },
                   RecordV3ErrorCode::BadProfile);
    expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 1, 7ULL, 19ULL, std::nullopt, 4ULL}, r); },
                   RecordV3ErrorCode::BadProfile);
    EXPECT_EQ(table.profiles().size(), 2u);

    EXPECT_EQ(table.intern(p2, r), 2ULL);
    expect_refusal([&] { (void)table.at(3); }, RecordV3ErrorCode::UnknownProfile);

    // Two profiles that differ only in the level are two profiles.
    const CodecProfile p3{1, 1, 1, 7ULL, 19ULL, 1, 4ULL};
    EXPECT_EQ(table.intern(p3, r), 3ULL);
    EXPECT_EQ(table.intern(p2, r), 2ULL);
    EXPECT_EQ(table.at(3).level, std::optional<std::int64_t>{1});

    // Every profile declares its restart frame size, the uncompressed construction's too; interning checks that it
    // is not 0, and two profiles that differ only in it are two profiles.
    expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt}, r); },
                   RecordV3ErrorCode::BadProfile);
    expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 1, 7ULL, 19ULL, 3}, r); },
                   RecordV3ErrorCode::BadProfile);
    expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 1, 7ULL, 19ULL, 3, 0ULL}, r); },
                   RecordV3ErrorCode::BadProfile);
    const CodecProfile p4{1, 1, 1, 7ULL, 19ULL, 3, 5ULL};
    EXPECT_EQ(table.intern(p4, r), 4ULL);
    EXPECT_EQ(table.at(4).restart_frame_k, std::optional<std::uint64_t>{5});
    expect_refusal([&] { (void)CodecProfileTable::restore({p0, CodecProfile{1, 1, 1, 7ULL, 19ULL, 3}}, r); },
                   RecordV3ErrorCode::BadProfile);
    expect_refusal(
        [&] {
            const CodecProfile codec_zero_without_k{1, 2, 0, std::nullopt, std::nullopt};
            (void)CodecProfileTable::restore({p0, codec_zero_without_k}, r);
        },
        RecordV3ErrorCode::BadProfile);
    // A stored table is read back without the checks of the values a frame is written with.
    const CodecProfile      zero_k{1, 1, 1, 7ULL, 19ULL, 3, 0ULL};
    CodecProfileTable       with_zero_k = CodecProfileTable::restore({p0, zero_k}, r);
    EXPECT_EQ(with_zero_k.at(1), zero_k);
    expect_refusal([&] { (void)with_zero_k.intern(zero_k, r); }, RecordV3ErrorCode::BadProfile);

    expect_refusal([&] { (void)CodecProfileTable::restore({p0, p1, p0}, r); }, RecordV3ErrorCode::BadProfile);
    expect_refusal(
        [&] { (void)CodecProfileTable::restore({p0, CodecProfile{1, 1, 1, 7ULL, 19ULL, std::nullopt, 4ULL}}, r); },
                   RecordV3ErrorCode::BadProfile);
    expect_refusal(
        [&] { (void)CodecProfileTable::restore({p0, CodecProfile{1, 2, 0, std::nullopt, std::nullopt, 3, 8ULL}}, r); },
        RecordV3ErrorCode::BadProfile);

    const CodecProfileTable restored = CodecProfileTable::restore({p0, p1}, r);
    EXPECT_EQ(restored.at(1), p1);
    const CodecProfileTable with_levels = CodecProfileTable::restore({p0, p2, p3}, r);
    EXPECT_EQ(with_levels.at(1), p2);
    EXPECT_EQ(with_levels.at(2), p3);
}

const CodecProfile kStreamedProfile{1, 1, 1, 7ULL, 19ULL, 3, 4ULL};

TEST(RecordV3Segment, AProfileNamesAFieldTableVersionTheRulesDeclare) {
    using C = RecordV3ErrorCode;
    const ContainerRules r = rules();
    const std::uint64_t  undeclared = *std::max_element(r.field_table_versions.begin(), r.field_table_versions.end()) + 1;
    const CodecProfile   valid{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL};
    const CodecProfile   past_the_declared{1, undeclared, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL};
    const CodecProfile   zero{1, 0, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL};
    CodecProfile         streamed_past = kStreamedProfile;
    streamed_past.field_table_version = undeclared;

    CodecProfileTable table;
    ASSERT_EQ(table.intern(valid, r), 0ULL);
    for (const CodecProfile& profile : {past_the_declared, zero, streamed_past}) {
        expect_refusal([&] { (void)table.intern(profile, r); }, C::UnknownFieldTableVersion);
        expect_refusal([&] { (void)CodecProfileTable::restore({valid, profile}, r); }, C::UnknownFieldTableVersion);
    }
    EXPECT_EQ(table.profiles().size(), 1u);

    // Rules that declare no field table version read none.
    ContainerRules none_declared = r;
    none_declared.field_table_versions.clear();
    CodecProfileTable fresh;
    expect_refusal([&] { (void)fresh.intern(valid, none_declared); }, C::UnknownFieldTableVersion);
    expect_refusal([&] { (void)CodecProfileTable::restore({valid}, none_declared); }, C::UnknownFieldTableVersion);
    EXPECT_TRUE(fresh.profiles().empty());

    // The version is checked after the container version and the codec, and before the parameters of the codec.
    expect_refusal([&] { (void)table.intern(CodecProfile{2, undeclared, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL}, r); },
                   C::UnknownContainerVersion);
    expect_refusal([&] { (void)table.intern(CodecProfile{1, undeclared, 9, std::nullopt, std::nullopt}, r); },
                   C::UnknownCodec);
    expect_refusal([&] { (void)table.intern(CodecProfile{1, undeclared, 0, 5ULL, std::nullopt, std::nullopt, 8ULL}, r); },
                   C::UnknownFieldTableVersion);
    expect_refusal([&] { (void)CodecProfileTable::restore({CodecProfile{1, undeclared, 0, 5ULL, std::nullopt, std::nullopt, 8ULL}}, r); },
                   C::UnknownFieldTableVersion);
}

TEST(RecordV3Segment, InternRefusesAProfileOfADecodableVersionThatIsNotTheWriteVersion) {
    using C = RecordV3ErrorCode;
    // A table stored by a build that wrote version 1 is read by a build that reads 1 and 2 and writes 2.
    const ContainerRules  reads_both_writes_two = rules_writing(2);
    const CodecProfile    old_plain{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL};
    CodecProfile          old_streamed = kStreamedProfile;
    CodecProfile          current_plain = old_plain;
    current_plain.field_table_version = 2;
    ASSERT_EQ(old_streamed.field_table_version, 1u);

    CodecProfileTable table = CodecProfileTable::restore({old_plain, old_streamed}, reads_both_writes_two);
    EXPECT_EQ(table.at(0), old_plain);
    EXPECT_EQ(table.at(1), old_streamed);

    // The profiles of the older version are read, and are not handed to a writer: not when equal to a stored one
    // (the early return of intern), and not when new.
    expect_refusal([&] { (void)table.intern(old_plain, reads_both_writes_two); }, C::UnknownFieldTableVersion);
    expect_refusal([&] { (void)table.intern(old_streamed, reads_both_writes_two); }, C::UnknownFieldTableVersion);
    CodecProfile other_old = old_streamed;
    other_old.restart_frame_k = 5;
    expect_refusal([&] { (void)table.intern(other_old, reads_both_writes_two); }, C::UnknownFieldTableVersion);
    EXPECT_EQ(table.profiles().size(), 2u);

    // A profile of the write version is interned, and again to the same id.
    EXPECT_EQ(table.intern(current_plain, reads_both_writes_two), 2ULL);
    EXPECT_EQ(table.intern(current_plain, reads_both_writes_two), 2ULL);
    EXPECT_EQ(table.profiles().size(), 3u);

    // A stored profile of the write version is handed out as it was.
    CodecProfileTable restored = CodecProfileTable::restore({current_plain}, reads_both_writes_two);
    EXPECT_EQ(restored.intern(current_plain, reads_both_writes_two), 0ULL);

    // A write version that the rules do not read is no write version.
    ContainerRules writes_unread = rules();
    writes_unread.write_field_table_version = 3;
    CodecProfileTable fresh;
    expect_refusal([&] { (void)fresh.intern(CodecProfile{1, 3, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL}, writes_unread); },
                   C::UnknownFieldTableVersion);
}

TEST(RecordV3Segment, AProfileOfAConstructionTheBuildCannotUseIsRefused) {
    using C = RecordV3ErrorCode;
    const auto rules_with_streamed = [](bool encodes, bool decodes) {
        ContainerRules r = rules();
        for (CodecDeclaration& declaration : r.codecs) {
            if (declaration.construction == CodecConstruction::StreamedZstd) {
                declaration.encodes = encodes;
                declaration.decodes = decodes;
            }
        }
        return r;
    };
    const ContainerRules both = rules_with_streamed(true, true);
    const ContainerRules decode_only = rules_with_streamed(false, true);
    const ContainerRules encode_only = rules_with_streamed(true, false);
    const ContainerRules neither = rules_with_streamed(false, false);
    const CodecProfile   plain{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL};

    // A build that cannot encode the construction refuses to intern it, whatever the table holds.
    CodecProfileTable table;
    ASSERT_EQ(table.intern(plain, neither), 0ULL);
    expect_refusal([&] { (void)table.intern(kStreamedProfile, decode_only); }, C::CodecUnavailable);
    expect_refusal([&] { (void)table.intern(kStreamedProfile, neither); }, C::CodecUnavailable);
    EXPECT_EQ(table.profiles().size(), 1u);
    EXPECT_EQ(table.intern(kStreamedProfile, encode_only), 1ULL);

    // The same profile read back from a store: refused by a build that cannot decode it.
    expect_refusal([&] { (void)CodecProfileTable::restore({plain, kStreamedProfile}, encode_only); },
                   C::CodecUnavailable);
    expect_refusal([&] { (void)CodecProfileTable::restore({plain, kStreamedProfile}, neither); },
                   C::CodecUnavailable);
    EXPECT_EQ(CodecProfileTable::restore({plain, kStreamedProfile}, decode_only).at(1), kStreamedProfile);
    EXPECT_EQ(CodecProfileTable::restore({plain, kStreamedProfile}, both).at(1), kStreamedProfile);

    // An equal profile that a table holds is refused at intern as well: the check does not wait for a search.
    CodecProfileTable restored = CodecProfileTable::restore({plain, kStreamedProfile}, decode_only);
    expect_refusal([&] { (void)restored.intern(kStreamedProfile, decode_only); }, C::CodecUnavailable);
    EXPECT_EQ(restored.intern(kStreamedProfile, both), 1ULL);

    // A construction every build handles is not affected by the flags of another.
    EXPECT_EQ(CodecProfileTable::restore({plain}, neither).at(0), plain);

    // A profile that does not fit its construction is refused for that before it is refused for the build.
    expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 1, std::nullopt, std::nullopt, 3, 4ULL}, neither); },
                   C::BadProfile);
    expect_refusal(
        [&] { (void)CodecProfileTable::restore({CodecProfile{1, 1, 1, std::nullopt, std::nullopt, 3, 4ULL}}, neither); },
        C::BadProfile);
}

TEST(RecordV3Segment, EncodeSegmentRefusesAStoredProfileOfAnOlderFieldTableVersion) {
    using C = RecordV3ErrorCode;
    const ContainerRules            writes_one = rules();
    const ContainerRules            reads_both_writes_two = rules_writing(2);
    const CodecProfile              old_plain = profile0();
    const std::vector<SegmentEntry> entries{SegmentEntry{3, 1, sample_own_id(), bytes_of_hex("80")}};

    // A segment written by a build that writes version 1, and the table it was written under.
    CodecProfileTable written;
    ASSERT_EQ(written.intern(old_plain, writes_one), 0ULL);
    const Segment stored = encode_segment(0, 0, entries, written, writes_one);

    // A build that reads 1 and 2 and writes 2 restores the table: its profile is read, and is not written under.
    CodecProfileTable table = CodecProfileTable::restore({old_plain}, reads_both_writes_two);
    expect_refusal([&] { (void)encode_segment(0, 0, entries, table, reads_both_writes_two); },
                   C::UnknownFieldTableVersion);
    expect_refusal([&] { (void)encode_segment(0, 7, {}, table, reads_both_writes_two); },
                   C::UnknownFieldTableVersion);
    EXPECT_EQ(table.profiles().size(), 1u);
    EXPECT_EQ(decode_segment(stored, table, reads_both_writes_two).entries, entries);

    // Control: a profile of the write version in the same table is written under, and read back; the stored profile
    // is still refused beside it.
    CodecProfile current_plain = old_plain;
    current_plain.field_table_version = 2;
    ASSERT_EQ(table.intern(current_plain, reads_both_writes_two), 1ULL);
    const Segment current = encode_segment(1, 0, entries, table, reads_both_writes_two);
    EXPECT_EQ(current.body, stored.body);
    const DecodedSegment decoded = decode_segment(current, table, reads_both_writes_two);
    EXPECT_EQ(decoded.header.profile_id, 1ULL);
    EXPECT_EQ(decoded.entries, entries);
    expect_refusal([&] { (void)encode_segment(0, 0, entries, table, reads_both_writes_two); },
                   C::UnknownFieldTableVersion);
}

TEST(RecordV3Segment, EncodeSegmentRefusesACodecTheRulesDeclareAsNotEncoded) {
    using C = RecordV3ErrorCode;
    const auto rules_with_plain = [](bool encodes, bool decodes) {
        ContainerRules r = rules();
        for (CodecDeclaration& declaration : r.codecs) {
            if (declaration.construction == CodecConstruction::None) {
                declaration.encodes = encodes;
                declaration.decodes = decodes;
            }
        }
        return r;
    };
    const ContainerRules            both = rules_with_plain(true, true);
    const ContainerRules            decode_only = rules_with_plain(false, true);
    const CodecProfile              plain = profile0();
    const std::vector<SegmentEntry> entries{SegmentEntry{3, 1, sample_own_id(), bytes_of_hex("80")}};

    CodecProfileTable table;
    ASSERT_EQ(table.intern(plain, both), 0ULL);
    const Segment stored = encode_segment(0, 0, entries, table, both);

    // The profile is restored under rules that declare the codec as decoded, and is read, and is not written under.
    const CodecProfileTable restored = CodecProfileTable::restore({plain}, decode_only);
    expect_refusal([&] { (void)encode_segment(0, 0, entries, restored, decode_only); }, C::CodecUnavailable);
    EXPECT_EQ(decode_segment(stored, restored, decode_only).entries, entries);

    // Control: the same table under rules that declare the codec as encoded.
    EXPECT_EQ(encode_segment(0, 0, entries, restored, both), stored);
}

TEST(RecordV3Segment, TheRuleForWritingUnderAProfileChecksTheVersionTheCodecTheEncoderAndTheFieldTableVersion) {
    using C = RecordV3ErrorCode;
    const ContainerRules writes_two = rules_writing(2);
    const CodecProfile   current{1, 2, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL};
    const auto           expect_refused = [](const CodecProfile& profile, const ContainerRules& r, C code) {
        expect_refusal([&] { require_writable_profile(profile, r); }, code);
    };
    EXPECT_NO_THROW(require_writable_profile(current, writes_two));

    // Each condition alone.
    CodecProfile older = current;
    older.field_table_version = 1;
    CodecProfile other_container = current;
    other_container.container_version = 9;
    CodecProfile other_codec = current;
    other_codec.codec_id = 9;
    ContainerRules not_encoded = writes_two;
    not_encoded.codecs[0].encodes = false;
    expect_refused(older, writes_two, C::UnknownFieldTableVersion);
    expect_refused(other_container, writes_two, C::UnknownContainerVersion);
    expect_refused(other_codec, writes_two, C::UnknownCodec);
    expect_refused(current, not_encoded, C::CodecUnavailable);

    // Several at once: the container version first, then the codec, then the encoder, then the field table version.
    CodecProfile container_and_codec = other_container;
    container_and_codec.codec_id = 9;
    container_and_codec.field_table_version = 1;
    expect_refused(container_and_codec, not_encoded, C::UnknownContainerVersion);
    CodecProfile codec_and_version = other_codec;
    codec_and_version.field_table_version = 1;
    expect_refused(codec_and_version, not_encoded, C::UnknownCodec);
    expect_refused(older, not_encoded, C::CodecUnavailable);

    // What intern accepts is writable, and what intern refuses for the build or the version is not.
    CodecProfileTable table;
    ASSERT_EQ(table.intern(current, writes_two), 0ULL);
    EXPECT_NO_THROW(require_writable_profile(table.at(0), writes_two));
    expect_refusal([&] { (void)table.intern(older, writes_two); }, C::UnknownFieldTableVersion);
    expect_refusal([&] { (void)table.intern(current, not_encoded); }, C::CodecUnavailable);
}

TEST(RecordV3Segment, DecodeRefusals) {
    const ContainerRules r = rules();
    CodecProfileTable table;
    ASSERT_EQ(table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL}, r), 0ULL);
    ASSERT_EQ(table.intern(CodecProfile{1, 2, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL}, rules_writing(2)), 1ULL);
    ASSERT_EQ(table.intern(CodecProfile{1, 1, 1, 7ULL, 19ULL, 3, 4ULL}, r), 2ULL);

    const std::string id = sample_own_id();
    const SegmentEntry e1{3, 1, id, bytes_of_hex("80")};
    const SegmentEntry e2{12, 8, std::nullopt, bytes_of_hex("82 01 61 61")};
    const Segment base = encode_segment(0, 0, {e1, e2}, table, r);
    const std::string e2_bytes = bytes_of_hex("84 0c 08 f6 82 01 61 61");

    {
        Segment s = base;
        s.header = encode_segment_header({5, 0, 2, 46});
        expect_refusal([&] { (void)decode_segment(s, table, r); }, RecordV3ErrorCode::UnknownProfile);
    }
    {
        Segment s = base;
        s.header = encode_segment_header({2, 0, 2, 46});
        expect_refusal([&] { (void)decode_segment(s, table, r); }, RecordV3ErrorCode::CodecUnavailable);
    }
    {
        expect_refusal([&] { (void)encode_segment(2, 0, {e1, e2}, table, r); }, RecordV3ErrorCode::CodecUnavailable);

        // Rules that do not declare the profile's container version neither write nor read it.
        ContainerRules dropped_version = r;
        dropped_version.container_versions = {2};
        expect_refusal([&] { (void)encode_segment(0, 0, {}, table, dropped_version); },
                       RecordV3ErrorCode::UnknownContainerVersion);
        expect_refusal([&] { (void)encode_segment(0, 0, {e1, e2}, table, dropped_version); },
                       RecordV3ErrorCode::UnknownContainerVersion);
        expect_refusal([&] { (void)encode_segment(2, 0, {}, table, dropped_version); },
                       RecordV3ErrorCode::UnknownContainerVersion);
        expect_refusal([&] { (void)decode_segment(base, table, dropped_version); },
                       RecordV3ErrorCode::UnknownContainerVersion);
    }
    {
        Segment s = base;
        s.header = encode_segment_header({0, 0, 2, 47});
        expect_refusal([&] { (void)decode_segment(s, table, r); }, RecordV3ErrorCode::BodyLengthMismatch);
    }
    {
        ContainerRules exact_rules = r;
        exact_rules.max_body_bytes = 46;
        EXPECT_EQ(encode_segment(0, 0, {e1, e2}, table, exact_rules), base);
        EXPECT_EQ(decode_segment(base, table, exact_rules).entries, (std::vector<SegmentEntry>{e1, e2}));

        ContainerRules small_rules = r;
        small_rules.max_body_bytes = 45;
        expect_refusal([&] { (void)decode_segment(base, table, small_rules); }, RecordV3ErrorCode::BodyTooLarge);
        expect_refusal([&] { (void)encode_segment(0, 0, {e1, e2}, table, small_rules); },
                       RecordV3ErrorCode::BodyTooLarge);
    }
    {
        Segment s = base;
        s.header = encode_segment_header({0, 0, 3, 46});
        expect_refusal([&] { (void)decode_segment(s, table, r); }, RecordV3ErrorCode::EntryCountMismatch);
    }
    {
        Segment s = base;
        s.header = encode_segment_header({0, 0, 1, 46});
        expect_refusal([&] { (void)decode_segment(s, table, r); }, RecordV3ErrorCode::EntryCountMismatch);
    }
    {
        std::string bad_e1 = bytes_of_hex("84 03 01 58 1f");
        bad_e1.append(id.substr(0, 31));
        bad_e1.append(bytes_of_hex("80"));
        Segment s;
        s.body = bad_e1 + e2_bytes;
        s.header = encode_segment_header({0, 0, 2, s.body.size()});
        expect_refusal([&] { (void)decode_segment(s, table, r); }, RecordV3ErrorCode::BadOwnId);
    }
    {
        std::string bad_e1 = bytes_of_hex("83 03 01 58 20");
        bad_e1.append(id);
        Segment s;
        s.body = bad_e1 + e2_bytes;
        s.header = encode_segment_header({0, 0, 2, s.body.size()});
        expect_refusal([&] { (void)decode_segment(s, table, r); }, RecordV3ErrorCode::BadEntry);
    }
    {
        std::string bad_e1 = bytes_of_hex("84 61 61 01 58 20");
        bad_e1.append(id);
        bad_e1.append(bytes_of_hex("80"));
        Segment s;
        s.body = bad_e1 + e2_bytes;
        s.header = encode_segment_header({0, 0, 2, s.body.size()});
        expect_refusal([&] { (void)decode_segment(s, table, r); }, RecordV3ErrorCode::BadEntry);
    }
    {
        std::string e1_bytes;
        append_segment_entry(e1_bytes, e1, r);
        const std::string deep_e2 = bytes_of_hex("84 0c 08 f6 81 81 81 80");
        Segment s;
        s.body = e1_bytes + deep_e2;
        s.header = encode_segment_header({0, 0, 2, s.body.size()});
        ContainerRules shallow_rules = r;
        shallow_rules.max_depth = 2;
        expect_refusal([&] { (void)decode_segment(s, table, shallow_rules); }, RecordV3ErrorCode::DepthExceeded);
    }
}

TEST(RecordV3Segment, AppendEntryRefusals) {
    const ContainerRules r = rules();
    const std::string id = sample_own_id();

    {
        std::string body;
        const SegmentEntry entry{1, 1, id.substr(0, 31), bytes_of_hex("80")};
        expect_refusal([&] { append_segment_entry(body, entry, r); }, RecordV3ErrorCode::BadOwnId);
    }
    {
        std::string body;
        const SegmentEntry entry{1, 1, id + std::string(1, '\x00'), bytes_of_hex("80")};
        expect_refusal([&] { append_segment_entry(body, entry, r); }, RecordV3ErrorCode::BadOwnId);
    }
    {
        std::string body;
        const SegmentEntry entry{1, 1, std::nullopt, ""};
        expect_refusal([&] { append_segment_entry(body, entry, r); }, RecordV3ErrorCode::BadEntry);
    }
    {
        std::string body;
        const SegmentEntry entry{1, 1, std::nullopt, bytes_of_hex("80 00")};
        expect_refusal([&] { append_segment_entry(body, entry, r); }, RecordV3ErrorCode::BadEntry);
    }
    {
        std::string body;
        const SegmentEntry entry{1, 1, std::nullopt, bytes_of_hex("82 01")};
        expect_refusal([&] { append_segment_entry(body, entry, r); }, RecordV3ErrorCode::Truncated);
    }
}

void append_random_item(std::string& out, std::mt19937_64& rng, std::size_t depth, std::size_t max_depth) {
    const int max_kind = (depth < max_depth) ? 8 : 6;
    std::uniform_int_distribution<int> kind_dist(0, max_kind);
    const int kind = kind_dist(rng);
    switch (kind) {
        case 0: {
            static constexpr std::uint64_t kValues[] = {
                0ULL, 23ULL, 24ULL, 255ULL, 256ULL, 65535ULL, 65536ULL, 4294967296ULL,
                std::numeric_limits<std::uint64_t>::max()};
            std::uniform_int_distribution<std::size_t> pick(0, std::size(kValues) - 1);
            cbor_append_uint(out, kValues[pick(rng)]);
            break;
        }
        case 1: {
            static constexpr std::int64_t kValues[] = {
                std::numeric_limits<std::int64_t>::min(), -70000LL, -256LL, -25LL, -24LL, -1LL, 0LL, 23LL, 24LL,
                std::numeric_limits<std::int64_t>::max()};
            std::uniform_int_distribution<std::size_t> pick(0, std::size(kValues) - 1);
            cbor_append_int(out, kValues[pick(rng)]);
            break;
        }
        case 2: {
            std::uniform_int_distribution<std::size_t> len_dist(0, 6);
            const std::size_t len = len_dist(rng);
            std::string bytes(len, '\0');
            for (std::size_t i = 0; i < len; ++i) {
                bytes[i] = static_cast<char>(rng() & 0xFFu);
            }
            cbor_append_bytes(out, bytes);
            break;
        }
        case 3: {
            std::uniform_int_distribution<std::size_t> len_dist(0, 6);
            const std::size_t len = len_dist(rng);
            std::string text(len, 'a');
            for (std::size_t i = 0; i < len; ++i) {
                text[i] = static_cast<char>('a' + (rng() % 26));
            }
            cbor_append_text(out, text);
            break;
        }
        case 4:
            cbor_append_bool(out, (rng() & 1u) != 0);
            break;
        case 5:
            cbor_append_null(out);
            break;
        case 6: {
            static constexpr double kFloats[] = {0.0, -0.0, 1.0, -1.5, 42.25, 100000.0, -1e12};
            std::uniform_int_distribution<std::size_t> pick(0, std::size(kFloats) - 1);
            cbor_append_float64(out, kFloats[pick(rng)]);
            break;
        }
        case 7: {
            std::uniform_int_distribution<std::uint64_t> count_dist(0, 3);
            const std::uint64_t count = count_dist(rng);
            cbor_append_array_head(out, count);
            for (std::uint64_t i = 0; i < count; ++i) {
                append_random_item(out, rng, depth + 1, max_depth);
            }
            break;
        }
        case 8: {
            std::uniform_int_distribution<std::uint64_t> count_dist(0, 2);
            const std::uint64_t count = count_dist(rng);
            cbor_append_map_head(out, count);
            for (std::uint64_t i = 0; i < count; ++i) {
                append_random_item(out, rng, depth + 1, max_depth);
                append_random_item(out, rng, depth + 1, max_depth);
            }
            break;
        }
    }
}

TEST(RecordV3Segment, RoundTripProperty) {
    ContainerRules r = rules();
    r.max_body_bytes = 65536;
    CodecProfileTable table;
    ASSERT_EQ(table.intern(profile0(), r), 0ULL);

    static constexpr std::uint64_t kBoundaryUints[] = {
        0ULL, 23ULL, 24ULL, 255ULL, 256ULL, 65535ULL, 65536ULL, 1ULL << 32u,
        std::numeric_limits<std::uint64_t>::max()};

    std::mt19937_64 rng(0x5265636f72645633ULL);
    std::uniform_int_distribution<std::size_t> entry_count_dist(0, 20);
    std::uniform_int_distribution<std::size_t> uint_pick(0, std::size(kBoundaryUints) - 1);

    for (int iter = 0; iter < 500; ++iter) {
        const std::size_t n = entry_count_dist(rng);
        std::vector<SegmentEntry> entries;
        entries.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            SegmentEntry entry;
            entry.format_code = kBoundaryUints[uint_pick(rng)];
            entry.storage_schema_version = kBoundaryUints[uint_pick(rng)];
            if ((rng() & 1u) != 0) {
                std::string id(kOwnIdBytes, '\0');
                for (std::size_t b = 0; b < kOwnIdBytes; ++b) {
                    id[b] = static_cast<char>(rng() & 0xFFu);
                }
                entry.own_id = std::move(id);
            }
            append_random_item(entry.tuple, rng, 0, r.max_depth);
            entries.push_back(std::move(entry));
        }

        const std::uint64_t index_in_frame = static_cast<std::uint64_t>(iter % 8);
        const Segment encoded = encode_segment(0, index_in_frame, entries, table, r);
        const DecodedSegment decoded = decode_segment(encoded, table, r);
        EXPECT_EQ(decoded.entries, entries);

        const Segment reencoded = encode_segment(0, index_in_frame, decoded.entries, table, r);
        EXPECT_EQ(reencoded, encoded);
    }
}

TEST(RecordV3Segment, FramePositions) {
    EXPECT_EQ(next_index_in_frame(std::nullopt, 8, false), 0ULL);
    EXPECT_EQ(next_index_in_frame(0ULL, 8, false), 1ULL);
    EXPECT_EQ(next_index_in_frame(6ULL, 8, false), 7ULL);
    EXPECT_EQ(next_index_in_frame(7ULL, 8, false), 0ULL);
    EXPECT_EQ(next_index_in_frame(3ULL, 8, true), 0ULL);
    EXPECT_EQ(next_index_in_frame(5ULL, 4, false), 0ULL);
    EXPECT_EQ(next_index_in_frame(7ULL, 16, false), 8ULL);
    EXPECT_EQ(next_index_in_frame(0ULL, 1, false), 0ULL);
    expect_refusal([] { (void)next_index_in_frame(2ULL, 0, false); }, RecordV3ErrorCode::BadFramePosition);

    EXPECT_EQ(frame_start_sequence(13, 4), 9ULL);
    EXPECT_EQ(frame_start_sequence(4, 4), 0ULL);
    expect_refusal([] { (void)frame_start_sequence(3, 4); }, RecordV3ErrorCode::BadFramePosition);

    {
        const SegmentHeader chain[] = {{0, 0, 1, 10}, {0, 1, 1, 10}, {0, 2, 1, 10}};
        EXPECT_NO_THROW(check_frame_chain(chain));
    }
    {
        const SegmentHeader chain[] = {{0, 1, 1, 10}, {0, 2, 1, 10}};
        expect_refusal([&] { check_frame_chain(chain); }, RecordV3ErrorCode::FrameBroken);
    }
    {
        const SegmentHeader chain[] = {{0, 0, 1, 10}, {0, 2, 1, 10}};
        expect_refusal([&] { check_frame_chain(chain); }, RecordV3ErrorCode::FrameBroken);
    }
    {
        const std::span<const SegmentHeader> empty_chain;
        expect_refusal([&] { check_frame_chain(empty_chain); }, RecordV3ErrorCode::FrameBroken);
    }
}

TEST(RecordV3Segment, FrameStartFoundFromHeadersAfterKChanged) {
    const ContainerRules r = rules();
    CodecProfileTable table;
    ASSERT_EQ(table.intern(profile0(), r), 0ULL);

    std::vector<std::uint64_t> indexes;
    std::vector<Segment> segments;
    std::optional<std::uint64_t> prev;
    for (std::uint64_t seq = 1; seq <= 13; ++seq) {
        const std::uint64_t k = (seq <= 6) ? 4ULL : 8ULL;
        const std::uint64_t idx = next_index_in_frame(prev, k, false);
        indexes.push_back(idx);
        segments.push_back(encode_segment(0, idx, {}, table, r));
        prev = idx;
    }

    const std::vector<std::uint64_t> expected_indexes = {0, 1, 2, 3, 0, 1, 2, 3, 4, 5, 6, 7, 0};
    ASSERT_EQ(indexes, expected_indexes);

    std::vector<SegmentHeader> headers;
    headers.reserve(segments.size());
    for (const Segment& seg : segments) {
        headers.push_back(decode_segment_header(seg.header));
    }

    const std::vector<std::uint64_t> expected_starts = {1, 1, 1, 1, 5, 5, 5, 5, 5, 5, 5, 5, 13};
    for (std::uint64_t seq = 1; seq <= 13; ++seq) {
        const std::uint64_t start = frame_start_sequence(seq, headers[seq - 1].index_in_frame);
        EXPECT_EQ(start, expected_starts[seq - 1]);
        const std::span<const SegmentHeader> slice(headers.data() + (start - 1), seq - start + 1);
        EXPECT_NO_THROW(check_frame_chain(slice));
    }

    const std::uint64_t lowered_k = 4ULL;
    EXPECT_EQ(next_index_in_frame(headers[11].index_in_frame, lowered_k, false), 0ULL);
    // Sequences 9-12 hold indexes 4-7, at or above the lowered K: with K = 4 the writer closes the open frame at the
    // next segment, where K = 8, the K those segments were written with, continued it.
    for (std::uint64_t seq = 9; seq <= 12; ++seq) {
        const std::uint64_t index = headers[seq - 1].index_in_frame;
        EXPECT_EQ(next_index_in_frame(index, 8ULL, false), headers[seq].index_in_frame) << "sequence " << seq;
        EXPECT_EQ(next_index_in_frame(index, lowered_k, false), 0ULL) << "sequence " << seq;
    }

    std::vector<SegmentHeader> decoded_headers;
    decoded_headers.reserve(segments.size());
    for (const Segment& seg : segments) {
        decoded_headers.push_back(decode_segment(seg, table, r).header);
    }
    for (std::uint64_t seq = 1; seq <= 13; ++seq) {
        const std::uint64_t start = frame_start_sequence(seq, decoded_headers[seq - 1].index_in_frame);
        EXPECT_EQ(start, expected_starts[seq - 1]);
        ASSERT_GE(start, 1u);
        ASSERT_LE(start, seq);
        const std::span<const SegmentHeader> slice(decoded_headers.data() + (start - 1), seq - start + 1);
        EXPECT_NO_THROW(check_frame_chain(slice));
    }

    // The stream continues under the lowered K from the index of its stored head (sequences 14-17). Every frame
    // start, of the segments written under K = 4, K = 8 and K = 4 again, comes from the decoded headers alone.
    std::optional<std::uint64_t> head_index = decoded_headers.back().index_in_frame;
    for (std::uint64_t seq = 14; seq <= 17; ++seq) {
        const std::uint64_t idx = next_index_in_frame(head_index, lowered_k, false);
        segments.push_back(encode_segment(0, idx, {}, table, r));
        decoded_headers.push_back(decode_segment(segments.back(), table, r).header);
        head_index = decoded_headers.back().index_in_frame;
    }
    const std::vector<std::uint64_t> continued_indexes = {0, 1, 2, 3, 0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 0};
    const std::vector<std::uint64_t> continued_starts = {1, 1, 1, 1, 5, 5, 5, 5, 5, 5, 5, 5, 13, 13, 13, 13, 17};
    ASSERT_EQ(decoded_headers.size(), continued_starts.size());
    for (std::uint64_t seq = 1; seq <= 17; ++seq) {
        EXPECT_EQ(decoded_headers[seq - 1].index_in_frame, continued_indexes[seq - 1]) << "sequence " << seq;
        const std::uint64_t start = frame_start_sequence(seq, decoded_headers[seq - 1].index_in_frame);
        EXPECT_EQ(start, continued_starts[seq - 1]) << "sequence " << seq;
        ASSERT_GE(start, 1u);
        ASSERT_LE(start, seq);
        const std::span<const SegmentHeader> slice(decoded_headers.data() + (start - 1), seq - start + 1);
        EXPECT_NO_THROW(check_frame_chain(slice)) << "sequence " << seq;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Hostile input and writer-reader agreement.

constexpr std::uint64_t kU64Max = std::numeric_limits<std::uint64_t>::max();
constexpr std::uint64_t kI64MaxArgument = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

template <typename Fn>
std::optional<RecordV3ErrorCode> outcome_of(Fn&& fn) {
    try {
        fn();
    } catch (const RecordV3Error& err) {
        return err.code();
    }
    return std::nullopt;
}

std::string describe(std::optional<RecordV3ErrorCode> code) {
    return code ? std::string(to_string(*code)) : std::string("accepted");
}

std::string zeros(std::size_t count) {
    return std::string(count, '\x00');
}

// A CBOR value of the subset the writer produces, decoded with the typed reads.
struct CborValue {
    enum class Kind : std::uint8_t { Unsigned, Negative, Bytes, Text, Array, Map, Bool, Null, Float64 };
    Kind kind = Kind::Null;
    std::uint64_t number = 0;          // Unsigned: the value; Negative: the argument; Bool: 0 or 1; Float64: the bits
    std::string bytes;                 // Bytes and Text
    std::vector<CborValue> children;   // Array: the elements; Map: key, value, key, value, ...
};

bool operator==(const CborValue& a, const CborValue& b) {
    return a.kind == b.kind && a.number == b.number && a.bytes == b.bytes && a.children == b.children;
}

void encode_value(std::string& out, const CborValue& value) {
    switch (value.kind) {
        case CborValue::Kind::Unsigned:
            cbor_append_uint(out, value.number);
            break;
        case CborValue::Kind::Negative:
            if (value.number <= kI64MaxArgument) {
                cbor_append_int(out, -1 - static_cast<std::int64_t>(value.number));
            } else {
                cbor_append_head(out, 1, value.number);
            }
            break;
        case CborValue::Kind::Bytes:
            cbor_append_bytes(out, value.bytes);
            break;
        case CborValue::Kind::Text:
            cbor_append_text(out, value.bytes);
            break;
        case CborValue::Kind::Array:
            cbor_append_array_head(out, value.children.size());
            for (const CborValue& child : value.children) {
                encode_value(out, child);
            }
            break;
        case CborValue::Kind::Map:
            cbor_append_map_head(out, value.children.size() / 2);
            for (const CborValue& child : value.children) {
                encode_value(out, child);
            }
            break;
        case CborValue::Kind::Bool:
            cbor_append_bool(out, value.number != 0);
            break;
        case CborValue::Kind::Null:
            cbor_append_null(out);
            break;
        case CborValue::Kind::Float64:
            cbor_append_float64(out, std::bit_cast<double>(value.number));
            break;
    }
}

// Decodes one value with the typed reads. The depth is checked before a container's count, as read_item does.
CborValue decode_value(CborReader& reader, std::size_t max_depth, std::size_t depth = 0) {
    const CborHead head = reader.peek_head();
    CborValue value;
    switch (head.major) {
        case 0:
            value.kind = CborValue::Kind::Unsigned;
            value.number = reader.read_uint();
            break;
        case 1: {
            value.kind = CborValue::Kind::Negative;
            if (head.argument <= kI64MaxArgument) {
                const std::int64_t number = reader.read_int();
                value.number = static_cast<std::uint64_t>(-(number + 1));
            } else {
                CborReader typed = reader;
                EXPECT_EQ(describe(outcome_of([&] { (void)typed.read_int(); })),
                          describe(RecordV3ErrorCode::IntegerOutOfRange));
                value.number = reader.read_head().argument;
            }
            break;
        }
        case 2:
            value.kind = CborValue::Kind::Bytes;
            value.bytes = std::string(reader.read_bytes());
            break;
        case 3:
            value.kind = CborValue::Kind::Text;
            value.bytes = std::string(reader.read_text());
            break;
        case 4:
        case 5: {
            if (depth + 1 > max_depth) {
                throw RecordV3Error(RecordV3ErrorCode::DepthExceeded, "test decoder: nesting above max_depth");
            }
            const bool is_map = head.major == 5;
            value.kind = is_map ? CborValue::Kind::Map : CborValue::Kind::Array;
            const std::uint64_t count = is_map ? reader.read_map() : reader.read_array();
            const std::uint64_t children = is_map ? count * 2 : count;
            for (std::uint64_t i = 0; i < children; ++i) {
                value.children.push_back(decode_value(reader, max_depth, depth + 1));
            }
            break;
        }
        case 7:
            if (head.info == 20 || head.info == 21) {
                value.kind = CborValue::Kind::Bool;
                value.number = reader.read_bool() ? 1 : 0;
            } else if (head.info == 22) {
                value.kind = CborValue::Kind::Null;
                reader.read_null();
            } else {
                value.kind = CborValue::Kind::Float64;
                value.number = std::bit_cast<std::uint64_t>(reader.read_float64());
            }
            break;
        default:
            ADD_FAILURE() << "peek_head returned major " << static_cast<int>(head.major);
            break;
    }
    return value;
}

// read_item and the typed decode must agree on the same bytes: the same refusal, or the same end. An accepted item
// re-encodes to exactly the bytes it was read from, so the reader accepts one encoding per value.
void check_item_agreement(std::string_view input, std::size_t max_depth) {
    std::size_t item_end = 0;
    const auto item_outcome = outcome_of([&] {
        CborReader reader(input);
        const std::string_view item = reader.read_item(max_depth);
        item_end = reader.offset();
        EXPECT_EQ(item, input.substr(0, item_end)) << hex_of(input);
    });
    std::size_t value_end = 0;
    CborValue value;
    const auto value_outcome = outcome_of([&] {
        CborReader reader(input);
        value = decode_value(reader, max_depth);
        value_end = reader.offset();
    });
    ASSERT_EQ(describe(item_outcome), describe(value_outcome)) << hex_of(input) << " at max_depth " << max_depth;
    if (!item_outcome) {
        ASSERT_EQ(item_end, value_end) << hex_of(input);
        ASSERT_LE(item_end, input.size());
        std::string again;
        encode_value(again, value);
        ASSERT_EQ(hex_of(again), hex_of(input.substr(0, value_end)));
    }
}

std::uint64_t random_argument(std::mt19937_64& rng) {
    // One of the five head widths, then a value inside it.
    static constexpr std::uint64_t kLow[] = {0, 24, 0x100, 0x10000, 0x100000000ULL};
    static constexpr std::uint64_t kHigh[] = {23, 0xff, 0xffff, 0xffffffffULL, kU64Max};
    const auto width = std::uniform_int_distribution<std::size_t>(0, std::size(kLow) - 1)(rng);
    return std::uniform_int_distribution<std::uint64_t>(kLow[width], kHigh[width])(rng);
}

std::size_t random_length(std::mt19937_64& rng) {
    // Lengths on both sides of the one-, two- and three-byte heads.
    const auto pick = std::uniform_int_distribution<int>(0, 99)(rng);
    if (pick < 60) {
        return std::uniform_int_distribution<std::size_t>(0, 23)(rng);
    }
    if (pick < 90) {
        return std::uniform_int_distribution<std::size_t>(24, 255)(rng);
    }
    if (pick < 99) {
        return std::uniform_int_distribution<std::size_t>(256, 400)(rng);
    }
    return std::uniform_int_distribution<std::size_t>(65536, 65540)(rng);
}

std::string random_bytes(std::mt19937_64& rng, std::size_t length) {
    std::string out(length, '\x00');
    for (char& c : out) {
        c = static_cast<char>(rng() & 0xFFu);
    }
    return out;
}

CborValue random_value(std::mt19937_64& rng, std::size_t depth, std::size_t max_depth, std::size_t& budget) {
    CborValue value;
    const bool may_nest = depth < max_depth && budget > 0;
    const int kinds = may_nest ? 9 : 7;
    if (budget > 0) {
        --budget;
    }
    const int kind = std::uniform_int_distribution<int>(0, kinds - 1)(rng);
    switch (kind) {
        case 0:
            value.kind = CborValue::Kind::Unsigned;
            value.number = random_argument(rng);
            break;
        case 1:
            value.kind = CborValue::Kind::Negative;
            value.number = random_argument(rng);
            break;
        case 2:
            value.kind = CborValue::Kind::Bytes;
            value.bytes = random_bytes(rng, random_length(rng));
            break;
        case 3: {
            value.kind = CborValue::Kind::Text;
            static constexpr std::string_view kPieces[] = {"a", "Z", "0", " ", "\xc3\xbc", "\xe2\x82\xac",
                                                           "\xf0\x9f\x98\x80"};
            const std::size_t length = random_length(rng);
            while (value.bytes.size() < length) {
                value.bytes.append(kPieces[rng() % std::size(kPieces)]);
            }
            break;
        }
        case 4:
            value.kind = CborValue::Kind::Bool;
            value.number = rng() & 1u;
            break;
        case 5:
            value.kind = CborValue::Kind::Null;
            break;
        case 6: {
            value.kind = CborValue::Kind::Float64;
            static constexpr std::uint64_t kSpecial[] = {
                0x0000000000000000ULL, 0x8000000000000000ULL, 0x7ff0000000000000ULL, 0xfff0000000000000ULL,
                0x7ff8000000000000ULL, 0x7ff0000000000001ULL, 0xfff8000000000001ULL, 0x000fffffffffffffULL,
                0x0000000000000001ULL, 0x3ff0000000000000ULL};
            value.number = (rng() & 1u) != 0 ? rng() : kSpecial[rng() % std::size(kSpecial)];
            break;
        }
        case 7:
        case 8: {
            const bool is_map = kind == 8;
            value.kind = is_map ? CborValue::Kind::Map : CborValue::Kind::Array;
            const auto pick = std::uniform_int_distribution<int>(0, 99)(rng);
            std::uint64_t count = std::uniform_int_distribution<std::uint64_t>(0, 4)(rng);
            if (pick >= 90) {
                count = std::uniform_int_distribution<std::uint64_t>(24, 30)(rng);
            } else if (pick >= 88) {
                count = std::uniform_int_distribution<std::uint64_t>(256, 260)(rng);
            }
            const std::uint64_t children = is_map ? count * 2 : count;
            for (std::uint64_t i = 0; i < children; ++i) {
                value.children.push_back(random_value(rng, depth + 1, max_depth, budget));
            }
            break;
        }
    }
    return value;
}

std::string encoded(const CborValue& value) {
    std::string out;
    encode_value(out, value);
    return out;
}

TEST(RecordV3Hostile, CraftedCborInputs) {
    enum class Call { Head, Uint, Int, Bytes, Text, Array, Map, Bool, Null, Float64, Item };
    struct Case {
        std::string_view hex;
        std::size_t pad;  // zero bytes appended to the hex
        Call call;
        std::size_t max_depth;
        std::optional<RecordV3ErrorCode> code;  // none: accepted
    };
    using C = RecordV3ErrorCode;
    const Case cases[] = {
        // Refusal order of read_head: a tag before indefinite length and reserved values, every info 31 is
        // indefinite (major 7 too), and a simple value is refused before its argument is read.
        {"ff", 0, Call::Item, 4, C::IndefiniteLength},
        {"1f", 0, Call::Item, 4, C::IndefiniteLength},
        {"3f", 0, Call::Item, 4, C::IndefiniteLength},
        {"5f", 0, Call::Item, 4, C::IndefiniteLength},
        {"7f", 0, Call::Item, 4, C::IndefiniteLength},
        {"9f", 0, Call::Item, 4, C::IndefiniteLength},
        {"bf", 0, Call::Item, 4, C::IndefiniteLength},
        {"fc", 0, Call::Item, 4, C::ReservedAdditionalInfo},
        {"fd", 0, Call::Item, 4, C::ReservedAdditionalInfo},
        {"fe", 0, Call::Item, 4, C::ReservedAdditionalInfo},
        {"1d", 0, Call::Item, 4, C::ReservedAdditionalInfo},
        {"3c", 0, Call::Item, 4, C::ReservedAdditionalInfo},
        {"5d", 0, Call::Item, 4, C::ReservedAdditionalInfo},
        {"7e", 0, Call::Item, 4, C::ReservedAdditionalInfo},
        {"9c", 0, Call::Item, 4, C::ReservedAdditionalInfo},
        {"bd", 0, Call::Item, 4, C::ReservedAdditionalInfo},
        {"df", 0, Call::Item, 4, C::UnsupportedTag},
        {"dc", 0, Call::Item, 4, C::UnsupportedTag},
        {"d8", 0, Call::Item, 4, C::UnsupportedTag},
        {"d9 01", 0, Call::Item, 4, C::UnsupportedTag},
        {"c0 00", 0, Call::Uint, 4, C::UnsupportedTag},
        {"c0 00", 0, Call::Head, 4, C::UnsupportedTag},
        {"f8", 0, Call::Item, 4, C::UnsupportedSimpleValue},
        {"f9", 0, Call::Item, 4, C::UnsupportedSimpleValue},
        {"fa", 0, Call::Item, 4, C::UnsupportedSimpleValue},
        {"e0", 0, Call::Item, 4, C::UnsupportedSimpleValue},
        {"f3", 0, Call::Item, 4, C::UnsupportedSimpleValue},
        {"fb", 0, Call::Item, 4, C::Truncated},
        {"fb 00 00 00 00 00 00 00", 0, Call::Float64, 4, C::Truncated},
        {"fb 7f f8 00 00 00 00 00 01", 0, Call::Float64, 4, std::nullopt},
        // Non-minimal heads in majors 0-5, and the smallest minimal one of each width.
        {"38 17", 0, Call::Int, 4, C::NonMinimalHead},
        {"39 00 ff", 0, Call::Int, 4, C::NonMinimalHead},
        {"3a 00 00 ff ff", 0, Call::Int, 4, C::NonMinimalHead},
        {"3b 00 00 00 00 ff ff ff ff", 0, Call::Int, 4, C::NonMinimalHead},
        {"58 01 00", 0, Call::Bytes, 4, C::NonMinimalHead},
        {"78 00", 0, Call::Text, 4, C::NonMinimalHead},
        {"98 00", 0, Call::Array, 4, C::NonMinimalHead},
        {"b8 00", 0, Call::Map, 4, C::NonMinimalHead},
        {"99 00 17", 0, Call::Item, 4, C::NonMinimalHead},
        {"b9 00 01 00 00", 0, Call::Item, 4, C::NonMinimalHead},
        {"18 18", 0, Call::Uint, 4, std::nullopt},
        {"38 18", 0, Call::Int, 4, std::nullopt},
        {"58 18", 24, Call::Bytes, 4, std::nullopt},
        {"79 01 00", 256, Call::Text, 4, std::nullopt},
        {"98 18", 24, Call::Item, 4, std::nullopt},
        {"b8 18", 48, Call::Item, 4, std::nullopt},
        // Lengths and counts near the maximum of the type, against the bytes present.
        {"5b ff ff ff ff ff ff ff ff", 0, Call::Bytes, 4, C::Truncated},
        {"5b ff ff ff ff ff ff ff ff", 0, Call::Item, 4, C::Truncated},
        {"7b ff ff ff ff ff ff ff ff", 0, Call::Text, 4, C::Truncated},
        {"7b ff ff ff ff ff ff ff ff", 0, Call::Item, 4, C::Truncated},
        {"5a ff ff ff ff", 4, Call::Bytes, 4, C::Truncated},
        {"9b ff ff ff ff ff ff ff ff", 0, Call::Array, 4, C::Truncated},
        {"9b ff ff ff ff ff ff ff ff", 0, Call::Item, 4, C::Truncated},
        {"9b ff ff ff ff ff ff ff ff", 0, Call::Item, 0, C::DepthExceeded},
        {"bb ff ff ff ff ff ff ff ff", 0, Call::Map, 4, C::Truncated},
        {"bb ff ff ff ff ff ff ff ff", 0, Call::Item, 4, C::Truncated},
        {"bb 80 00 00 00 00 00 00 00", 2, Call::Map, 4, C::Truncated},
        {"bb 80 00 00 00 00 00 00 00", 2, Call::Item, 4, C::Truncated},
        {"bb 7f ff ff ff ff ff ff ff", 2, Call::Item, 4, C::Truncated},
        {"1b ff ff ff ff ff ff ff ff", 0, Call::Int, 4, C::IntegerOutOfRange},
        {"3b ff ff ff ff ff ff ff ff", 0, Call::Int, 4, C::IntegerOutOfRange},
        {"3b ff ff ff ff ff ff ff ff", 0, Call::Item, 4, std::nullopt},
        // A map of n pairs needs at least 2n bytes, an array of n elements at least n.
        {"a1 00", 0, Call::Map, 4, C::Truncated},
        {"a1 00", 0, Call::Item, 4, C::Truncated},
        {"a2 00 00 00", 0, Call::Map, 4, C::Truncated},
        {"a2 00 00 00", 0, Call::Item, 4, C::Truncated},
        {"a1 00 00", 0, Call::Map, 4, std::nullopt},
        {"82 00", 0, Call::Array, 4, C::Truncated},
        {"81 00", 0, Call::Array, 4, std::nullopt},
        {"41", 0, Call::Bytes, 4, C::Truncated},
        {"41", 0, Call::Item, 4, C::Truncated},
        {"41 00", 0, Call::Bytes, 4, std::nullopt},
        {"40", 0, Call::Item, 4, std::nullopt},
        {"60", 0, Call::Text, 4, std::nullopt},
        // The wrong major for the typed read.
        {"20", 0, Call::Uint, 4, C::WrongMajorType},
        {"f6", 0, Call::Uint, 4, C::WrongMajorType},
        {"40", 0, Call::Int, 4, C::WrongMajorType},
        {"40", 0, Call::Text, 4, C::WrongMajorType},
        {"60", 0, Call::Bytes, 4, C::WrongMajorType},
        {"a0", 0, Call::Array, 4, C::WrongMajorType},
        {"80", 0, Call::Map, 4, C::WrongMajorType},
        {"f4", 0, Call::Null, 4, C::WrongMajorType},
        {"f5", 0, Call::Null, 4, C::WrongMajorType},
        {"00", 0, Call::Bool, 4, C::WrongMajorType},
        {"fb 3f f0 00 00 00 00 00 00", 0, Call::Bool, 4, C::WrongMajorType},
        {"f6", 0, Call::Float64, 4, C::WrongMajorType},
        {"00", 0, Call::Float64, 4, C::WrongMajorType},
        // No byte at all.
        {"", 0, Call::Head, 4, C::Truncated},
        {"", 0, Call::Uint, 4, C::Truncated},
        {"", 0, Call::Int, 4, C::Truncated},
        {"", 0, Call::Bytes, 4, C::Truncated},
        {"", 0, Call::Text, 4, C::Truncated},
        {"", 0, Call::Array, 4, C::Truncated},
        {"", 0, Call::Map, 4, C::Truncated},
        {"", 0, Call::Bool, 4, C::Truncated},
        {"", 0, Call::Null, 4, C::Truncated},
        {"", 0, Call::Float64, 4, C::Truncated},
        {"", 0, Call::Item, 4, C::Truncated},
        // Nesting levels: a top-level container is level 1, a map's values count like array elements.
        {"a0", 0, Call::Item, 0, C::DepthExceeded},
        {"81 a0", 0, Call::Item, 1, C::DepthExceeded},
        {"81 a0", 0, Call::Item, 2, std::nullopt},
        {"a1 00 81 80", 0, Call::Item, 2, C::DepthExceeded},
        {"a1 00 81 80", 0, Call::Item, 3, std::nullopt},
        {"a1 81 80 00", 0, Call::Item, 2, C::DepthExceeded},
        {"82 80 81 80", 0, Call::Item, 2, C::DepthExceeded},
        {"82 80 81 80", 0, Call::Item, 3, std::nullopt},
    };
    for (const Case& tc : cases) {
        std::string input = bytes_of_hex(tc.hex);
        input.append(zeros(tc.pad));
        const auto got = outcome_of([&] {
            CborReader reader(input);
            switch (tc.call) {
                case Call::Head:
                    (void)reader.read_head();
                    break;
                case Call::Uint:
                    (void)reader.read_uint();
                    break;
                case Call::Int:
                    (void)reader.read_int();
                    break;
                case Call::Bytes:
                    (void)reader.read_bytes();
                    break;
                case Call::Text:
                    (void)reader.read_text();
                    break;
                case Call::Array:
                    (void)reader.read_array();
                    break;
                case Call::Map:
                    (void)reader.read_map();
                    break;
                case Call::Bool:
                    (void)reader.read_bool();
                    break;
                case Call::Null:
                    reader.read_null();
                    break;
                case Call::Float64:
                    (void)reader.read_float64();
                    break;
                case Call::Item:
                    (void)reader.read_item(tc.max_depth);
                    break;
            }
            EXPECT_LE(reader.offset(), input.size());
        });
        EXPECT_EQ(describe(got), describe(tc.code))
            << "input " << tc.hex << " + " << tc.pad << " zero bytes, call " << static_cast<int>(tc.call);
    }
}

TEST(RecordV3Hostile, CraftedHeaderAndEntryInputs) {
    using C = RecordV3ErrorCode;
    const std::string ff8 = " ff ff ff ff ff ff ff ff";
    struct HeaderCase {
        std::string hex;
        std::optional<RecordV3ErrorCode> code;
    };
    const HeaderCase header_cases[] = {
        {"", C::Truncated},
        {"85 00 00", C::Truncated},
        {"84 00 00 01 18", C::Truncated},
        {"84 20 00 01 00", C::BadHeader},
        {"84 f6 00 01 00", C::BadHeader},
        {"84 40 00 01 00", C::BadHeader},
        {"84 00 00 01 3b 7f ff ff ff ff ff ff ff", C::BadHeader},
        {"84 00 00 01 ff", C::IndefiniteLength},
        {"84 00 00 01 c0", C::UnsupportedTag},
        {"84 00 00 01 1c", C::ReservedAdditionalInfo},
        {"84 00 00 01 f8", C::UnsupportedSimpleValue},
        {"9f 00 00 01 00 ff", C::IndefiniteLength},
        {"c4 84 00 00 01 00", C::UnsupportedTag},
        {"44 00 00 01 00", C::BadHeader},
        {"f6", C::BadHeader},
        {"80", C::BadHeader},
        {"98 04 00 00 01 00", C::NonMinimalHead},
        {"84 00 00 01 00 84", C::TrailingBytes},
        {"84 1b" + ff8 + " 1b" + ff8 + " 1b" + ff8 + " 1b" + ff8, std::nullopt},
    };
    for (const HeaderCase& tc : header_cases) {
        const std::string input = bytes_of_hex(tc.hex);
        EXPECT_EQ(describe(outcome_of([&] { (void)decode_segment_header(input); })), describe(tc.code))
            << "header " << tc.hex;
    }
    {
        const std::string input = bytes_of_hex("84 1b" + ff8 + " 1b" + ff8 + " 1b" + ff8 + " 1b" + ff8);
        EXPECT_EQ(decode_segment_header(input), (SegmentHeader{kU64Max, kU64Max, kU64Max, kU64Max}));
        EXPECT_EQ(encode_segment_header({kU64Max, kU64Max, kU64Max, kU64Max}), input);
    }

    struct EntryCase {
        std::string hex;
        std::size_t pad;  // zero bytes appended to the hex
        std::string tail_hex;
        std::uint64_t count;
        std::size_t max_depth;
        std::optional<RecordV3ErrorCode> code;
    };
    const EntryCase entry_cases[] = {
        {"", 0, "", 0, 4, std::nullopt},
        {"", 0, "", 1, 4, C::EntryCountMismatch},
        {"", 0, "", kU64Max, 4, C::EntryCountMismatch},
        {"00", 0, "", 0, 4, C::EntryCountMismatch},
        {"00", 0, "", 1, 4, C::BadEntry},
        {"84 00 00 f6 00", 0, "", 1, 4, std::nullopt},
        {"84 00 00 f6 00", 0, "", kU64Max, 4, C::EntryCountMismatch},
        {"84 00 00 f6 00 00", 0, "", 1, 4, C::EntryCountMismatch},
        {"84 00 00 f6 00 84 00 00 f6", 0, "", 2, 4, C::Truncated},
        {"85 00 00 f6 00 00", 0, "", 1, 4, C::BadEntry},
        {"83 00 00 f6", 0, "", 1, 4, C::BadEntry},
        {"84 00 00 f6", 0, "", 1, 4, C::Truncated},
        {"9f 00 00 f6 00 ff", 0, "", 1, 4, C::IndefiniteLength},
        {"c0 84 00 00 f6 00", 0, "", 1, 4, C::UnsupportedTag},
        {"a4 00 00 f6 00 00 00 00 00", 0, "", 1, 4, C::BadEntry},
        {"84 20 00 f6 00", 0, "", 1, 4, C::BadEntry},
        {"84 00 40 f6 00", 0, "", 1, 4, C::BadEntry},
        {"84 18 00 00 f6 00", 0, "", 1, 4, C::NonMinimalHead},
        {"84 00 00 f5 00", 0, "", 1, 4, C::BadEntry},
        {"84 00 00 f7 00", 0, "", 1, 4, C::UnsupportedSimpleValue},
        {"84 00 00 40 00", 0, "", 1, 4, C::BadOwnId},
        {"84 00 00 5f 00", 0, "", 1, 4, C::IndefiniteLength},
        {"84 00 00 c0 00", 0, "", 1, 4, C::UnsupportedTag},
        {"84 00 00 58 21", 33, "00", 1, 4, C::BadOwnId},
        {"84 00 00 58 1f", 31, "00", 1, 4, C::BadOwnId},
        {"84 00 00 58 20", 31, "", 1, 4, C::Truncated},
        {"84 00 00 58 20", 32, "00", 1, 4, std::nullopt},
        {"84 00 00 f6 c0 00", 0, "", 1, 4, C::UnsupportedTag},
        {"84 00 00 f6 ff", 0, "", 1, 4, C::IndefiniteLength},
        {"84 00 00 f6 82 01", 0, "", 1, 4, C::Truncated},
        {"84 00 00 f6 81 81 81 80", 0, "", 1, 4, std::nullopt},
        {"84 00 00 f6 81 81 81 80", 0, "", 1, 3, C::DepthExceeded},
        {"84 00 00 f6 3b 80 00 00 00 00 00 00 00", 0, "", 1, 4, std::nullopt},
        {"84 1b" + ff8 + " 1b" + ff8 + " f6 00", 0, "", 1, 4, std::nullopt},
    };
    for (const EntryCase& tc : entry_cases) {
        std::string body = bytes_of_hex(tc.hex);
        body.append(zeros(tc.pad));
        body.append(bytes_of_hex(tc.tail_hex));
        ContainerRules r = rules();
        r.max_depth = tc.max_depth;
        std::vector<SegmentEntry> decoded;
        const auto got = outcome_of([&] { decoded = decode_segment_entries(body, tc.count, r); });
        EXPECT_EQ(describe(got), describe(tc.code)) << "body " << tc.hex << " + " << tc.pad << " zero bytes + "
                                                    << tc.tail_hex << ", count " << tc.count;
        if (!got) {
            std::string again;
            for (const SegmentEntry& entry : decoded) {
                append_segment_entry(again, entry, r);
            }
            EXPECT_EQ(hex_of(again), hex_of(body));
        }
    }
}

TEST(RecordV3Hostile, CraftedSegmentInputsKeepTheRefusalOrder) {
    using C = RecordV3ErrorCode;
    const ContainerRules r = rules();
    CodecProfileTable table;
    ASSERT_EQ(table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL}, r), 0ULL);
    ASSERT_EQ(table.intern(CodecProfile{1, 2, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL}, rules_writing(2)), 1ULL);
    ASSERT_EQ(table.intern(CodecProfile{1, 1, 1, 7ULL, 19ULL, 3, 4ULL}, r), 2ULL);
    const std::string id = sample_own_id();
    const SegmentEntry e1{3, 1, id, bytes_of_hex("80")};
    const SegmentEntry e2{12, 8, std::nullopt, bytes_of_hex("82 01 61 61")};
    const Segment base = encode_segment(0, 0, {e1, e2}, table, r);
    ASSERT_EQ(base.body.size(), 46u);

    ContainerRules dropped_version = r;
    dropped_version.container_versions = {2};
    ContainerRules no_codec_zero = r;
    no_codec_zero.codecs = {{1, CodecConstruction::StreamedZstd}};
    ContainerRules nothing_fits = r;
    nothing_fits.max_body_bytes = 0;
    // Profile 0 under these rules fails every profile check at once: version, codec and body bound.
    ContainerRules dropped_everything = dropped_version;
    dropped_everything.codecs = no_codec_zero.codecs;
    dropped_everything.max_body_bytes = 0;

    struct Case {
        std::string header;
        std::string body;
        const ContainerRules* with_rules;
        std::optional<RecordV3ErrorCode> code;
    };
    const Case cases[] = {
        {bytes_of_hex("a4 00 00 02 18 2e"), base.body, &r, C::BadHeader},
        {encode_segment_header({5, 0, 2, kU64Max}), base.body, &r, C::UnknownProfile},
        {encode_segment_header({kU64Max, 0, 2, 46}), base.body, &r, C::UnknownProfile},
        {encode_segment_header({2, 0, 2, kU64Max}), base.body, &r, C::CodecUnavailable},
        {encode_segment_header({2, 0, 2, 46}), base.body, &dropped_version, C::UnknownContainerVersion},
        {encode_segment_header({0, 0, 2, 46}), base.body, &dropped_everything, C::UnknownContainerVersion},
        {encode_segment_header({0, 0, 2, 46}), base.body, &no_codec_zero, C::UnknownCodec},
        {encode_segment_header({0, 0, 2, 5000}), base.body, &r, C::BodyTooLarge},
        {encode_segment_header({0, 0, 2, kU64Max}), base.body, &r, C::BodyTooLarge},
        {encode_segment_header({0, 0, 2, 46}), base.body, &nothing_fits, C::BodyTooLarge},
        {encode_segment_header({0, 0, 2, 45}), base.body, &r, C::BodyLengthMismatch},
        {encode_segment_header({0, 0, kU64Max, 46}), base.body, &r, C::EntryCountMismatch},
        {encode_segment_header({0, 0, 0, 0}), "", &nothing_fits, std::nullopt},
        {encode_segment_header({0, 7, 2, 46}), base.body, &r, std::nullopt},
        // The position in the frame is checked after the profile and before the body: K is 8.
        {encode_segment_header({0, 8, 2, 46}), base.body, &r, C::BadFramePosition},
        {encode_segment_header({0, kU64Max, 2, 46}), base.body, &r, C::BadFramePosition},
        {encode_segment_header({0, 8, 2, kU64Max}), base.body, &r, C::BadFramePosition},
        {encode_segment_header({0, 8, 2, 46}), base.body, &nothing_fits, C::BadFramePosition},
        {encode_segment_header({1, 0, 2, 46}), base.body, &r, std::nullopt},
    };
    for (const Case& tc : cases) {
        const Segment s{tc.header, tc.body};
        EXPECT_EQ(describe(outcome_of([&] { (void)decode_segment(s, table, *tc.with_rules); })), describe(tc.code))
            << "header " << hex_of(tc.header);
    }

    // encode_segment: the profile, then its container version, then the codec, then the entries, then the body bound.
    const SegmentEntry bad_tuple{1, 1, std::nullopt, bytes_of_hex("ff")};
    EXPECT_EQ(describe(outcome_of([&] { (void)encode_segment(kU64Max, 0, {e1}, table, r); })),
              describe(C::UnknownProfile));
    EXPECT_EQ(describe(outcome_of([&] { (void)encode_segment(5, 0, {bad_tuple}, table, r); })),
              describe(C::UnknownProfile));
    EXPECT_EQ(describe(outcome_of([&] { (void)encode_segment(5, 0, {e1}, table, dropped_everything); })),
              describe(C::UnknownProfile));
    EXPECT_EQ(describe(outcome_of([&] { (void)encode_segment(0, 0, {}, table, dropped_version); })),
              describe(C::UnknownContainerVersion));
    EXPECT_EQ(describe(outcome_of([&] { (void)encode_segment(0, 0, {e1}, table, dropped_everything); })),
              describe(C::UnknownContainerVersion));
    EXPECT_EQ(describe(outcome_of([&] { (void)encode_segment(0, 0, {bad_tuple}, table, dropped_everything); })),
              describe(C::UnknownContainerVersion));
    EXPECT_EQ(describe(outcome_of([&] { (void)encode_segment(2, 0, {bad_tuple}, table, dropped_version); })),
              describe(C::UnknownContainerVersion));
    {
        // The version refusal comes before the codec refusal: the same rules with the version declared again
        // refuse the codec.
        ContainerRules codec_only = dropped_everything;
        codec_only.container_versions = r.container_versions;
        EXPECT_EQ(describe(outcome_of([&] { (void)encode_segment(0, 0, {e1}, table, codec_only); })),
                  describe(C::UnknownCodec));
    }
    EXPECT_EQ(describe(outcome_of([&] { (void)encode_segment(2, 0, {bad_tuple}, table, r); })),
              describe(C::CodecUnavailable));
    EXPECT_EQ(describe(outcome_of([&] { (void)encode_segment(0, 0, {e1}, table, no_codec_zero); })),
              describe(C::UnknownCodec));
    EXPECT_EQ(describe(outcome_of([&] { (void)encode_segment(0, 0, {bad_tuple}, table, nothing_fits); })),
              describe(C::IndefiniteLength));
    EXPECT_EQ(describe(outcome_of([&] { (void)encode_segment(0, 0, {e1}, table, nothing_fits); })),
              describe(C::BodyTooLarge));
    EXPECT_EQ(encode_segment(0, 0, {}, table, nothing_fits),
              (Segment{bytes_of_hex("84 00 00 00 00"), ""}));
    const struct {
        SegmentEntry entry;
        RecordV3ErrorCode code;
    } entry_cases[] = {
        {{1, 1, std::nullopt, bytes_of_hex("18 05")}, C::NonMinimalHead},
        {{1, 1, std::nullopt, bytes_of_hex("ff")}, C::IndefiniteLength},
        {{1, 1, std::nullopt, bytes_of_hex("c0 00")}, C::UnsupportedTag},
        {{1, 1, std::nullopt, bytes_of_hex("81 81 81 81 80")}, C::DepthExceeded},
        {{1, 1, id.substr(0, 31), ""}, C::BadOwnId},
        {{1, 1, id.substr(0, 31), bytes_of_hex("ff")}, C::BadOwnId},
        {{1, 1, std::string(), bytes_of_hex("80")}, C::BadOwnId},
        {{1, 1, std::nullopt, bytes_of_hex("00 00")}, C::BadEntry},
    };
    for (const auto& tc : entry_cases) {
        EXPECT_EQ(describe(outcome_of([&] { (void)encode_segment(0, 0, {e1, tc.entry}, table, r); })),
                  describe(tc.code))
            << "tuple " << hex_of(tc.entry.tuple);
    }
    // A negative integer below int64 is a well-formed opaque tuple item, and it round-trips.
    const SegmentEntry wide_negative{1, 1, std::nullopt, bytes_of_hex("3b ff ff ff ff ff ff ff ff")};
    const Segment wide = encode_segment(0, 0, {wide_negative}, table, r);
    EXPECT_EQ(decode_segment(wide, table, r).entries, std::vector<SegmentEntry>{wide_negative});
}

TEST(RecordV3Hostile, FrameArithmeticAtTheEdgesOfTheType) {
    using C = RecordV3ErrorCode;
    EXPECT_EQ(next_index_in_frame(kU64Max, kU64Max, false), 0ULL);
    EXPECT_EQ(next_index_in_frame(kU64Max - 1, kU64Max, false), 0ULL);
    EXPECT_EQ(next_index_in_frame(kU64Max - 2, kU64Max, false), kU64Max - 1);
    EXPECT_EQ(next_index_in_frame(kU64Max, 1, false), 0ULL);
    EXPECT_EQ(next_index_in_frame(kU64Max, 8, false), 0ULL);
    EXPECT_EQ(next_index_in_frame(0ULL, kU64Max, false), 1ULL);
    // K is checked before every other rule.
    EXPECT_EQ(describe(outcome_of([] { (void)next_index_in_frame(std::nullopt, 0, false); })),
              describe(C::BadFramePosition));
    EXPECT_EQ(describe(outcome_of([] { (void)next_index_in_frame(std::nullopt, 0, true); })),
              describe(C::BadFramePosition));
    EXPECT_EQ(describe(outcome_of([] { (void)next_index_in_frame(5ULL, 0, true); })), describe(C::BadFramePosition));

    EXPECT_EQ(frame_start_sequence(kU64Max, kU64Max), 0ULL);
    EXPECT_EQ(frame_start_sequence(kU64Max, 0), kU64Max);
    EXPECT_EQ(frame_start_sequence(kU64Max, 1), kU64Max - 1);
    EXPECT_EQ(frame_start_sequence(0, 0), 0ULL);
    EXPECT_EQ(describe(outcome_of([] { (void)frame_start_sequence(0, 1); })), describe(C::BadFramePosition));
    EXPECT_EQ(describe(outcome_of([] { (void)frame_start_sequence(kU64Max - 1, kU64Max); })),
              describe(C::BadFramePosition));
    EXPECT_EQ(describe(outcome_of([] { (void)frame_start_sequence(0, kU64Max); })), describe(C::BadFramePosition));

    const auto chain_of = [](std::initializer_list<std::uint64_t> indexes) {
        std::vector<SegmentHeader> headers;
        for (const std::uint64_t index : indexes) {
            headers.push_back({0, index, 0, 0});
        }
        return headers;
    };
    EXPECT_NO_THROW(check_frame_chain(chain_of({0})));
    for (const auto& broken : {chain_of({1}), chain_of({0, 1, 1}), chain_of({0, 1, 0}), chain_of({0, 1, 3}),
                               chain_of({kU64Max}), chain_of({0, kU64Max})}) {
        EXPECT_EQ(describe(outcome_of([&] { check_frame_chain(broken); })), describe(C::FrameBroken));
    }
    std::vector<SegmentHeader> long_chain;
    for (std::uint64_t i = 0; i < 1000; ++i) {
        long_chain.push_back({0, i, 0, 0});
    }
    EXPECT_NO_THROW(check_frame_chain(long_chain));
}

TEST(RecordV3Hostile, NestingAtTheDeclaredBoundDoesNotOverflowTheStack) {
    // A million levels: a reader whose stack frames grow with the nesting would overflow the call stack well before
    // the declared bound. The reader keeps its open containers in memory proportional to the bytes it read.
    constexpr std::size_t kDepth = std::size_t{1} << 20u;
    std::string arrays(kDepth, static_cast<char>(0x81u));
    arrays.push_back('\x00');
    {
        CborReader reader(arrays);
        EXPECT_EQ(reader.read_item(kDepth).size(), arrays.size());
        EXPECT_TRUE(reader.at_end());
    }
    EXPECT_EQ(describe(outcome_of([&] { (void)CborReader(arrays).read_item(kDepth - 1); })),
              describe(RecordV3ErrorCode::DepthExceeded));
    constexpr std::size_t kUnbounded = std::numeric_limits<std::size_t>::max();
    EXPECT_EQ(describe(outcome_of([&] { (void)CborReader(arrays).read_item(kUnbounded); })), describe(std::nullopt));
    // The same depth through map values, and an unbounded declared depth on truncated input.
    std::string maps;
    for (std::size_t i = 0; i < kDepth; ++i) {
        maps.append(bytes_of_hex("a1 00"));
    }
    maps.push_back('\x00');
    {
        CborReader reader(maps);
        EXPECT_EQ(reader.read_item(kDepth).size(), maps.size());
        EXPECT_TRUE(reader.at_end());
    }
    const std::string truncated = arrays.substr(0, kDepth);
    EXPECT_EQ(describe(outcome_of([&] { (void)CborReader(truncated).read_item(kUnbounded); })),
              describe(RecordV3ErrorCode::Truncated));
    // Through the entry framing: the tuple is nested to the declared bound.
    ContainerRules r = rules();
    r.max_depth = kDepth;
    r.max_body_bytes = kU64Max;
    std::string body = bytes_of_hex("84 00 00 f6");
    body.append(arrays);
    const auto entries = decode_segment_entries(body, 1, r);
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].tuple, arrays);
}

TEST(RecordV3Hostile, EntryAllocationDoesNotDependOnTheDeclaredCount) {
    const ContainerRules r = rules();
    std::string smallest;
    append_segment_entry(smallest, SegmentEntry{0, 0, std::nullopt, bytes_of_hex("00")}, r);
    ASSERT_EQ(smallest, bytes_of_hex("84 00 00 f6 00"));

    // Positive control: the result of a valid decode is allocated inside the program library. If this binary's
    // counter does not see that allocation, the library allocates through another operator new, and the bound
    // below would observe nothing.
    constexpr std::size_t kValidEntries = 64;
    std::string valid;
    for (std::size_t i = 0; i < kValidEntries; ++i) {
        valid.append(smallest);
    }
    std::size_t control = 0;
    {
        LargestAllocation largest;
        const auto decoded = decode_segment_entries(valid, kValidEntries, r);
        control = largest.bytes();
        ASSERT_EQ(decoded.size(), kValidEntries);
    }
    if (control < kValidEntries * sizeof(SegmentEntry)) {
        GTEST_SKIP() << "allocations inside the program library are not visible to this test binary";
    }

    // A body of n bytes holds at most n / 5 entries, whatever count the header declares.
    constexpr std::size_t kBodyBytes = 4096;
    const std::string garbage = zeros(kBodyBytes);
    const std::size_t bound = (kBodyBytes / smallest.size()) * sizeof(SegmentEntry);
    const std::uint64_t declared_counts[] = {std::uint64_t{kBodyBytes}, std::uint64_t{kBodyBytes} * 1000, kU64Max};
    // The largest allocation of one decode that is refused with BadEntry.
    const auto largest_of_refused = [](auto&& decode) {
        std::size_t observed = 0;
        std::optional<RecordV3ErrorCode> got;
        {
            LargestAllocation largest;
            got = outcome_of(decode);
            observed = largest.bytes();
        }
        EXPECT_EQ(describe(got), describe(RecordV3ErrorCode::BadEntry));
        return observed;
    };

    // After k parsed entries (k = 0: before the first one), a refused decode allocates what the declared count k + 1
    // allocates: a larger declared count adds nothing.
    for (const std::size_t parsed : {std::size_t{0}, std::size_t{1}, std::size_t{7}, kValidEntries}) {
        std::string body;
        for (std::size_t i = 0; i < parsed; ++i) {
            body.append(smallest);
        }
        body.append(zeros(kBodyBytes - body.size()));
        ASSERT_EQ(body.size(), kBodyBytes);
        const std::uint64_t smallest_count = std::uint64_t{parsed} + 1;
        const std::size_t baseline =
            largest_of_refused([&] { (void)decode_segment_entries(body, smallest_count, r); });
        for (const std::uint64_t declared : declared_counts) {
            const std::size_t observed =
                largest_of_refused([&] { (void)decode_segment_entries(body, declared, r); });
            EXPECT_LE(observed, bound) << "declared " << declared << " entries in " << kBodyBytes << " bytes";
            EXPECT_EQ(observed, baseline) << "declared " << declared << " entries after " << parsed
                                          << " parsed entries";
        }
    }
    {
        ContainerRules wide = r;
        wide.max_body_bytes = kBodyBytes;
        CodecProfileTable table;
        ASSERT_EQ(table.intern(profile0(), wide), 0ULL);
        const auto segment_declaring = [&](std::uint64_t declared) {
            return Segment{encode_segment_header({0, 0, declared, kBodyBytes}), garbage};
        };
        const Segment one = segment_declaring(1);
        const std::size_t baseline = largest_of_refused([&] { (void)decode_segment(one, table, wide); });
        for (const std::uint64_t declared : declared_counts) {
            const Segment s = segment_declaring(declared);
            const std::size_t observed = largest_of_refused([&] { (void)decode_segment(s, table, wide); });
            EXPECT_LE(observed, bound);
            EXPECT_EQ(observed, baseline) << "declared " << declared << " entries";
        }
    }
}

// The golden encodings of WriterGolden, ReadItemReturnsOneWholeItem and the entry tuples, each one complete item.
std::vector<std::string> golden_items() {
    std::vector<std::string> items;
    for (const std::string_view hex :
         {"00", "17", "18 18", "18 ff", "19 01 00", "19 ff ff", "1a 00 01 00 00", "1a ff ff ff ff",
          "1b 00 00 00 01 00 00 00 00", "1b ff ff ff ff ff ff ff ff", "20", "37", "38 18",
          "3b 7f ff ff ff ff ff ff ff", "1b 7f ff ff ff ff ff ff ff", "40", "43 01 02 03", "60", "61 61",
          "64 49 45 54 46", "62 c3 bc", "80", "f4", "f5", "f6", "fb 3f f0 00 00 00 00 00 00",
          "fb 3f f8 00 00 00 00 00 00", "fb 80 00 00 00 00 00 00 00", "fb 40 f8 6a 00 00 00 00 00",
          "83 01 61 61 f6", "a1 61 61 80", "81 81 80", "82 01 61 61"}) {
        items.push_back(bytes_of_hex(hex));
    }
    return items;
}

std::vector<std::string> golden_headers() {
    return {bytes_of_hex("84 00 00 01 18 26"), bytes_of_hex("84 03 07 19 01 2c 1a 00 01 11 70"),
            bytes_of_hex("84 00 00 02 18 2e")};
}

// The golden entry bytes of E1, E2 and E3 (EntryAndSegmentGolden).
std::vector<std::string> golden_entries() {
    const std::string id = sample_own_id();
    std::string e1 = bytes_of_hex("84 03 01 58 20") + id + bytes_of_hex("80");
    std::string e2 = bytes_of_hex("84 0c 08 f6 82 01 61 61");
    std::string e3 = bytes_of_hex("84 19 01 2c 1a 00 01 11 70 58 20") + id + bytes_of_hex("82 01 61 61");
    return {e1, e2, e3};
}

TEST(RecordV3Hostile, EveryPrefixOfEveryGoldenIsRefused) {
    using C = RecordV3ErrorCode;
    // Items: a cut inside an item is Truncated, through read_item and through the typed read of a scalar.
    for (const std::string& item : golden_items()) {
        const auto major = static_cast<std::uint8_t>(static_cast<std::uint8_t>(item[0]) >> 5u);
        for (std::size_t cut = 0; cut < item.size(); ++cut) {
            const std::string prefix = item.substr(0, cut);
            EXPECT_EQ(describe(outcome_of([&] { (void)CborReader(prefix).read_item(4); })), describe(C::Truncated))
                << hex_of(prefix);
            const auto typed = outcome_of([&] {
                CborReader reader(prefix);
                switch (major) {
                    case 0:
                        (void)reader.read_uint();
                        break;
                    case 1:
                        (void)reader.read_int();
                        break;
                    case 2:
                        (void)reader.read_bytes();
                        break;
                    case 3:
                        (void)reader.read_text();
                        break;
                    case 4:
                    case 5:
                        (void)reader.read_head();
                        break;
                    default:
                        if (item.size() == 1) {
                            (void)reader.read_head();
                        } else {
                            (void)reader.read_float64();
                        }
                        break;
                }
            });
            // A container's typed read covers its head only; past the head the cut is inside a child.
            const bool inside_head = major < 4 || major > 5 || cut == 0;
            if (inside_head) {
                EXPECT_EQ(describe(typed), describe(C::Truncated)) << hex_of(prefix);
            }
        }
    }
    // The two golden heads that are not complete items: every cut of the head is Truncated.
    for (const std::string_view hex : {"98 19", "a1"}) {
        const std::string head = bytes_of_hex(hex);
        for (std::size_t cut = 0; cut < head.size(); ++cut) {
            const std::string prefix = head.substr(0, cut);
            EXPECT_EQ(describe(outcome_of([&] { (void)CborReader(prefix).read_head(); })), describe(C::Truncated));
        }
        EXPECT_EQ(describe(outcome_of([&] { (void)CborReader(head).read_item(4); })), describe(C::Truncated));
    }
    // Headers: every cut is Truncated.
    for (const std::string& header : golden_headers()) {
        for (std::size_t cut = 0; cut < header.size(); ++cut) {
            const std::string prefix = header.substr(0, cut);
            EXPECT_EQ(describe(outcome_of([&] { (void)decode_segment_header(prefix); })), describe(C::Truncated))
                << hex_of(prefix);
        }
    }
    // Bodies: a cut on an entry boundary leaves the reader at its end before the declared count
    // (EntryCountMismatch); a cut inside an entry is Truncated.
    const ContainerRules r = rules();
    const auto entries = golden_entries();
    const auto check_body = [&](const std::string& body, std::uint64_t count, const std::vector<std::size_t>& bounds) {
        for (std::size_t cut = 0; cut < body.size(); ++cut) {
            const std::string prefix = body.substr(0, cut);
            const bool on_boundary = std::find(bounds.begin(), bounds.end(), cut) != bounds.end();
            EXPECT_EQ(describe(outcome_of([&] { (void)decode_segment_entries(prefix, count, r); })),
                      describe(on_boundary ? C::EntryCountMismatch : C::Truncated))
                << "cut " << cut << " of " << hex_of(body);
        }
        EXPECT_EQ(describe(outcome_of([&] { (void)decode_segment_entries(body, count, r); })), describe(std::nullopt));
    };
    for (const std::string& entry : entries) {
        check_body(entry, 1, {0});
    }
    const std::string body = entries[0] + entries[1];
    check_body(body, 2, {0, entries[0].size()});

    // Segments: a cut body under the golden header is a length mismatch; under a header that states the cut length
    // it is refused as the body cut alone; a cut header is Truncated.
    CodecProfileTable table;
    ASSERT_EQ(table.intern(profile0(), r), 0ULL);
    const std::string header = bytes_of_hex("84 00 00 02 18 2e");
    for (std::size_t cut = 0; cut < body.size(); ++cut) {
        const std::string prefix = body.substr(0, cut);
        EXPECT_EQ(describe(outcome_of([&] { (void)decode_segment({header, prefix}, table, r); })),
                  describe(C::BodyLengthMismatch));
        const bool on_boundary = cut == 0 || cut == entries[0].size();
        EXPECT_EQ(describe(outcome_of([&] {
                      (void)decode_segment({encode_segment_header({0, 0, 2, cut}), prefix}, table, r);
                  })),
                  describe(on_boundary ? C::EntryCountMismatch : C::Truncated))
            << "cut " << cut;
    }
    for (std::size_t cut = 0; cut < header.size(); ++cut) {
        EXPECT_EQ(describe(outcome_of([&] { (void)decode_segment({header.substr(0, cut), body}, table, r); })),
                  describe(C::Truncated));
    }
}

TEST(RecordV3Hostile, EverySingleByteChangeOfEveryGoldenIsCanonicalOrRefused) {
    const ContainerRules r = rules();
    CodecProfileTable table;
    ASSERT_EQ(table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL}, r), 0ULL);
    ASSERT_EQ(table.intern(CodecProfile{1, 2, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL}, rules_writing(2)), 1ULL);
    ASSERT_EQ(table.intern(CodecProfile{1, 1, 1, 7ULL, 19ULL, 3, 4ULL}, r), 2ULL);

    const auto each_change = [](const std::string& golden, const auto& check) {
        for (std::size_t pos = 0; pos < golden.size(); ++pos) {
            for (int byte = 0; byte < 256; ++byte) {
                if (static_cast<std::uint8_t>(golden[pos]) == byte) {
                    continue;
                }
                std::string changed = golden;
                changed[pos] = static_cast<char>(byte);
                check(changed);
                if (::testing::Test::HasFatalFailure()) {
                    return;
                }
            }
        }
    };
    std::size_t accepted = 0;
    for (const std::string& item : golden_items()) {
        each_change(item, [&](const std::string& changed) {
            check_item_agreement(changed, 4);
            if (outcome_of([&] {
                    CborReader reader(changed);
                    (void)reader.read_item(4);
                    if (!reader.at_end()) {
                        throw RecordV3Error(RecordV3ErrorCode::TrailingBytes, "test: not one whole item");
                    }
                }) == std::nullopt) {
                ++accepted;
            }
        });
    }
    for (const std::string& header : golden_headers()) {
        each_change(header, [&](const std::string& changed) {
            SegmentHeader decoded;
            if (outcome_of([&] { decoded = decode_segment_header(changed); }) == std::nullopt) {
                ++accepted;
                ASSERT_EQ(hex_of(encode_segment_header(decoded)), hex_of(changed));
            }
        });
    }
    for (const std::string& entry : golden_entries()) {
        each_change(entry, [&](const std::string& changed) {
            std::vector<SegmentEntry> decoded;
            if (outcome_of([&] { decoded = decode_segment_entries(changed, 1, r); }) == std::nullopt) {
                ++accepted;
                ASSERT_EQ(decoded.size(), 1u);
                std::string again;
                append_segment_entry(again, decoded[0], r);
                ASSERT_EQ(hex_of(again), hex_of(changed));
            }
        });
    }
    const auto entries = golden_entries();
    const Segment base{bytes_of_hex("84 00 00 02 18 2e"), entries[0] + entries[1]};
    const auto check_segment = [&](const Segment& changed) {
        DecodedSegment decoded;
        if (outcome_of([&] { decoded = decode_segment(changed, table, r); }) == std::nullopt) {
            ++accepted;
            const Segment again = encode_segment(decoded.header.profile_id, decoded.header.index_in_frame,
                                                 decoded.entries, table,
                                                 rules_writing_profile(table, decoded.header.profile_id, r));
            ASSERT_EQ(hex_of(again.header), hex_of(changed.header));
            ASSERT_EQ(hex_of(again.body), hex_of(changed.body));
            ASSERT_EQ(decoded.profile, table.at(decoded.header.profile_id));
        }
    };
    each_change(base.body, [&](const std::string& changed) { check_segment({base.header, changed}); });
    each_change(base.header, [&](const std::string& changed) { check_segment({changed, base.body}); });
    // Some changes give another canonical value (a different integer, string byte or own-id byte); the sweep checks
    // those as well as the refusals.
    EXPECT_GT(accepted, 0u);
}

// Exercises every reader entry point on one input: each either refuses with a RecordV3Error or accepts a canonical
// encoding. Any other exception fails the test; a crash or a sanitizer report fails the binary.
void exercise_all_readers(const std::string& input, const CodecProfileTable& table, const ContainerRules& r,
                          std::mt19937_64& rng) {
    for (const std::size_t depth : {std::size_t{0}, std::size_t{1}, std::size_t{4}, std::size_t{64}}) {
        check_item_agreement(input, depth);
    }
    (void)outcome_of([&] { (void)CborReader(input).peek_head(); });
    (void)outcome_of([&] { (void)CborReader(input).read_head(); });
    (void)outcome_of([&] { (void)CborReader(input).read_uint(); });
    (void)outcome_of([&] { (void)CborReader(input).read_int(); });
    (void)outcome_of([&] { (void)CborReader(input).read_array(); });
    (void)outcome_of([&] { (void)CborReader(input).read_map(); });
    (void)outcome_of([&] { (void)CborReader(input).read_bool(); });
    (void)outcome_of([&] { CborReader(input).read_null(); });
    (void)outcome_of([&] { (void)CborReader(input).read_float64(); });
    (void)CborReader(input).next_is_null();
    for (const bool text : {false, true}) {
        (void)outcome_of([&] {
            CborReader reader(input);
            const std::string_view view = text ? reader.read_text() : reader.read_bytes();
            EXPECT_GE(view.data(), input.data());
            EXPECT_LE(view.data() + view.size(), input.data() + input.size());
            EXPECT_EQ(reader.offset(), static_cast<std::size_t>(view.data() + view.size() - input.data()));
        });
    }
    {
        SegmentHeader header;
        if (outcome_of([&] { header = decode_segment_header(input); }) == std::nullopt) {
            EXPECT_EQ(hex_of(encode_segment_header(header)), hex_of(input));
        }
    }
    for (const std::uint64_t count : {std::uint64_t{0}, std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{3},
                                      std::uint64_t{input.size()}, kU64Max}) {
        std::vector<SegmentEntry> entries;
        if (outcome_of([&] { entries = decode_segment_entries(input, count, r); }) == std::nullopt) {
            EXPECT_EQ(entries.size(), count);
            std::string again;
            for (const SegmentEntry& entry : entries) {
                append_segment_entry(again, entry, r);
            }
            EXPECT_EQ(hex_of(again), hex_of(input));
        }
    }
    {
        const SegmentHeader header{rng() % 4, rng() % 10, rng() % 4, input.size()};
        const Segment s{encode_segment_header(header), input};
        DecodedSegment decoded;
        if (outcome_of([&] { decoded = decode_segment(s, table, r); }) == std::nullopt) {
            EXPECT_EQ(decoded.header, header);
            const Segment again = encode_segment(header.profile_id, header.index_in_frame, decoded.entries, table,
                                                 rules_writing_profile(table, header.profile_id, r));
            EXPECT_EQ(again, s);
        }
        (void)outcome_of([&] { (void)decode_segment({input, input}, table, r); });
    }
}

TEST(RecordV3Hostile, SeededRandomInputsAreRefusedOrCanonical) {
    const ContainerRules r = rules();
    CodecProfileTable table;
    ASSERT_EQ(table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL}, r), 0ULL);
    ASSERT_EQ(table.intern(CodecProfile{1, 2, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL}, rules_writing(2)), 1ULL);
    ASSERT_EQ(table.intern(CodecProfile{1, 1, 1, 7ULL, 19ULL, 3, 4ULL}, r), 2ULL);
    std::mt19937_64 rng(0x486f7374696c6533ULL);

    // Uniform bytes of several lengths.
    for (const std::size_t length : {0, 1, 2, 3, 4, 5, 8, 9, 13, 21, 34, 55, 89, 144, 233, 610, 4096}) {
        for (int round = 0; round < 300; ++round) {
            exercise_all_readers(random_bytes(rng, length), table, r, rng);
            if (::testing::Test::HasFailure()) {
                return;
            }
        }
    }
    // Valid encodings with one to three changes: a byte replaced, removed or inserted, or the input cut.
    const auto damage = [&](std::string bytes) {
        const int changes = std::uniform_int_distribution<int>(1, 3)(rng);
        for (int i = 0; i < changes && !bytes.empty(); ++i) {
            const std::size_t pos = rng() % bytes.size();
            switch (rng() % 4) {
                case 0:
                    bytes[pos] = static_cast<char>(rng() & 0xFFu);
                    break;
                case 1:
                    bytes.erase(pos, 1);
                    break;
                case 2:
                    bytes.insert(pos, 1, static_cast<char>(rng() & 0xFFu));
                    break;
                default:
                    bytes.resize(pos);
                    break;
            }
        }
        return bytes;
    };
    for (int round = 0; round < 1500; ++round) {
        std::size_t budget = 40;
        const std::string item = encoded(random_value(rng, 0, 6, budget));
        if (item.size() > r.max_body_bytes) {
            continue;
        }
        exercise_all_readers(damage(item), table, r, rng);
        std::vector<SegmentEntry> entries;
        const auto count = std::uniform_int_distribution<int>(0, 4)(rng);
        for (int i = 0; i < count; ++i) {
            std::size_t entry_budget = 10;
            SegmentEntry entry{random_argument(rng), random_argument(rng), std::nullopt,
                               encoded(random_value(rng, 0, r.max_depth, entry_budget))};
            if ((rng() & 1u) != 0) {
                entry.own_id = random_bytes(rng, kOwnIdBytes);
            }
            entries.push_back(std::move(entry));
        }
        std::optional<Segment> segment;
        const std::uint64_t written_profile = rng() % 2;
        // Positions of the profile's frame (K = 8) and four above it, which the encoder refuses.
        const std::uint64_t written_index = rng() % 12;
        (void)outcome_of([&] {
            segment = encode_segment(written_profile, written_index, entries, table,
                                     rules_writing_profile(table, written_profile, r));
        });
        if (segment) {
            exercise_all_readers(damage(segment->body), table, r, rng);
            exercise_all_readers(damage(segment->header), table, r, rng);
            const Segment damaged{damage(segment->header), damage(segment->body)};
            DecodedSegment decoded;
            if (outcome_of([&] { decoded = decode_segment(damaged, table, r); }) == std::nullopt) {
                EXPECT_EQ(encode_segment(decoded.header.profile_id, decoded.header.index_in_frame, decoded.entries,
                                         table, rules_writing_profile(table, decoded.header.profile_id, r)),
                          damaged);
            }
        }
        if (::testing::Test::HasFailure()) {
            return;
        }
    }
}

TEST(RecordV3Property, HeadsOfEveryWidthRoundTrip) {
    std::mt19937_64 rng(0x4865616473563333ULL);
    // The head of each argument: its size in bytes and its additional information.
    struct Width {
        std::size_t size;
        std::uint64_t info;
    };
    const auto width_of = [](std::uint64_t argument) -> Width {
        if (argument < 24) {
            return {1, argument};
        }
        if (argument <= 0xFFu) {
            return {2, 24};
        }
        if (argument <= 0xFFFFu) {
            return {3, 25};
        }
        if (argument <= 0xFFFFFFFFull) {
            return {5, 26};
        }
        return {9, 27};
    };
    std::vector<std::uint64_t> arguments = {0,       23,          24,          255,         256,
                                            65535,   65536,       0xFFFFFFFFULL, 0x100000000ULL, kU64Max - 1,
                                            kU64Max, kI64MaxArgument, kI64MaxArgument + 1};
    for (int i = 0; i < 2000; ++i) {
        arguments.push_back(random_argument(rng));
    }
    for (std::uint8_t major = 0; major <= 5; ++major) {
        for (const std::uint64_t argument : arguments) {
            std::string out;
            cbor_append_head(out, major, argument);
            const Width width = width_of(argument);
            ASSERT_EQ(out.size(), width.size) << "major " << int{major} << " argument " << argument;
            CborReader reader(out);
            const CborHead head = reader.read_head();
            EXPECT_EQ(int{head.major}, int{major});
            EXPECT_EQ(std::uint64_t{head.info}, width.info);
            EXPECT_EQ(head.argument, argument);
            EXPECT_TRUE(reader.at_end());
            std::string again;
            cbor_append_head(again, major, argument);
            EXPECT_EQ(again, out);
        }
        if (::testing::Test::HasFailure()) {
            return;
        }
    }
    for (const std::uint64_t argument : arguments) {
        std::string as_uint;
        cbor_append_uint(as_uint, argument);
        EXPECT_EQ(CborReader(as_uint).read_uint(), argument);
        if (argument <= kI64MaxArgument) {
            const auto value = static_cast<std::int64_t>(argument);
            for (const std::int64_t signed_value : {value, -1 - value}) {
                std::string as_int;
                cbor_append_int(as_int, signed_value);
                CborReader reader(as_int);
                EXPECT_EQ(reader.read_int(), signed_value);
                EXPECT_TRUE(reader.at_end());
            }
        }
    }
}

TEST(RecordV3Property, GeneratedValuesRoundTripAndEncodeDeterministically) {
    std::mt19937_64 rng(0x56616c7565735633ULL);
    constexpr std::size_t kMaxDepth = 6;
    std::size_t total_bytes = 0;
    for (int round = 0; round < 3000; ++round) {
        std::size_t budget = 60;
        const CborValue value = random_value(rng, 0, kMaxDepth, budget);
        const std::string first = encoded(value);
        const CborValue copy = value;
        ASSERT_EQ(encoded(copy), first);
        ASSERT_EQ(encoded(value), first);
        total_bytes += first.size();
        {
            CborReader reader(first);
            ASSERT_EQ(reader.read_item(kMaxDepth), first);
            ASSERT_TRUE(reader.at_end());
        }
        {
            CborReader reader(first);
            ASSERT_EQ(decode_value(reader, kMaxDepth), value) << hex_of(first.substr(0, 64));
            ASSERT_TRUE(reader.at_end());
        }
        check_item_agreement(first, kMaxDepth);
        if (::testing::Test::HasFatalFailure()) {
            return;
        }
    }
    EXPECT_GT(total_bytes, 0u);
}

TEST(RecordV3Property, GeneratedSegmentsRoundTripAndEncodeDeterministically) {
    ContainerRules r = rules();
    r.max_body_bytes = std::uint64_t{1} << 24u;
    CodecProfileTable table;
    ASSERT_EQ(table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL}, r), 0ULL);
    ASSERT_EQ(table.intern(CodecProfile{1, 2, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL}, rules_writing(2)), 1ULL);
    std::mt19937_64 rng(0x5365676d656e7433ULL);
    for (int round = 0; round < 400; ++round) {
        std::vector<SegmentEntry> entries;
        const auto count = std::uniform_int_distribution<int>(0, 30)(rng);
        for (int i = 0; i < count; ++i) {
            std::size_t budget = 30;
            SegmentEntry entry{random_argument(rng), random_argument(rng), std::nullopt,
                               encoded(random_value(rng, 0, r.max_depth, budget))};
            if ((rng() & 1u) != 0) {
                entry.own_id = random_bytes(rng, kOwnIdBytes);
            }
            entries.push_back(std::move(entry));
        }
        const std::uint64_t profile_id = rng() % 2;
        const std::uint64_t index_in_frame = rng() % 8;  // a position of the frame both profiles declare (K = 8)
        const ContainerRules writer = rules_writing_profile(table, profile_id, r);
        const Segment first = encode_segment(profile_id, index_in_frame, entries, table, writer);
        ASSERT_EQ(encode_segment(profile_id, index_in_frame, entries, table, writer), first);
        const DecodedSegment decoded = decode_segment(first, table, r);
        ASSERT_EQ(decoded.header,
                  (SegmentHeader{profile_id, index_in_frame, entries.size(), first.body.size()}));
        ASSERT_EQ(decoded.profile, table.at(profile_id));
        ASSERT_EQ(decoded.entries, entries);
        ASSERT_EQ(encode_segment(decoded.header.profile_id, decoded.header.index_in_frame, decoded.entries, table,
                                 writer),
                  first);
    }
}

TEST(RecordV3Property, EverySegmentEncodedUnderSomeRulesDecodesUnderTheSameRules) {
    // The table is restored under rules that declare every version and codec the cases draw from. Each case then
    // encodes, and decodes what was encoded, under one drawn rules value.
    constexpr std::size_t kGeneratedDepth = 5;
    ContainerRules wide = rules();
    wide.container_versions = {1, 2};
    wide.codecs = {{0, CodecConstruction::None, true, true},
                   {1, CodecConstruction::StreamedZstd, true, true},
                   {2, CodecConstruction::None, true, true}};
    wide.max_body_bytes = kU64Max;
    wide.max_depth = kGeneratedDepth;
    const CodecProfileTable table = CodecProfileTable::restore(
        {CodecProfile{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL}, CodecProfile{2, 1, 0, std::nullopt, std::nullopt, std::nullopt, 8ULL},
         CodecProfile{2, 2, 2, std::nullopt, std::nullopt, std::nullopt, 8ULL}, CodecProfile{1, 1, 1, 7ULL, 19ULL, 3, 4ULL}},
        wide);
    const std::vector<std::vector<std::uint64_t>> version_sets = {{}, {1}, {2}, {1, 2}, {3}};
    const std::vector<std::vector<CodecDeclaration>> codec_sets = {
        wide.codecs,
        {{0, CodecConstruction::None, true, true}},
        {{2, CodecConstruction::None, true, true}, {1, CodecConstruction::StreamedZstd, true, true}},
        {{0, CodecConstruction::StreamedZstd, true, true}, {2, CodecConstruction::None, true, true}},
        {},
    };
    std::mt19937_64 rng(0x53616d6552756c65ULL);
    std::size_t accepted = 0;
    std::size_t accepted_under_a_narrower_version_set = 0;
    std::size_t refused_for_version = 0;
    for (int round = 0; round < 2000; ++round) {
        std::vector<SegmentEntry> entries;
        const auto count = std::uniform_int_distribution<int>(0, 12)(rng);
        for (int i = 0; i < count; ++i) {
            std::size_t budget = 12;
            SegmentEntry entry{random_argument(rng), random_argument(rng), std::nullopt,
                               encoded(random_value(rng, 0, kGeneratedDepth, budget))};
            if ((rng() & 1u) != 0) {
                entry.own_id = random_bytes(rng, kOwnIdBytes);
            }
            entries.push_back(std::move(entry));
        }
        std::string body;
        for (const SegmentEntry& entry : entries) {
            append_segment_entry(body, entry, wide);
        }

        ContainerRules drawn;
        drawn.container_versions = version_sets[rng() % version_sets.size()];
        drawn.codecs = codec_sets[rng() % codec_sets.size()];
        const std::uint64_t body_size = body.size();
        const std::uint64_t body_bounds[] = {0, body_size == 0 ? 0 : body_size - 1, body_size, body_size + 1, kU64Max};
        drawn.max_body_bytes = body_bounds[rng() % std::size(body_bounds)];
        drawn.max_depth = std::uniform_int_distribution<std::size_t>(0, kGeneratedDepth)(rng);
        const std::uint64_t profile_id = rng() % (table.profiles().size() + 1);
        const std::uint64_t index_in_frame = rng() % 8;  // a position of the frame the uncompressed profiles declare
        // The drawn rules write the field table version of the drawn profile, so no case is refused for that.
        drawn.field_table_versions = wide.field_table_versions;
        if (profile_id < table.profiles().size()) {
            drawn.write_field_table_version = table.at(profile_id).field_table_version;
        }

        Segment segment;
        const auto encode_outcome =
            outcome_of([&] { segment = encode_segment(profile_id, index_in_frame, entries, table, drawn); });
        if (encode_outcome) {
            if (*encode_outcome == RecordV3ErrorCode::UnknownContainerVersion) {
                ++refused_for_version;
            }
            continue;
        }
        ++accepted;
        if (drawn.container_versions.size() < wide.container_versions.size()) {
            ++accepted_under_a_narrower_version_set;
        }
        DecodedSegment decoded;
        const auto decode_outcome = outcome_of([&] { decoded = decode_segment(segment, table, drawn); });
        ASSERT_EQ(describe(decode_outcome), describe(std::nullopt))
            << "round " << round << ", profile " << profile_id << ", " << drawn.container_versions.size()
            << " declared versions, " << drawn.codecs.size() << " declared codecs, body bound "
            << drawn.max_body_bytes << ", depth bound " << drawn.max_depth;
        ASSERT_EQ(decoded.header, (SegmentHeader{profile_id, index_in_frame, entries.size(), body.size()}));
        ASSERT_EQ(decoded.profile, table.at(profile_id));
        ASSERT_EQ(decoded.entries, entries);
        ASSERT_EQ(segment.body, body);
    }
    // Both sides of the property are reached, including encodes under rules that leave versions out.
    EXPECT_GT(accepted, 0u);
    EXPECT_GT(accepted_under_a_narrower_version_set, 0u);
    EXPECT_GT(refused_for_version, 0u);
}

// ---- Every profile declares its restart frame size ----------------------------------------------------------------

TEST(RecordV3Segment, EveryProfileDeclaresItsRestartFrameSize) {
    const ContainerRules r = rules();  // readers accept a restart frame size up to 64
    const CodecProfile   none_without_k{1, 1, 0, std::nullopt, std::nullopt};
    const CodecProfile   none_zero_k{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 0ULL};
    const CodecProfile   none_largest{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 64ULL};
    const CodecProfile   none_above{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 65ULL};
    const CodecProfile   streamed_largest{1, 1, 1, 7ULL, 19ULL, 3, 64ULL};
    const CodecProfile   streamed_above{1, 1, 1, 7ULL, 19ULL, 3, 65ULL};

    // The uncompressed construction requires the size, and it is not 0.
    {
        CodecProfileTable table;
        expect_refusal([&] { (void)table.intern(none_without_k, r); }, RecordV3ErrorCode::BadProfile);
        expect_refusal([&] { (void)table.intern(none_zero_k, r); }, RecordV3ErrorCode::BadProfile);
        EXPECT_TRUE(table.profiles().empty());
        EXPECT_EQ(table.intern(profile0(), r), 0ULL);
        EXPECT_EQ(table.at(0).restart_frame_k, std::optional<std::uint64_t>{8});
    }
    expect_refusal([&] { (void)CodecProfileTable::restore({none_without_k}, r); }, RecordV3ErrorCode::BadProfile);

    // The streamed construction keeps its requirement; the level, window and dictionary stay streamed-only.
    {
        CodecProfileTable table;
        expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 1, 7ULL, 19ULL, 3, 0ULL}, r); },
                       RecordV3ErrorCode::BadProfile);
        expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 0, 7ULL, std::nullopt, std::nullopt, 8ULL}, r); },
                       RecordV3ErrorCode::BadProfile);
        expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 0, std::nullopt, 19ULL, std::nullopt, 8ULL}, r); },
                       RecordV3ErrorCode::BadProfile);
        expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt, 3, 8ULL}, r); },
                       RecordV3ErrorCode::BadProfile);
    }

    // The reader's bound: a size above it is refused at intern and at restore, for both constructions; the bound
    // itself is accepted.
    {
        CodecProfileTable table;
        EXPECT_EQ(table.intern(none_largest, r), 0ULL);
        EXPECT_EQ(table.intern(streamed_largest, r), 1ULL);
        expect_refusal([&] { (void)table.intern(none_above, r); }, RecordV3ErrorCode::BadProfile);
        expect_refusal([&] { (void)table.intern(streamed_above, r); }, RecordV3ErrorCode::BadProfile);
        EXPECT_EQ(table.profiles().size(), 2u);
    }
    EXPECT_EQ(CodecProfileTable::restore({none_largest, streamed_largest}, r).profiles().size(), 2u);
    expect_refusal([&] { (void)CodecProfileTable::restore({none_above}, r); }, RecordV3ErrorCode::BadProfile);
    expect_refusal([&] { (void)CodecProfileTable::restore({streamed_above}, r); }, RecordV3ErrorCode::BadProfile);
    ContainerRules lowered = r;
    lowered.max_restart_frame_k = 7;
    CodecProfileTable table;
    expect_refusal([&] { (void)table.intern(profile0(), lowered); }, RecordV3ErrorCode::BadProfile);
    expect_refusal([&] { (void)CodecProfileTable::restore({profile0()}, lowered); }, RecordV3ErrorCode::BadProfile);
    // Rules that declare no bound accept no size at all.
    ContainerRules none_declared = r;
    none_declared.max_restart_frame_k = 0;
    expect_refusal([&] { (void)table.intern(profile0(), none_declared); }, RecordV3ErrorCode::BadProfile);
}

TEST(RecordV3Segment, AnUncompressedSegmentIsAtAPositionOfItsProfilesFrame) {
    const ContainerRules r = rules();
    CodecProfileTable    table;
    ASSERT_EQ(table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 2ULL}, r), 0ULL);
    ASSERT_EQ(table.intern(profile0(), r), 1ULL);  // K = 8
    const SegmentEntry e{3, 1, std::nullopt, std::string("\x80", 1)};

    // The encoder refuses a position outside the profile's frame with BadFramePosition, the code next_index_in_frame
    // and frame_start_sequence give for a position that is not one; the streamed writer's FrameBroken is for a frame
    // that a cache holds open.
    EXPECT_NO_THROW((void)encode_segment(0, 0, {e}, table, r));
    EXPECT_NO_THROW((void)encode_segment(0, 1, {e}, table, r));
    expect_refusal([&] { (void)encode_segment(0, 2, {e}, table, r); }, RecordV3ErrorCode::BadFramePosition);
    expect_refusal([&] { (void)encode_segment(0, kU64Max, {e}, table, r); }, RecordV3ErrorCode::BadFramePosition);
    EXPECT_NO_THROW((void)encode_segment(1, 7, {e}, table, r));
    expect_refusal([&] { (void)encode_segment(1, 8, {e}, table, r); }, RecordV3ErrorCode::BadFramePosition);

    // The decoder refuses the same stored position, before it reads the body.
    const auto header_of = [&](std::uint64_t profile, std::uint64_t index) {
        return Segment{encode_segment_header(SegmentHeader{profile, index, 0, 0}), std::string()};
    };
    EXPECT_NO_THROW((void)decode_segment(header_of(0, 1), table, r));
    expect_refusal([&] { (void)decode_segment(header_of(0, 2), table, r); }, RecordV3ErrorCode::BadFramePosition);
    expect_refusal([&] { (void)decode_segment(header_of(0, kU64Max), table, r); },
                   RecordV3ErrorCode::BadFramePosition);
    EXPECT_NO_THROW((void)decode_segment(header_of(1, 7), table, r));
    expect_refusal([&] { (void)decode_segment(header_of(1, 8), table, r); }, RecordV3ErrorCode::BadFramePosition);
}

TEST(RecordV3Segment, UnknownReservedStreamCodecAndProfileFailClosed) {
    const auto* core_thread = find_stream_kind(StreamKind::CoreThread);
    ASSERT_NE(core_thread, nullptr);
    EXPECT_EQ(core_thread->code, 4u);
    EXPECT_EQ(find_stream_kind_code(99), nullptr);
    EXPECT_EQ(find_format_code(999), nullptr);
    EXPECT_EQ(find_codec(99), nullptr);

    const ContainerRules r = rules();
    CodecProfileTable    table;
    ASSERT_EQ(table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 2ULL}, r), 0ULL);

    expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 99, std::nullopt, std::nullopt, std::nullopt, 2ULL}, r); },
                   RecordV3ErrorCode::UnknownCodec);
    expect_refusal(
        [&] { (void)CodecProfileTable::restore({CodecProfile{1, 1, 99, std::nullopt, std::nullopt, std::nullopt, 2ULL}}, r); },
        RecordV3ErrorCode::UnknownCodec);

    const SegmentEntry sample{3, 1, std::nullopt, std::string("\x80", 1)};
    expect_refusal([&] { (void)encode_segment(999, 0, {sample}, table, r); }, RecordV3ErrorCode::UnknownProfile);
    const Segment unknown_profile_seg{encode_segment_header({999, 0, 1, 1}), std::string("\x80", 1)};
    expect_refusal([&] { (void)decode_segment(unknown_profile_seg, table, r); }, RecordV3ErrorCode::UnknownProfile);
}

}  // namespace
}  // namespace neograph::program::detail::record_v3

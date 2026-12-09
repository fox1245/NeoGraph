#define ZSTD_STATIC_LINKING_ONLY
#define ZDICT_STATIC_LINKING_ONLY
#include <zdict.h>
#include <zstd.h>

#include "record_v3_cbor.h"
#include "record_v3_codec.h"
#include "record_v3_dictionary.h"
#include "record_v3_segment.h"
#include "record_v3_tuple.h"
#include "sha256.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using neograph::program::detail::record_v3::CodecConstruction;
using neograph::program::detail::record_v3::CodecProfile;
using neograph::program::detail::record_v3::CodecProfileTable;
using neograph::program::detail::record_v3::CodecSettings;
using neograph::program::detail::record_v3::ContainerRules;
using neograph::program::detail::record_v3::ContextCache;
using neograph::program::detail::record_v3::DecodedSegment;
using neograph::program::detail::record_v3::DictionaryEntry;
using neograph::program::detail::record_v3::DictionarySet;
using neograph::program::detail::record_v3::FrameCompressor;
using neograph::program::detail::record_v3::FrameSegmentBytes;
using neograph::program::detail::record_v3::RecordV3Error;
using neograph::program::detail::record_v3::RecordV3ErrorCode;
using neograph::program::detail::record_v3::Segment;
using neograph::program::detail::record_v3::SegmentEntry;
using neograph::program::detail::record_v3::SegmentHeader;
using neograph::program::detail::record_v3::StreamContextKey;
using neograph::program::detail::record_v3::StreamPosition;
using neograph::program::detail::record_v3::StreamWriteHandle;
using neograph::program::detail::record_v3::append_segment_entry;
using neograph::program::detail::record_v3::decode_segment;
using neograph::program::detail::record_v3::decode_segment_header;
using neograph::program::detail::record_v3::decode_streamed_segment;
using neograph::program::detail::record_v3::encode_segment;
using neograph::program::detail::record_v3::encode_streamed_segment;
using neograph::program::detail::record_v3::kOwnIdBytes;
using neograph::program::detail::record_v3::read_frame;
using neograph::program::detail::record_v3::refeed_frame;
using neograph::program::detail::record_v3::container_rules;
using neograph::program::detail::record_v3::write_streamed_segment;

std::string make_sample(std::size_t index, std::string_view tag) {
    return "{\"format\":\"neograph-program-event\",\"version\":2,\"tag\":\"" + std::string(tag) +
           "\",\"seq\":" + std::to_string(index) + ",\"run_id\":\"run-" +
           std::to_string(index % 17) + "\",\"payload\":{\"node\":\"worker_" +
           std::to_string(index % 5) + "\",\"attempt\":1,\"tokens\":" +
           std::to_string(120 + (index * 37) % 400) + "}}";
}

struct Samples {
    std::string              buffer;
    std::vector<std::size_t> sizes;
};

Samples make_samples(std::string_view tag, std::size_t count) {
    Samples samples;
    for (std::size_t i = 0; i < count; ++i) {
        std::string sample = make_sample(i, tag);
        samples.sizes.push_back(sample.size());
        samples.buffer.append(sample);
    }
    return samples;
}

std::vector<std::uint8_t> train_dictionary(const Samples& samples, std::size_t capacity, int level, unsigned id) {
    ZDICT_fastCover_params_t parameters{};
    parameters.d                         = 8;
    parameters.steps                     = 4;
    parameters.f                         = 20;
    parameters.accel                     = 1;
    parameters.nbThreads                 = 1;
    parameters.zParams.compressionLevel  = level;
    parameters.zParams.notificationLevel = 0;
    parameters.zParams.dictID            = id;

    std::vector<std::uint8_t> dictionary(capacity);
    const std::size_t         size = ZDICT_optimizeTrainFromBuffer_fastCover(
        dictionary.data(), dictionary.size(), samples.buffer.data(), samples.sizes.data(),
        static_cast<unsigned>(samples.sizes.size()), &parameters);
    if (ZDICT_isError(size)) {
        throw std::runtime_error(std::string("dictionary training failed: ") + ZDICT_getErrorName(size));
    }
    dictionary.resize(size);
    return dictionary;
}

std::string sha256_lower_hex(std::string_view bytes) {
    const auto digest = neograph::detail::sha256_digest(bytes);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(digest.size() * 2);
    for (const std::uint8_t byte : digest) {
        out.push_back(kHex[byte >> 4u]);
        out.push_back(kHex[byte & 0x0fu]);
    }
    return out;
}

std::string_view as_text(const std::vector<std::uint8_t>& bytes) {
    return std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

DictionaryEntry entry_for(const std::vector<std::uint8_t>& dictionary, std::uint32_t id) {
    return DictionaryEntry{id, sha256_lower_hex(as_text(dictionary)), dictionary.size()};
}

template <typename F>
void expect_refusal(F&& call, RecordV3ErrorCode code) {
    try {
        call();
        FAIL() << "expected a RecordV3Error";
    } catch (const RecordV3Error& error) {
        EXPECT_EQ(error.code(), code) << error.what();
    } catch (...) {
        FAIL() << "expected a RecordV3Error, got another exception";
    }
}

int smallest_window_log() { return ZSTD_cParam_getBounds(ZSTD_c_windowLog).lowerBound; }

std::vector<std::string> three_bodies() {
    std::string medium = make_sample(2, "alpha") + make_sample(3, "alpha");
    std::string large;
    for (std::size_t i = 0; i < 8; ++i) {
        large.append(make_sample(100 + i, "alpha"));
    }
    return {make_sample(1, "alpha"), std::move(medium), std::move(large)};
}

std::uint64_t largest_length(const std::vector<std::string>& bodies) {
    std::uint64_t largest = 0;
    for (const std::string& body : bodies) {
        if (body.size() > largest) {
            largest = body.size();
        }
    }
    return largest;
}

struct CompressedFrame {
    std::vector<std::string>   stored;
    std::vector<std::uint64_t> lengths;
    std::uint64_t              position = 0;
    bool                       ended = false;
};

CompressedFrame compress_frame(const DictionarySet& dictionaries, std::uint32_t dictionary_id,
                               const CodecSettings& settings, const std::vector<std::string>& bodies) {
    FrameCompressor compressor(dictionaries, dictionary_id, settings);
    CompressedFrame frame;
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        frame.stored.push_back(compressor.append(i, bodies[i]));
        frame.lengths.push_back(bodies[i].size());
    }
    frame.position = compressor.position();
    frame.ended    = compressor.ended();
    return frame;
}

/// The profile the reader is given: it names the dictionary and the window, and no level.
CodecProfile streamed_profile(std::uint32_t dictionary_id, std::uint64_t window_log) {
    return CodecProfile{1, 1, 1, static_cast<std::uint64_t>(dictionary_id), window_log};
}

/// A codec 1 profile of the test rules' container version that frames are written under.
CodecProfile streamed_profile_of(std::uint32_t dictionary_id, std::uint64_t window_log, int level,
                                 std::uint64_t restart_frame_k, std::uint64_t field_table_version = 1) {
    return CodecProfile{1, field_table_version, 1, static_cast<std::uint64_t>(dictionary_id), window_log,
                        std::int64_t{level}, restart_frame_k};
}

std::vector<std::string> read_segments(const DictionarySet& dictionaries, std::uint32_t dictionary_id,
                                       const CodecSettings& settings, std::uint64_t max_body_bytes,
                                       const std::vector<std::string>& stored,
                                       const std::vector<std::uint64_t>& lengths,
                                       std::size_t count, std::uint64_t target) {
    std::vector<FrameSegmentBytes> segments;
    segments.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        segments.push_back(FrameSegmentBytes{lengths[i], stored[i], static_cast<std::uint64_t>(i)});
    }
    return read_frame(dictionaries, streamed_profile(dictionary_id, settings.window_log), max_body_bytes,
                      segments, target);
}

struct TestDictionary {
    std::uint32_t             id = 0;
    std::vector<std::uint8_t> bytes;
};

TestDictionary trained(std::uint32_t id) {
    TestDictionary dictionary;
    dictionary.id    = id;
    dictionary.bytes = train_dictionary(make_samples("alpha", 96), 2048, 3, id);
    return dictionary;
}

void add(DictionarySet& dictionaries, const TestDictionary& dictionary) {
    dictionaries.add(entry_for(dictionary.bytes, dictionary.id), as_text(dictionary.bytes));
}

std::shared_ptr<DictionarySet> shared_set(const TestDictionary& dictionary) {
    auto owned = std::make_shared<DictionarySet>();
    add(*owned, dictionary);
    return owned;
}

// Both codecs are declared and this build encodes and decodes them. Field table versions 1 and 2 are read; version 1
// is written.
ContainerRules streamed_rules() {
    ContainerRules rules{{1},
                         {{0, CodecConstruction::None, true, true}, {1, CodecConstruction::StreamedZstd, true, true}},
                         1u << 20,
                         4};
    rules.field_table_versions = {1, 2};
    rules.write_field_table_version = 1;
    rules.max_restart_frame_k = 64;
    return rules;
}

// The same rules for a build that writes another field table version, to intern a profile of that version beside the
// profiles of version 1.
ContainerRules streamed_rules_writing(std::uint64_t field_table_version) {
    ContainerRules rules = streamed_rules();
    rules.write_field_table_version = field_table_version;
    return rules;
}

std::string sample_own_id() {
    std::string id(kOwnIdBytes, '\0');
    for (std::size_t i = 0; i < kOwnIdBytes; ++i) {
        id[i] = static_cast<char>(static_cast<std::uint8_t>(i));
    }
    return id;
}

std::vector<SegmentEntry> streamed_entries(std::uint64_t index) {
    std::string own_id = sample_own_id();
    own_id[0] = static_cast<char>(static_cast<std::uint8_t>(index & 0xFFu));
    const SegmentEntry first{3 + index, 1, own_id, std::string("\x82\x01\x61\x61", 4)};
    const SegmentEntry second{12, 8, std::nullopt, std::string("\x80", 1)};
    return {first, second};
}

std::string raw_body_of(const std::vector<SegmentEntry>& entries, const ContainerRules& rules) {
    std::string body;
    for (const SegmentEntry& entry : entries) {
        append_segment_entry(body, entry, rules);
    }
    return body;
}

FrameCompressor make_context(const DictionarySet& dictionaries, std::uint32_t dictionary_id,
                             const CodecSettings& settings) {
    return FrameCompressor(dictionaries, dictionary_id, settings);
}

/// The writer-side fixture whose dictionary set is shared by the caches it feeds, as the cache interface requires.
/// Profile 0 declares the fixture's dictionary, window, level and K.
struct WriterFixture {
    explicit WriterFixture(std::uint32_t id, std::uint64_t frame_segments = 3, int level = 3)
        : dictionary(trained(id)),
          settings{level, static_cast<std::uint64_t>(smallest_window_log()), frame_segments} {
        auto owned = std::make_shared<DictionarySet>();
        add(*owned, dictionary);
        dictionaries = std::move(owned);
        EXPECT_EQ(table.intern(streamed_profile_of(dictionary.id, settings.window_log, level, settings.restart_frame_k),
                               rules),
                  0ULL);
        FrameCompressor sample(*dictionaries, dictionary.id, settings);
        for (std::uint64_t index = 0; index < settings.restart_frame_k; ++index) {
            (void)sample.append(index, raw_body_of(streamed_entries(index), rules));
        }
        memory = sample.memory_bytes();
    }

    TestDictionary                 dictionary;
    std::shared_ptr<DictionarySet> dictionaries;
    ContainerRules                 rules = streamed_rules();
    CodecProfileTable              table;
    CodecSettings                  settings;
    std::uint64_t                  memory = 0;
};

/// The committed position a handle's segment ends at, under the head token the writer tests give every commit.
StreamPosition committed_position(const StreamWriteHandle& handle) {
    return StreamPosition{handle.sequence(), "head"};
}

std::vector<std::string> frame_bodies(const ContainerRules& rules, std::uint64_t count) {
    std::vector<std::string> bodies;
    for (std::uint64_t index = 0; index < count; ++index) {
        bodies.push_back(raw_body_of(streamed_entries(index), rules));
    }
    return bodies;
}

/// The write of the segment after the committed position (0, "head") of "stream" under profile 0.
StreamWriteHandle write_second_position(ContextCache& cache, const WriterFixture& fixture,
                                        const std::function<std::vector<std::string>()>& load) {
    return write_streamed_segment(cache, fixture.table, fixture.rules, "stream", "head",
                                  std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{0}, 0, load,
                                  streamed_entries(1));
}

/// The cache holds, for "stream" at (0, "head"), a context that a re-feed of the committed body would not build. The
/// write after that position destroys the context, re-feeds, and gives the segment a cache that holds nothing gives;
/// the take counts as a hit, and the re-fed context is what the handle promotes.
void expect_cached_context_is_replaced_by_a_refeed(const WriterFixture& fixture, ContextCache& cache) {
    const std::vector<std::string> bodies = frame_bodies(fixture.rules, 2);
    const CompressedFrame          held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);
    std::size_t calls = 0;
    const auto  load  = [&calls, &bodies]() {
        ++calls;
        return std::vector<std::string>{bodies[0]};
    };

    const std::size_t hits_before = cache.hit_count();
    StreamWriteHandle second      = write_second_position(cache, fixture, load);
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(cache.hit_count(), hits_before + 1);
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(second.index_in_frame(), 1U);
    EXPECT_EQ(second.segment().body, held.stored[1]);

    ContextCache      cold(fixture.dictionaries, cache.budget_bytes());
    StreamWriteHandle first = write_streamed_segment(cold, fixture.table, fixture.rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(first.segment().body, held.stored[0]);
    calls = 0;
    StreamWriteHandle cold_second = write_second_position(cold, fixture, load);
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(second.segment(), cold_second.segment());

    second.promote(committed_position(second));
    EXPECT_EQ(cache.size(), 1U);
    const std::vector<Segment> segments{first.segment(), second.segment()};
    for (std::uint64_t target = 0; target < 2; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, fixture.rules).entries,
                  streamed_entries(target));
    }
}

/// The segments of a frame of `count` positions written under profile 0 of the fixture's own table and rules.
std::vector<Segment> written_segments(const WriterFixture& fixture, std::uint64_t count) {
    FrameCompressor      frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings);
    std::vector<Segment> segments;
    for (std::uint64_t index = 0; index < count; ++index) {
        segments.push_back(
            encode_streamed_segment(frame, 0, index, streamed_entries(index), fixture.table, fixture.rules));
    }
    return segments;
}

/// Every entry point that writes under profile 0 of `table` is refused with `code` by `rules`, and keeps nothing: the
/// context the cache holds for the stream stays and is not taken, the callback is not called, and the compressor is as
/// it was. The same table is read under the same rules.
void expect_every_write_under_profile_0_refused(const WriterFixture& fixture, const CodecProfileTable& table,
                                                const ContainerRules& rules, RecordV3ErrorCode code) {
    const std::vector<Segment>     segments = written_segments(fixture, 2);
    const std::vector<std::string> bodies   = frame_bodies(fixture.rules, 2);
    std::size_t                    calls    = 0;
    const auto                     load     = [&calls, &bodies]() {
        ++calls;
        return std::vector<std::string>{bodies[0]};
    };

    ContextCache                       cache(fixture.dictionaries, fixture.memory * 8);
    const std::span<const std::string> committed(bodies.data(), 1);
    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}},
                  refeed_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, committed));
    ASSERT_EQ(cache.size(), 1U);
    const std::uint64_t held_bytes = cache.bytes();

    // A frame start, which would destroy the stream's entry, and a write that would take it.
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, table, rules, "stream", "head", std::nullopt, std::nullopt,
                                         std::nullopt, 0, load, streamed_entries(0));
        },
        code);
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, table, rules, "stream", "head", std::uint64_t{0}, std::uint64_t{0},
                                         std::uint64_t{0}, 0, load, streamed_entries(1));
        },
        code);
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(cache.hit_count() + cache.miss_count(), 0U);
    EXPECT_EQ(cache.size(), 1U);
    EXPECT_EQ(cache.bytes(), held_bytes);
    EXPECT_EQ(cache.eviction_count(), 0U);

    FrameCompressor frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings);
    expect_refusal([&] { (void)encode_streamed_segment(frame, 0, 0, streamed_entries(0), table, rules); }, code);
    EXPECT_TRUE(frame.usable());
    EXPECT_EQ(frame.position(), 0U);
    EXPECT_EQ(frame.compression_call_count(), 0U);
    EXPECT_FALSE(frame.frame_profile().has_value());

    for (std::uint64_t target = 0; target < 2; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, prefix, target, table, rules).entries,
                  streamed_entries(target));
    }
}

}  // namespace

TEST(RecordV3Codec, RoundTripsAFullFrameAtTwoLevels) {
    const TestDictionary dictionary = trained(41301);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);

    for (const int level : {1, 3}) {
        const CodecSettings settings{level, static_cast<std::uint64_t>(smallest_window_log()), 3};
        const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);

        ASSERT_EQ(frame.stored.size(), bodies.size());
        EXPECT_EQ(frame.position, bodies.size());
        EXPECT_TRUE(frame.ended);

        const std::vector<std::string> restored =
            read_segments(dictionaries, dictionary.id, settings, max_body, frame.stored, frame.lengths,
                          frame.stored.size(), bodies.size() - 1);
        EXPECT_EQ(restored, bodies);
    }
}

TEST(RecordV3Codec, RoundTripsAPartialFrameAtTwoLevels) {
    const TestDictionary dictionary = trained(41302);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    std::vector<std::string> bodies = three_bodies();
    bodies.pop_back();
    const std::uint64_t max_body = largest_length(bodies);

    for (const int level : {1, 3}) {
        const CodecSettings settings{level, static_cast<std::uint64_t>(smallest_window_log()), 3};
        const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);

        EXPECT_EQ(frame.position, bodies.size());
        EXPECT_FALSE(frame.ended);

        const std::vector<std::string> restored =
            read_segments(dictionaries, dictionary.id, settings, max_body, frame.stored, frame.lengths,
                          frame.stored.size(), bodies.size() - 1);
        EXPECT_EQ(restored, bodies);
    }
}

TEST(RecordV3Codec, ReadsTheSegmentsFromTheFrameStartThroughTheTarget) {
    const TestDictionary dictionary = trained(41303);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies   = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);

    for (std::size_t target = 0; target < bodies.size(); ++target) {
        const std::vector<std::string> expected(bodies.begin(), bodies.begin() + target + 1);
        const std::vector<std::string> restored =
            read_segments(dictionaries, dictionary.id, settings, max_body, frame.stored, frame.lengths,
                          target + 1, target);
        EXPECT_EQ(restored, expected);
    }
}

TEST(RecordV3Codec, RefusesWhenASegmentThroughTheTargetIsMissing) {
    const TestDictionary dictionary = trained(41304);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies   = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);

    expect_refusal(
        [&] {
            (void)read_segments(dictionaries, dictionary.id, settings, max_body, frame.stored,
                                frame.lengths, 2, 2);
        },
        RecordV3ErrorCode::FrameBroken);
}

TEST(RecordV3Codec, RefusesBytesThatStartInTheMiddleOfAFrame) {
    const TestDictionary dictionary = trained(41305);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies   = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);

    std::vector<std::string>   stored{frame.stored[1], frame.stored[2]};
    std::vector<std::uint64_t> lengths{frame.lengths[1], frame.lengths[2]};
    expect_refusal(
        [&] { (void)read_segments(dictionaries, dictionary.id, settings, max_body, stored, lengths, 2, 0); },
        RecordV3ErrorCode::CorruptBody);
}

TEST(RecordV3Codec, RefusesAnUnknownDictionary) {
    const TestDictionary dictionary = trained(41306);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies   = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);

    expect_refusal(
        [&] {
            (void)read_segments(dictionaries, dictionary.id + 1, settings, max_body, frame.stored,
                                frame.lengths, frame.stored.size(), 0);
        },
        RecordV3ErrorCode::UnknownProfile);
}

TEST(RecordV3Codec, RefusesAFrameOfAnotherDictionary) {
    const TestDictionary first  = trained(41307);
    const TestDictionary second = trained(41308);
    ASSERT_NE(first.bytes, second.bytes);
    DictionarySet dictionaries;
    add(dictionaries, first);
    add(dictionaries, second);
    const std::vector<std::string> bodies   = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const CompressedFrame frame = compress_frame(dictionaries, first.id, settings, bodies);

    expect_refusal(
        [&] {
            (void)read_segments(dictionaries, second.id, settings, max_body, frame.stored, frame.lengths,
                                frame.stored.size(), 0);
        },
        RecordV3ErrorCode::IdMismatch);
}

TEST(RecordV3Codec, RefusesABodyLengthThatDiffersFromTheHeader) {
    const TestDictionary dictionary = trained(41309);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies   = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);

    std::vector<std::uint64_t> longer = frame.lengths;
    longer[1] += 1;
    expect_refusal(
        [&] {
            (void)read_segments(dictionaries, dictionary.id, settings, max_body + 1, frame.stored, longer,
                                frame.stored.size(), 1);
        },
        RecordV3ErrorCode::BodyLengthMismatch);

    std::vector<std::uint64_t> shorter = frame.lengths;
    ASSERT_GT(shorter[1], 0u);
    shorter[1] -= 1;
    expect_refusal(
        [&] {
            (void)read_segments(dictionaries, dictionary.id, settings, max_body, frame.stored, shorter,
                                frame.stored.size(), 1);
        },
        RecordV3ErrorCode::BodyLengthMismatch);
}

TEST(RecordV3Codec, RefusesABodyAboveTheDeclaredMaximum) {
    const TestDictionary dictionary = trained(41310);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies = three_bodies();
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);
    ASSERT_GT(frame.lengths[0], 1u);

    expect_refusal(
        [&] {
            (void)read_segments(dictionaries, dictionary.id, settings, frame.lengths[0] - 1, frame.stored,
                                frame.lengths, frame.stored.size(), 0);
        },
        RecordV3ErrorCode::BodyTooLarge);
}

TEST(RecordV3Codec, RefusesAFrameWhoseWindowIsLargerThanTheProfile) {
    const TestDictionary dictionary = trained(41311);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);
    const CodecSettings wide{3, static_cast<std::uint64_t>(smallest_window_log() + 3), 3};
    const CodecSettings narrow{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, wide, bodies);

    expect_refusal(
        [&] {
            (void)read_segments(dictionaries, dictionary.id, narrow, max_body, frame.stored, frame.lengths,
                                frame.stored.size(), 0);
        },
        RecordV3ErrorCode::BadProfile);
}

TEST(RecordV3Codec, RefusesBytesTheLibraryRefuses) {
    const TestDictionary dictionary = trained(41312);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};

    std::vector<std::string>   stored{"not a zstd frame at all"};
    std::vector<std::uint64_t> lengths{0};
    expect_refusal(
        [&] { (void)read_segments(dictionaries, dictionary.id, settings, 0, stored, lengths, 1, 0); },
        RecordV3ErrorCode::CorruptBody);

    std::vector<std::string>   truncated{"abc"};
    expect_refusal(
        [&] { (void)read_segments(dictionaries, dictionary.id, settings, 0, truncated, lengths, 1, 0); },
        RecordV3ErrorCode::CorruptBody);
}

TEST(RecordV3Codec, RefusesSettingsOutsideTheLibraryBounds) {
    const ZSTD_bounds level_bounds  = ZSTD_cParam_getBounds(ZSTD_c_compressionLevel);
    const ZSTD_bounds window_bounds = ZSTD_cParam_getBounds(ZSTD_c_windowLog);
    const std::uint64_t window      = static_cast<std::uint64_t>(window_bounds.lowerBound);

    expect_refusal(
        [&] {
            neograph::program::detail::record_v3::validate_codec_settings(
                CodecSettings{level_bounds.upperBound + 1, window, 1});
        },
        RecordV3ErrorCode::BadProfile);
    expect_refusal(
        [&] {
            neograph::program::detail::record_v3::validate_codec_settings(
                CodecSettings{level_bounds.lowerBound - 1, window, 1});
        },
        RecordV3ErrorCode::BadProfile);
    expect_refusal(
        [&] {
            neograph::program::detail::record_v3::validate_codec_settings(
                CodecSettings{1, static_cast<std::uint64_t>(window_bounds.upperBound) + 1, 1});
        },
        RecordV3ErrorCode::BadProfile);
    expect_refusal(
        [&] {
            neograph::program::detail::record_v3::validate_codec_settings(
                CodecSettings{1, static_cast<std::uint64_t>(window_bounds.lowerBound) - 1, 1});
        },
        RecordV3ErrorCode::BadProfile);
    expect_refusal(
        [&] {
            neograph::program::detail::record_v3::validate_codec_settings(CodecSettings{1, window, 0});
        },
        RecordV3ErrorCode::BadProfile);
}

TEST(RecordV3Codec, RefusesAPositionThatIsNotTheNext) {
    const TestDictionary dictionary = trained(41313);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies = three_bodies();
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};

    FrameCompressor compressor(dictionaries, dictionary.id, settings);
    expect_refusal([&] { (void)compressor.append(1, bodies[0]); }, RecordV3ErrorCode::FrameBroken);
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        EXPECT_FALSE(compressor.append(i, bodies[i]).empty());
    }
    EXPECT_TRUE(compressor.ended());
    expect_refusal([&] { (void)compressor.append(3, bodies[0]); }, RecordV3ErrorCode::FrameBroken);
}

TEST(RecordV3Codec, RefusesAnUnknownDictionaryForACompressor) {
    const TestDictionary dictionary = trained(41314);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};

    expect_refusal(
        [&] {
            FrameCompressor compressor(dictionaries, dictionary.id + 1, settings);
            (void)compressor;
        },
        RecordV3ErrorCode::UnknownProfile);
}

TEST(RecordV3Container, EntriesRoundTripThroughStreamedSegments) {
    const TestDictionary dictionary = trained(41401);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);

    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};
    const CodecProfile   profile = streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k);
    CodecProfileTable    table;
    ASSERT_EQ(table.intern(profile, rules), 0ULL);

    FrameCompressor                          frame(dictionaries, dictionary.id, settings);
    std::vector<Segment>                     segments;
    std::vector<std::vector<SegmentEntry>>   expected;
    for (std::uint64_t index = 0; index < settings.restart_frame_k; ++index) {
        const std::vector<SegmentEntry> entries = streamed_entries(index);
        const Segment segment = encode_streamed_segment(frame, 0, index, entries, table, rules);
        const SegmentHeader header = decode_segment_header(segment.header);
        EXPECT_EQ(header.profile_id, 0ULL);
        EXPECT_EQ(header.index_in_frame, index);
        EXPECT_EQ(header.entry_count, entries.size());
        EXPECT_EQ(header.body_length, raw_body_of(entries, rules).size());
        segments.push_back(segment);
        expected.push_back(entries);
    }
    EXPECT_TRUE(frame.ended());
    EXPECT_EQ(frame.position(), settings.restart_frame_k);

    for (std::uint64_t target = 0; target < settings.restart_frame_k; ++target) {
        const std::span<const Segment> frame_prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment           decoded =
            decode_streamed_segment(dictionaries, frame_prefix, target, table, rules);
        EXPECT_EQ(decoded.header.index_in_frame, target);
        EXPECT_EQ(decoded.profile, profile);
        EXPECT_EQ(decoded.entries, expected[static_cast<std::size_t>(target)]);
    }
}

TEST(RecordV3Container, CodecZeroSegmentBytesAreUnchanged) {
    const ContainerRules rules = streamed_rules();
    CodecProfileTable    table;
    ASSERT_EQ(table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 4ULL}, rules), 0ULL);

    const std::string  own_id = sample_own_id();
    const SegmentEntry first{3, 1, own_id, std::string("\x80", 1)};
    const SegmentEntry second{12, 8, std::nullopt, std::string("\x82\x01\x61\x61", 4)};

    const Segment segment = encode_segment(0, 0, {first, second}, table, rules);

    std::string expected_body = std::string("\x84\x03\x01\x58\x20", 5);
    expected_body.append(own_id);
    expected_body.append("\x80", 1);
    expected_body.append("\x84\x0c\x08\xf6\x82\x01\x61\x61", 8);
    EXPECT_EQ(segment.header, (std::string("\x84\x00\x00\x02\x18\x2e", 6)));
    EXPECT_EQ(segment.body, expected_body);
    EXPECT_EQ(decode_segment(segment, table, rules).entries, (std::vector<SegmentEntry>{first, second}));
}

TEST(RecordV3Container, StreamedProfileNeedsADictionaryAndAWindow) {
    const ContainerRules rules = streamed_rules();
    CodecProfileTable    table;
    expect_refusal(
        [&] { (void)table.intern(CodecProfile{1, 1, 1, std::nullopt, 19ULL, std::int64_t{3}, 3ULL}, rules); },
        RecordV3ErrorCode::BadProfile);
    expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 1, 7ULL, std::nullopt, std::int64_t{3}, 3ULL}, rules); },
                   RecordV3ErrorCode::BadProfile);
}

TEST(RecordV3Container, StreamedEntryPointsRefuseAnotherConstruction) {
    const TestDictionary dictionary = trained(41402);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);

    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};
    CodecProfileTable    table;
    ASSERT_EQ(table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 4ULL}, rules), 0ULL);
    ASSERT_EQ(table.intern(streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k),
                           rules), 1ULL);

    const Segment                  plain = encode_segment(0, 0, streamed_entries(0), table, rules);
    const std::span<const Segment> one(&plain, 1);
    expect_refusal([&] { (void)decode_streamed_segment(dictionaries, one, 0, table, rules); },
                   RecordV3ErrorCode::CodecUnavailable);

    FrameCompressor frame(dictionaries, dictionary.id, settings);
    expect_refusal([&] { (void)encode_streamed_segment(frame, 0, 0, streamed_entries(0), table, rules); },
                   RecordV3ErrorCode::CodecUnavailable);
}

TEST(RecordV3Container, RefusesAFrameChainWithAGap) {
    const TestDictionary dictionary = trained(41403);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);

    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};
    const CodecProfile   profile = streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k);
    CodecProfileTable    table;
    ASSERT_EQ(table.intern(profile, rules), 0ULL);

    FrameCompressor      frame(dictionaries, dictionary.id, settings);
    std::vector<Segment> segments;
    for (std::uint64_t index = 0; index < settings.restart_frame_k; ++index) {
        segments.push_back(encode_streamed_segment(frame, 0, index, streamed_entries(index), table, rules));
    }

    const Segment                  skipped[2] = {segments[0], segments[2]};
    const std::span<const Segment> with_gap(skipped, 2);
    expect_refusal([&] { (void)decode_streamed_segment(dictionaries, with_gap, 1, table, rules); },
                   RecordV3ErrorCode::FrameBroken);

    const std::span<const Segment> from_middle(segments.data() + 1, 2);
    expect_refusal([&] { (void)decode_streamed_segment(dictionaries, from_middle, 0, table, rules); },
                   RecordV3ErrorCode::FrameBroken);

    const std::span<const Segment> through_first(segments.data(), 1);
    expect_refusal([&] { (void)decode_streamed_segment(dictionaries, through_first, 1, table, rules); },
                   RecordV3ErrorCode::FrameBroken);
}

TEST(RecordV3Container, DecodesWithTheProfilesOwnDictionaryAndWindow) {
    const TestDictionary dictionary = trained(41404);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);

    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};
    const CodecProfile   profile = streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k);
    CodecProfileTable    table;
    ASSERT_EQ(table.intern(profile, rules), 0ULL);
    ASSERT_EQ(
        table.intern(streamed_profile_of(dictionary.id, window + 1, settings.level, settings.restart_frame_k), rules),
        1ULL);

    FrameCompressor      frame(dictionaries, dictionary.id, settings);
    std::vector<Segment> segments;
    for (std::uint64_t index = 0; index < settings.restart_frame_k; ++index) {
        segments.push_back(encode_streamed_segment(frame, 0, index, streamed_entries(index), table, rules));
    }
    for (std::uint64_t target = 0; target < settings.restart_frame_k; ++target) {
        const std::span<const Segment> frame_prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment           decoded =
            decode_streamed_segment(dictionaries, frame_prefix, target, table, rules);
        EXPECT_EQ(decoded.profile, profile);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }
}

TEST(RecordV3Container, RefusesANonNextPosition) {
    const TestDictionary dictionary = trained(41405);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);

    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};
    const CodecProfile   profile = streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k);
    CodecProfileTable    table;
    ASSERT_EQ(table.intern(profile, rules), 0ULL);

    FrameCompressor frame(dictionaries, dictionary.id, settings);
    expect_refusal([&] { (void)encode_streamed_segment(frame, 0, 1, streamed_entries(1), table, rules); },
                   RecordV3ErrorCode::FrameBroken);
}

TEST(RecordV3Container, RefeedingCommittedBodiesMatchesAHeldFrame) {
    const TestDictionary dictionary = trained(41406);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);

    const ContainerRules     rules          = streamed_rules();
    const std::uint64_t      window         = static_cast<std::uint64_t>(smallest_window_log());
    const std::uint64_t      frame_segments = 3;
    std::vector<std::string> bodies;
    for (std::uint64_t index = 0; index < frame_segments; ++index) {
        bodies.push_back(raw_body_of(streamed_entries(index), rules));
    }

    for (const int level : {1, 3}) {
        const CodecSettings settings{level, window, frame_segments};
        for (std::uint64_t target = 0; target < frame_segments; ++target) {
            FrameCompressor held(dictionaries, dictionary.id, settings);
            for (std::uint64_t index = 0; index < target; ++index) {
                (void)held.append(index, bodies[static_cast<std::size_t>(index)]);
            }
            const std::string held_bytes = held.append(target, bodies[static_cast<std::size_t>(target)]);

            const std::span<const std::string> committed(bodies.data(), static_cast<std::size_t>(target));
            FrameCompressor                    refed = refeed_frame(dictionaries, dictionary.id, settings, committed);
            EXPECT_EQ(refed.position(), target);
            EXPECT_EQ(refed.settings(), settings);
            EXPECT_EQ(refed.dictionary_id(), dictionary.id);
            EXPECT_EQ(refed.append(target, bodies[static_cast<std::size_t>(target)]), held_bytes);
            EXPECT_EQ(refed.ended(), held.ended());
        }
    }
}

TEST(RecordV3Container, RefusesRefeedingAFullFrame) {
    const TestDictionary dictionary = trained(41407);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);

    const ContainerRules rules          = streamed_rules();
    const std::uint64_t  window         = static_cast<std::uint64_t>(smallest_window_log());
    const std::uint64_t  frame_segments = 2;
    const CodecSettings  settings{3, window, frame_segments};

    std::vector<std::string> bodies;
    for (std::uint64_t index = 0; index < frame_segments; ++index) {
        bodies.push_back(raw_body_of(streamed_entries(index), rules));
    }
    const std::span<const std::string> full(bodies.data(), bodies.size());
    expect_refusal([&] { (void)refeed_frame(dictionaries, dictionary.id, settings, full); },
                   RecordV3ErrorCode::FrameBroken);
}

TEST(RecordV3ContextCache, TakeOutOfAHeldContextIsAHitAndAMissingKeyIsAMiss) {
    const TestDictionary dictionary = trained(41501);
    const auto           dictionaries = shared_set(dictionary);

    const CodecSettings   settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const FrameCompressor context = make_context(*dictionaries, dictionary.id, settings);
    const std::uint64_t   memory  = context.memory_bytes();
    ASSERT_GT(memory, 0ULL);

    ContextCache           cache(dictionaries, memory * 2);
    const StreamContextKey key{"stream", StreamPosition{0, "head"}};
    cache.promote(key, make_context(*dictionaries, dictionary.id, settings));

    EXPECT_EQ(cache.size(), 1U);
    EXPECT_EQ(cache.bytes(), memory);
    EXPECT_EQ(cache.budget_bytes(), memory * 2);
    EXPECT_EQ(cache.hit_count(), 0U);
    EXPECT_EQ(cache.miss_count(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);

    const std::optional<FrameCompressor> taken = cache.take(key);
    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(taken->position(), 0U);
    EXPECT_FALSE(taken->ended());
    EXPECT_EQ(taken->dictionary_id(), dictionary.id);
    EXPECT_EQ(taken->settings(), settings);
    EXPECT_EQ(taken->memory_bytes(), memory);
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.hit_count(), 1U);
    EXPECT_EQ(cache.miss_count(), 0U);

    EXPECT_FALSE(cache.take(key).has_value());
    EXPECT_EQ(cache.miss_count(), 1U);
    EXPECT_EQ(cache.hit_count(), 1U);
}

TEST(RecordV3ContextCache, TakeOutMatchesTheStreamKeyAndCommittedSequence) {
    const TestDictionary dictionary = trained(41502);
    const auto           dictionaries = shared_set(dictionary);

    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const std::uint64_t memory = make_context(*dictionaries, dictionary.id, settings).memory_bytes();
    ContextCache        cache(dictionaries, memory * 2);

    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}},
                  make_context(*dictionaries, dictionary.id, settings));
    EXPECT_FALSE(cache.take(StreamContextKey{"other", StreamPosition{0, "head"}}).has_value());
    EXPECT_EQ(cache.size(), 1U);
    EXPECT_EQ(cache.miss_count(), 1U);
    EXPECT_EQ(cache.hit_count(), 0U);

    EXPECT_TRUE(cache.take(StreamContextKey{"stream", StreamPosition{0, "head"}}).has_value());
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.hit_count(), 1U);
    EXPECT_EQ(cache.miss_count(), 1U);

    cache.promote(StreamContextKey{"stream", StreamPosition{1, "head"}},
                  make_context(*dictionaries, dictionary.id, settings));
    EXPECT_FALSE(cache.take(StreamContextKey{"stream", StreamPosition{2, "head"}}).has_value());
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.miss_count(), 2U);
}

TEST(RecordV3ContextCache, PromoteReplacesTheContextAtTheKey) {
    const TestDictionary dictionary = trained(41503);
    const auto           dictionaries = shared_set(dictionary);

    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const std::uint64_t memory = make_context(*dictionaries, dictionary.id, settings).memory_bytes();
    ContextCache        cache(dictionaries, memory * 2);

    const StreamContextKey key{"stream", StreamPosition{0, "head"}};
    cache.promote(key, make_context(*dictionaries, dictionary.id, settings));
    EXPECT_EQ(cache.size(), 1U);
    EXPECT_EQ(cache.bytes(), memory);
    EXPECT_EQ(cache.eviction_count(), 0U);

    const std::optional<FrameCompressor> first = cache.take(key);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);

    cache.promote(key, make_context(*dictionaries, dictionary.id, settings));
    EXPECT_EQ(cache.size(), 1U);
    EXPECT_EQ(cache.bytes(), memory);
    EXPECT_EQ(cache.eviction_count(), 0U);
    cache.promote(key, make_context(*dictionaries, dictionary.id, settings));
    EXPECT_EQ(cache.size(), 1U);
    EXPECT_EQ(cache.bytes(), memory);
    EXPECT_EQ(cache.eviction_count(), 0U);
    const std::optional<FrameCompressor> second = cache.take(key);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->memory_bytes(), memory);
    EXPECT_EQ(cache.hit_count(), 2U);
    EXPECT_EQ(cache.miss_count(), 0U);
}

TEST(RecordV3ContextCache, TheBudgetEvictsTheLeastRecentlyUsedContext) {
    const TestDictionary dictionary = trained(41504);
    const auto           dictionaries = shared_set(dictionary);

    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const std::uint64_t memory = make_context(*dictionaries, dictionary.id, settings).memory_bytes();
    ContextCache        cache(dictionaries, memory * 2);

    const StreamContextKey first{"first", StreamPosition{0, "head"}};
    const StreamContextKey second{"second", StreamPosition{0, "head"}};
    const StreamContextKey third{"third", StreamPosition{0, "head"}};
    cache.promote(first, make_context(*dictionaries, dictionary.id, settings));
    cache.promote(second, make_context(*dictionaries, dictionary.id, settings));
    EXPECT_EQ(cache.size(), 2U);
    EXPECT_EQ(cache.bytes(), memory * 2);
    EXPECT_EQ(cache.eviction_count(), 0U);

    cache.promote(third, make_context(*dictionaries, dictionary.id, settings));
    EXPECT_EQ(cache.size(), 2U);
    EXPECT_EQ(cache.bytes(), memory * 2);
    EXPECT_EQ(cache.eviction_count(), 1U);

    EXPECT_FALSE(cache.take(first).has_value());
    EXPECT_TRUE(cache.take(second).has_value());
    EXPECT_TRUE(cache.take(third).has_value());
    EXPECT_EQ(cache.miss_count(), 1U);
    EXPECT_EQ(cache.hit_count(), 2U);
    EXPECT_EQ(cache.eviction_count(), 1U);
}

TEST(RecordV3ContextCache, PromoteMovesAContextToTheMostRecentUse) {
    const TestDictionary dictionary = trained(41505);
    const auto           dictionaries = shared_set(dictionary);

    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const std::uint64_t memory = make_context(*dictionaries, dictionary.id, settings).memory_bytes();
    ContextCache        cache(dictionaries, memory * 2);

    const StreamContextKey first{"first", StreamPosition{0, "head"}};
    const StreamContextKey second{"second", StreamPosition{0, "head"}};
    const StreamContextKey third{"third", StreamPosition{0, "head"}};
    cache.promote(first, make_context(*dictionaries, dictionary.id, settings));
    cache.promote(second, make_context(*dictionaries, dictionary.id, settings));
    ASSERT_TRUE(cache.take(first).has_value());
    cache.promote(first, make_context(*dictionaries, dictionary.id, settings));
    EXPECT_EQ(cache.size(), 2U);
    EXPECT_EQ(cache.bytes(), memory * 2);
    EXPECT_EQ(cache.eviction_count(), 0U);

    cache.promote(third, make_context(*dictionaries, dictionary.id, settings));
    EXPECT_EQ(cache.size(), 2U);
    EXPECT_EQ(cache.bytes(), memory * 2);
    EXPECT_EQ(cache.eviction_count(), 1U);

    EXPECT_FALSE(cache.take(second).has_value());
    EXPECT_TRUE(cache.take(first).has_value());
    EXPECT_TRUE(cache.take(third).has_value());
}

TEST(RecordV3ContextCache, EvictsInTheOrderOfLeastRecentUse) {
    const TestDictionary dictionary = trained(41506);
    const auto           dictionaries = shared_set(dictionary);

    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const std::uint64_t memory = make_context(*dictionaries, dictionary.id, settings).memory_bytes();
    ContextCache        cache(dictionaries, memory * 2);

    const StreamContextKey first{"first", StreamPosition{0, "head"}};
    const StreamContextKey second{"second", StreamPosition{0, "head"}};
    const StreamContextKey third{"third", StreamPosition{0, "head"}};
    const StreamContextKey fourth{"fourth", StreamPosition{0, "head"}};
    cache.promote(first, make_context(*dictionaries, dictionary.id, settings));
    cache.promote(second, make_context(*dictionaries, dictionary.id, settings));
    cache.promote(third, make_context(*dictionaries, dictionary.id, settings));
    EXPECT_EQ(cache.eviction_count(), 1U);
    EXPECT_EQ(cache.size(), 2U);

    cache.promote(fourth, make_context(*dictionaries, dictionary.id, settings));
    EXPECT_EQ(cache.eviction_count(), 2U);
    EXPECT_EQ(cache.size(), 2U);

    EXPECT_FALSE(cache.take(first).has_value());
    EXPECT_FALSE(cache.take(second).has_value());
    EXPECT_TRUE(cache.take(third).has_value());
    EXPECT_TRUE(cache.take(fourth).has_value());
    EXPECT_EQ(cache.miss_count(), 2U);
    EXPECT_EQ(cache.hit_count(), 2U);
}

TEST(RecordV3ContextCache, DropRemovesTheContextWithoutCountingAnEviction) {
    const TestDictionary dictionary = trained(41507);
    const auto           dictionaries = shared_set(dictionary);

    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const std::uint64_t memory = make_context(*dictionaries, dictionary.id, settings).memory_bytes();
    ContextCache        cache(dictionaries, memory * 2);

    const StreamContextKey key{"stream", StreamPosition{0, "head"}};
    cache.promote(key, make_context(*dictionaries, dictionary.id, settings));
    EXPECT_EQ(cache.size(), 1U);
    EXPECT_EQ(cache.bytes(), memory);

    EXPECT_TRUE(cache.drop("stream"));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);
    EXPECT_EQ(cache.hit_count(), 0U);
    EXPECT_EQ(cache.miss_count(), 0U);

    EXPECT_FALSE(cache.drop("stream"));
}

TEST(RecordV3ContextCache, ClearRemovesTheContextsWithoutCountingAnEviction) {
    const TestDictionary dictionary = trained(41508);
    const auto           dictionaries = shared_set(dictionary);

    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const std::uint64_t memory = make_context(*dictionaries, dictionary.id, settings).memory_bytes();
    ContextCache        cache(dictionaries, memory * 2);

    cache.promote(StreamContextKey{"first", StreamPosition{0, "head"}},
                  make_context(*dictionaries, dictionary.id, settings));
    cache.promote(StreamContextKey{"second", StreamPosition{0, "head"}},
                  make_context(*dictionaries, dictionary.id, settings));
    EXPECT_EQ(cache.size(), 2U);
    cache.clear();
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);

    EXPECT_FALSE(cache.take(StreamContextKey{"first", StreamPosition{0, "head"}}).has_value());
    EXPECT_EQ(cache.miss_count(), 1U);
}

TEST(RecordV3ContextCache, AContextLargerThanTheBudgetIsNotRetained) {
    const TestDictionary dictionary = trained(41509);
    const auto           dictionaries = shared_set(dictionary);

    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const std::uint64_t memory = make_context(*dictionaries, dictionary.id, settings).memory_bytes();
    ASSERT_GT(memory, 1ULL);
    ContextCache cache(dictionaries, memory - 1);

    const StreamContextKey key{"stream", StreamPosition{0, "head"}};
    cache.promote(key, make_context(*dictionaries, dictionary.id, settings));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.eviction_count(), 1U);
    EXPECT_FALSE(cache.take(key).has_value());
    EXPECT_EQ(cache.miss_count(), 1U);
}

TEST(RecordV3ContextCache, TheBudgetIsTheConfiguredBudget) {
    const auto   dictionaries = shared_set(trained(41512));
    ContextCache cache(dictionaries, 12345);
    EXPECT_EQ(cache.budget_bytes(), 12345U);
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.hit_count(), 0U);
    EXPECT_EQ(cache.miss_count(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);
}

TEST(RecordV3ContextCache, ConcurrentTakeOutGivesTheContextToOneCaller) {
    const TestDictionary dictionary = trained(41510);
    const auto           dictionaries = shared_set(dictionary);

    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const std::uint64_t memory = make_context(*dictionaries, dictionary.id, settings).memory_bytes();
    ContextCache        cache(dictionaries, memory * 2);

    const StreamContextKey key{"stream", StreamPosition{0, "head"}};
    cache.promote(key, make_context(*dictionaries, dictionary.id, settings));

    std::atomic<int>         hits{0};
    std::atomic<int>         misses{0};
    std::vector<std::thread> threads;
    threads.reserve(8);
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&] {
            if (cache.take(key).has_value()) {
                ++hits;
            } else {
                ++misses;
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }

    EXPECT_EQ(hits.load(), 1);
    EXPECT_EQ(misses.load(), 7);
    EXPECT_EQ(cache.hit_count(), 1U);
    EXPECT_EQ(cache.miss_count(), 7U);
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
}

TEST(RecordV3ContextCache, ConcurrentPromoteHoldsEveryContext) {
    const TestDictionary dictionary = trained(41511);
    const auto           dictionaries = shared_set(dictionary);

    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const std::uint64_t memory = make_context(*dictionaries, dictionary.id, settings).memory_bytes();
    const std::uint64_t count  = 8;
    ContextCache        cache(dictionaries, memory * count);

    std::vector<std::thread> threads;
    threads.reserve(count);
    for (std::uint64_t i = 0; i < count; ++i) {
        threads.emplace_back([&, i] {
            cache.promote(StreamContextKey{"stream-" + std::to_string(i), StreamPosition{i, "head"}},
                          make_context(*dictionaries, dictionary.id, settings));
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }

    EXPECT_EQ(cache.size(), count);
    EXPECT_EQ(cache.bytes(), memory * count);
    EXPECT_EQ(cache.eviction_count(), 0U);
    for (std::uint64_t i = 0; i < count; ++i) {
        EXPECT_TRUE(cache
                        .take(StreamContextKey{"stream-" + std::to_string(i), StreamPosition{i, "head"}})
                        .has_value());
    }
    EXPECT_EQ(cache.hit_count(), count);
    EXPECT_EQ(cache.miss_count(), 0U);
}

TEST(RecordV3Writer, WritesAFrameThroughTheCacheAndPromotesEachSegment) {
    WriterFixture fixture(41601);
    ContextCache  cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    std::vector<std::string> loaded;
    std::size_t              calls = 0;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(first.index_in_frame(), 0ULL);
    EXPECT_TRUE(first.has_next_position());
    const SegmentHeader first_header = decode_segment_header(first.segment().header);
    EXPECT_EQ(first_header.profile_id, 0ULL);
    EXPECT_EQ(first_header.index_in_frame, 0ULL);
    EXPECT_EQ(first_header.body_length, bodies[0].size());
    EXPECT_EQ(first.segment().body, held.stored[0]);
    EXPECT_EQ(cache.size(), 0U);
    first.promote(committed_position(first));
    EXPECT_EQ(cache.size(), 1U);
    first.promote(committed_position(first));
    EXPECT_EQ(cache.size(), 1U);
    first.drop();
    EXPECT_EQ(cache.size(), 1U);

    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(second.index_in_frame(), 1ULL);
    EXPECT_TRUE(second.has_next_position());
    EXPECT_EQ(second.segment().body, held.stored[1]);
    second.promote(committed_position(second));
    EXPECT_EQ(cache.size(), 1U);

    loaded = std::vector<std::string>{bodies[0], bodies[1]};
    StreamWriteHandle third = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::uint64_t{1}, std::uint64_t{1},
                                                     std::uint64_t{0}, 0, load,
                                                     streamed_entries(2));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(third.index_in_frame(), 2ULL);
    EXPECT_FALSE(third.has_next_position());
    EXPECT_EQ(third.segment().body, held.stored[2]);
    third.drop();
    EXPECT_EQ(cache.size(), 0U);

    EXPECT_EQ(cache.hit_count(), 2U);
    EXPECT_EQ(cache.miss_count(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);

    const std::vector<Segment> segments{first.segment(), second.segment(), third.segment()};
    for (std::uint64_t target = 0; target < fixture.settings.restart_frame_k; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment decoded =
            decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules);
        EXPECT_EQ(decoded.header.index_in_frame, target);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }
}

TEST(RecordV3Writer, AWriterMissRefeedsTheCommittedBodies) {
    WriterFixture fixture(41602);
    ContextCache  cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    std::vector<std::string> loaded{bodies[0], bodies[1]};
    std::size_t              calls = 0;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };
    StreamWriteHandle third = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::uint64_t{1}, std::uint64_t{1},
                                                     std::uint64_t{0}, 0, load,
                                                     streamed_entries(2));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(third.index_in_frame(), 2ULL);
    EXPECT_EQ(third.segment().body, held.stored[2]);
    EXPECT_FALSE(third.has_next_position());
    EXPECT_EQ(cache.hit_count(), 0U);
    EXPECT_EQ(cache.miss_count(), 1U);
    third.drop();

    loaded = std::vector<std::string>{};
    calls  = 0;
    StreamWriteHandle fresh = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(fresh.index_in_frame(), 0ULL);
    EXPECT_EQ(fresh.segment().body, held.stored[0]);
    EXPECT_EQ(cache.miss_count(), 1U);
    fresh.promote(committed_position(fresh));
    EXPECT_EQ(cache.size(), 1U);
}

TEST(RecordV3Writer, StartsANewFrameAfterAFullCommitOrder) {
    WriterFixture fixture(41603);
    ContextCache  cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    std::size_t calls = 0;
    const auto load = [&calls]() {
        ++calls;
        return std::vector<std::string>{};
    };

    StreamWriteHandle next = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                    "head", std::uint64_t{2}, std::uint64_t{2},
                                                    std::uint64_t{0}, 0, load,
                                                    streamed_entries(0));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(next.index_in_frame(), 0ULL);
    EXPECT_TRUE(next.has_next_position());

    const std::vector<std::string> first_body{raw_body_of(streamed_entries(0), rules)};
    const CompressedFrame fresh =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, first_body);
    EXPECT_EQ(next.segment().body, fresh.stored[0]);
    EXPECT_EQ(cache.miss_count(), 0U);
    next.promote(committed_position(next));
    EXPECT_EQ(cache.size(), 1U);
}

TEST(RecordV3Writer, TheHandleDropsTheContextWithoutCachingIt) {
    WriterFixture fixture(41604);
    ContextCache  cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 2);
    const CompressedFrame          held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);
    std::vector<std::string>       loaded;
    std::size_t                    calls = 0;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(first.segment().body, held.stored[0]);
    first.drop();
    EXPECT_EQ(cache.size(), 0U);
    first.drop();
    first.promote(committed_position(first));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);

    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(second.index_in_frame(), 1ULL);
    EXPECT_EQ(second.segment().body, held.stored[1]);
    EXPECT_EQ(cache.hit_count(), 0U);
    EXPECT_EQ(cache.miss_count(), 1U);
    second.promote(committed_position(second));
    EXPECT_EQ(cache.size(), 1U);
    second.promote(committed_position(second));
    EXPECT_EQ(cache.size(), 1U);
    EXPECT_EQ(cache.miss_count(), 1U);
}

TEST(RecordV3Writer, TheHandleOfAnEndedFrameKeepsNothingWhenPromoted) {
    WriterFixture fixture(41605);
    ContextCache  cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    std::vector<std::string> loaded{bodies[0], bodies[1]};
    std::size_t              calls = 0;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };
    StreamWriteHandle third = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::uint64_t{1}, std::uint64_t{1},
                                                     std::uint64_t{0}, 0, load,
                                                     streamed_entries(2));
    EXPECT_EQ(third.index_in_frame(), 2ULL);
    EXPECT_FALSE(third.has_next_position());
    EXPECT_EQ(third.segment().body, held.stored[2]);
    EXPECT_NO_THROW(third.promote(committed_position(third)));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);
    third.drop();
    EXPECT_EQ(cache.size(), 0U);
}

TEST(RecordV3Writer, ACachedContextWithAnotherLevelIsDestroyedAndTheWriteRefeeds) {
    WriterFixture fixture(41606);
    ContextCache  cache(fixture.dictionaries, fixture.memory * 8);

    const std::vector<std::string> bodies = frame_bodies(fixture.rules, 2);
    const CodecSettings other{fixture.settings.level - 1, fixture.settings.window_log,
                              fixture.settings.restart_frame_k};
    FrameCompressor cached = make_context(*fixture.dictionaries, fixture.dictionary.id, other);
    (void)cached.append(0, bodies[0]);
    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}}, std::move(cached));
    ASSERT_EQ(cache.size(), 1U);

    expect_cached_context_is_replaced_by_a_refeed(fixture, cache);
}

TEST(RecordV3Writer, ACachedContextWithAnotherDictionaryIsDestroyedAndTheWriteRefeeds) {
    WriterFixture fixture(41607);
    ContextCache  cache(fixture.dictionaries, fixture.memory * 8);

    const TestDictionary other = trained(41608);
    add(*fixture.dictionaries, other);
    const std::vector<std::string> bodies = frame_bodies(fixture.rules, 2);
    FrameCompressor cached = make_context(*fixture.dictionaries, other.id, fixture.settings);
    (void)cached.append(0, bodies[0]);
    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}}, std::move(cached));
    ASSERT_EQ(cache.size(), 1U);

    expect_cached_context_is_replaced_by_a_refeed(fixture, cache);
}

TEST(RecordV3Writer, ACachedContextAtAnotherFramePositionIsDestroyedAndTheWriteRefeeds) {
    WriterFixture fixture(41613);
    ContextCache  cache(fixture.dictionaries, fixture.memory * 8);

    const std::vector<std::string> bodies = frame_bodies(fixture.rules, 2);
    FrameCompressor cached = make_context(*fixture.dictionaries, fixture.dictionary.id, fixture.settings);
    (void)cached.append(0, bodies[0]);
    (void)cached.append(1, bodies[1]);
    ASSERT_FALSE(cached.ended());
    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}}, std::move(cached));
    ASSERT_EQ(cache.size(), 1U);

    expect_cached_context_is_replaced_by_a_refeed(fixture, cache);
}

TEST(RecordV3Writer, ACachedContextThatEndedItsFrameIsNotUsed) {
    WriterFixture fixture(41609);
    ContextCache  cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    FrameCompressor ended = make_context(*fixture.dictionaries, fixture.dictionary.id, fixture.settings);
    for (std::uint64_t index = 0; index < fixture.settings.restart_frame_k; ++index) {
        (void)ended.append(index, bodies[index]);
    }
    ASSERT_TRUE(ended.ended());
    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}}, std::move(ended));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);

    std::vector<std::string> loaded{bodies[0]};
    std::size_t              calls = 0;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(second.index_in_frame(), 1ULL);
    EXPECT_EQ(second.segment().body, held.stored[1]);
    EXPECT_EQ(cache.hit_count(), 0U);
    EXPECT_EQ(cache.miss_count(), 1U);
}

TEST(RecordV3Writer, TheWriterRefusesAProfileItCannotUse) {
    WriterFixture fixture(41610);
    ContextCache  cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;
    ASSERT_EQ(fixture.table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 4ULL}, rules), 1ULL);

    const auto load = [] { return std::vector<std::string>{}; };
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, fixture.table, rules, "stream", "head",
                                         std::nullopt, std::nullopt, std::nullopt, 1, load, streamed_entries(0));
        },
        RecordV3ErrorCode::CodecUnavailable);
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, fixture.table, rules, "stream", "head",
                                         std::nullopt, std::nullopt, std::nullopt, 2, load, streamed_entries(0));
        },
        RecordV3ErrorCode::UnknownProfile);

    // The window comes from the profile: a profile whose window the library does not accept is refused.
    const ZSTD_bounds window_bounds = ZSTD_cParam_getBounds(ZSTD_c_windowLog);
    ASSERT_FALSE(ZSTD_isError(window_bounds.error));
    const std::uint64_t outside_window = static_cast<std::uint64_t>(window_bounds.upperBound) + 1;
    ASSERT_EQ(fixture.table.intern(
                  streamed_profile_of(fixture.dictionary.id, outside_window,
                                      fixture.settings.level, fixture.settings.restart_frame_k),
                  rules),
              2ULL);
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, fixture.table, rules, "stream", "head",
                                         std::nullopt, std::nullopt, std::nullopt, 2, load, streamed_entries(0));
        },
        RecordV3ErrorCode::BadProfile);

    // K comes from the profile: interning a K of 0 is refused, and so is writing under a stored profile that has one.
    CodecProfile zero_k = fixture.table.at(0);
    zero_k.restart_frame_k = 0;
    expect_refusal([&] { (void)fixture.table.intern(zero_k, rules); }, RecordV3ErrorCode::BadProfile);
    const CodecProfileTable restored = CodecProfileTable::restore({zero_k}, rules);
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, restored, rules, "stream", "head", std::nullopt, std::nullopt,
                                         std::nullopt, 0, load, streamed_entries(0));
        },
        RecordV3ErrorCode::BadProfile);
    EXPECT_EQ(cache.size(), 0U);
}

TEST(RecordV3Writer, RefusesAnIncompleteOrOutOfRangeCommittedPosition) {
    WriterFixture fixture(41611);
    ContextCache  cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const auto load = [] { return std::vector<std::string>{}; };
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, fixture.table, rules, "stream", "head",
                                         std::uint64_t{0}, std::nullopt,
                                         std::uint64_t{0}, 0, load, streamed_entries(1));
        },
        RecordV3ErrorCode::FrameBroken);
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, fixture.table, rules, "stream", "head",
                                         std::nullopt, std::uint64_t{0},
                                         std::uint64_t{0}, 0, load, streamed_entries(1));
        },
        RecordV3ErrorCode::FrameBroken);
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, fixture.table, rules, "stream", "head",
                                         std::uint64_t{0}, std::uint64_t{0}, std::nullopt, 0, load,
                                         streamed_entries(1));
        },
        RecordV3ErrorCode::FrameBroken);
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, fixture.table, rules, "stream", "head",
                                         std::nullopt, std::nullopt, std::uint64_t{0}, 0, load,
                                         streamed_entries(1));
        },
        RecordV3ErrorCode::FrameBroken);
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, fixture.table, rules, "stream", "head",
                                         std::uint64_t{0}, fixture.settings.restart_frame_k, std::uint64_t{0},
                                         0, load, streamed_entries(1));
        },
        RecordV3ErrorCode::FrameBroken);
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, fixture.table, rules, "stream", "head",
                                         std::numeric_limits<std::uint64_t>::max(), std::uint64_t{0},
                                         std::uint64_t{0}, 0, load,
                                         streamed_entries(1));
        },
        RecordV3ErrorCode::FrameBroken);
    EXPECT_EQ(cache.size(), 0U);
}

TEST(RecordV3Writer, RefusesCommittedBodiesThatDoNotFillTheStatedPosition) {
    WriterFixture fixture(41612);
    ContextCache  cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);

    std::vector<std::string> too_few{bodies[0]};
    std::size_t              calls = 0;
    const auto load_few = [&calls, &too_few]() {
        ++calls;
        return too_few;
    };
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, fixture.table, rules, "stream", "head",
                                         std::uint64_t{1}, std::uint64_t{1}, std::uint64_t{0}, 0, load_few,
                                         streamed_entries(2));
        },
        RecordV3ErrorCode::FrameBroken);
    EXPECT_EQ(calls, 1U);

    std::vector<std::string> too_many{bodies[0], bodies[1], bodies[2]};
    calls = 0;
    const auto load_many = [&calls, &too_many]() {
        ++calls;
        return too_many;
    };
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, fixture.table, rules, "stream", "head",
                                         std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{0}, 0, load_many,
                                         streamed_entries(1));
        },
        RecordV3ErrorCode::FrameBroken);
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(cache.size(), 0U);
}

TEST(RecordV3Codec, ReadsAFrameWrittenAtTheLargestWindowTheSettingsAccept) {
    const TestDictionary dictionary = trained(41320);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);

    const ZSTD_bounds compression_window = ZSTD_cParam_getBounds(ZSTD_c_windowLog);
    ASSERT_FALSE(ZSTD_isError(compression_window.error));
    const ZSTD_bounds decoder_window = ZSTD_dParam_getBounds(ZSTD_d_windowLogMax);
    ASSERT_FALSE(ZSTD_isError(decoder_window.error));
    for (int bound : {compression_window.upperBound, decoder_window.upperBound}) {
        ASSERT_GE(bound, compression_window.lowerBound);
    }
    const std::uint64_t window =
        static_cast<std::uint64_t>(std::min(compression_window.upperBound, decoder_window.upperBound));

    const std::vector<std::string> bodies   = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);
    const CodecSettings            settings{3, window, 3};
    neograph::program::detail::record_v3::validate_codec_settings(settings);

    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);
    ASSERT_EQ(frame.stored.size(), bodies.size());
    EXPECT_TRUE(frame.ended);

    for (std::size_t target = 0; target < bodies.size(); ++target) {
        const std::vector<std::string> expected(bodies.begin(), bodies.begin() + target + 1);
        const std::vector<std::string> restored =
            read_segments(dictionaries, dictionary.id, settings, max_body, frame.stored, frame.lengths,
                          target + 1, target);
        EXPECT_EQ(restored, expected);
    }
}

TEST(RecordV3Codec, RefusesAFrameThatEndsBeforeTheLastSuppliedSegment) {
    const TestDictionary dictionary = trained(41321);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies   = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);
    const std::uint64_t            window   = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings            one{3, window, 1};
    const CodecSettings            two{3, window, 2};

    FrameCompressor   first(dictionaries, dictionary.id, one);
    const std::string stored0 = first.append(0, bodies[0]);
    FrameCompressor   second(dictionaries, dictionary.id, one);
    const std::string stored1 = second.append(0, bodies[1]);
    ASSERT_TRUE(first.ended());
    ASSERT_TRUE(second.ended());

    std::vector<std::string>   stored{stored0, stored1};
    std::vector<std::uint64_t> lengths{bodies[0].size(), bodies[1].size()};
    expect_refusal(
        [&] { (void)read_segments(dictionaries, dictionary.id, two, max_body, stored, lengths, 2, 1); },
        RecordV3ErrorCode::FrameBroken);
}

TEST(RecordV3Codec, RefusesATargetSegmentThatHoldsTwoFrames) {
    const TestDictionary dictionary = trained(41322);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies = three_bodies();
    const std::uint64_t            window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings            one{3, window, 1};
    const CodecSettings            two{3, window, 2};

    FrameCompressor   first(dictionaries, dictionary.id, one);
    const std::string stored0 = first.append(0, bodies[0]);
    FrameCompressor   second(dictionaries, dictionary.id, one);
    const std::string stored1 = second.append(0, bodies[1]);

    std::vector<std::string>   stored{stored0 + stored1};
    std::vector<std::uint64_t> lengths{bodies[0].size() + bodies[1].size()};
    const std::uint64_t        max_body = largest_length(bodies);
    expect_refusal(
        [&] { (void)read_segments(dictionaries, dictionary.id, two, max_body, stored, lengths, 1, 0); },
        RecordV3ErrorCode::FrameBroken);
}

TEST(RecordV3Codec, ReadsAnEmptyBodyAtTheFrameStartAtEveryTarget) {
    const TestDictionary dictionary = trained(41323);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};

    std::vector<std::string> bodies;
    bodies.push_back(std::string{});
    for (std::uint64_t index = 1; index < settings.restart_frame_k; ++index) {
        bodies.push_back(raw_body_of(streamed_entries(index), rules));
    }
    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);
    ASSERT_TRUE(frame.stored[0].empty());
    const std::uint64_t max_body = largest_length(bodies);

    for (std::size_t target = 0; target < bodies.size(); ++target) {
        const std::vector<std::string> expected(bodies.begin(), bodies.begin() + target + 1);
        const std::vector<std::string> restored =
            read_segments(dictionaries, dictionary.id, settings, max_body, frame.stored, frame.lengths,
                          target + 1, target);
        EXPECT_EQ(restored, expected);
    }
}

TEST(RecordV3Codec, ReadsAFrameWhoseBodiesAreAllEmptyAtEveryTarget) {
    const TestDictionary dictionary = trained(41324);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::uint64_t window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings settings{3, window, 3};

    const std::vector<std::string> bodies(static_cast<std::size_t>(settings.restart_frame_k), std::string{});
    const CompressedFrame          frame = compress_frame(dictionaries, dictionary.id, settings, bodies);
    for (std::uint64_t index = 0; index + 1 < settings.restart_frame_k; ++index) {
        EXPECT_TRUE(frame.stored[static_cast<std::size_t>(index)].empty());
    }

    for (std::size_t target = 0; target < bodies.size(); ++target) {
        const std::vector<std::string> expected(static_cast<std::size_t>(target) + 1, std::string{});
        const std::vector<std::string> restored =
            read_segments(dictionaries, dictionary.id, settings, 0, frame.stored, frame.lengths, target + 1,
                          target);
        EXPECT_EQ(restored, expected);
    }
}

TEST(RecordV3Codec, ReadsEmptyBodiesInTheMiddleAtEveryTarget) {
    const TestDictionary dictionary = trained(41325);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const std::uint64_t  empty_run = 15;
    const std::uint64_t  frame_segments = empty_run + 2;
    const CodecSettings  settings{3, window, frame_segments};

    std::vector<std::string> bodies;
    bodies.push_back(raw_body_of(streamed_entries(0), rules));
    for (std::uint64_t index = 0; index < empty_run; ++index) {
        bodies.push_back(std::string{});
    }
    bodies.push_back(raw_body_of(streamed_entries(empty_run + 1), rules));
    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);
    ASSERT_EQ(bodies.size(), settings.restart_frame_k);
    ASSERT_TRUE(frame.ended);
    for (std::uint64_t index = 1; index <= empty_run; ++index) {
        EXPECT_TRUE(frame.stored[static_cast<std::size_t>(index)].empty());
    }
    const std::uint64_t max_body = largest_length(bodies);

    for (std::size_t target = 0; target < bodies.size(); ++target) {
        const std::vector<std::string> expected(bodies.begin(), bodies.begin() + target + 1);
        const std::vector<std::string> restored =
            read_segments(dictionaries, dictionary.id, settings, max_body, frame.stored, frame.lengths,
                          target + 1, target);
        EXPECT_EQ(restored, expected);
    }
}

TEST(RecordV3Codec, ReadsAnEmptyBodyAtTheLastPositionAtEveryTarget) {
    const TestDictionary dictionary = trained(41326);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};

    std::vector<std::string> bodies;
    bodies.push_back(raw_body_of(streamed_entries(0), rules));
    bodies.push_back(raw_body_of(streamed_entries(1), rules));
    bodies.push_back(std::string{});
    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);
    ASSERT_TRUE(frame.ended);
    const std::uint64_t max_body = largest_length(bodies);

    for (std::size_t target = 0; target < bodies.size(); ++target) {
        const std::vector<std::string> expected(bodies.begin(), bodies.begin() + target + 1);
        const std::vector<std::string> restored =
            read_segments(dictionaries, dictionary.id, settings, max_body, frame.stored, frame.lengths,
                          target + 1, target);
        EXPECT_EQ(restored, expected);
    }
}

TEST(RecordV3Codec, RefusesAFrameWithAnEarlierPositionMissing) {
    const TestDictionary dictionary = trained(41327);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies   = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);
    const std::uint64_t            window   = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings            settings{3, window, 3};
    const CompressedFrame          frame = compress_frame(dictionaries, dictionary.id, settings, bodies);
    ASSERT_EQ(frame.stored.size(), 3U);

    const std::vector<FrameSegmentBytes> given{
        FrameSegmentBytes{frame.lengths[0], frame.stored[0], 0},
        FrameSegmentBytes{frame.lengths[2], frame.stored[2], 2},
    };
    expect_refusal(
        [&] {
            (void)read_frame(dictionaries, streamed_profile(dictionary.id, settings.window_log), max_body, given,
                             1);
        },
        RecordV3ErrorCode::FrameBroken);
}

TEST(RecordV3Container, RefusesAFrameWhoseEarlierHeaderNamesAnotherProfile) {
    const TestDictionary dictionary = trained(41420);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);

    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};
    CodecProfileTable    table;
    ASSERT_EQ(table.intern(streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k), rules),
              0ULL);
    ASSERT_EQ(table.intern(streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k, 2),
                           streamed_rules_writing(2)),
              1ULL);

    FrameCompressor      frame(dictionaries, dictionary.id, settings);
    std::vector<Segment> segments;
    for (std::uint64_t index = 0; index < settings.restart_frame_k; ++index) {
        segments.push_back(encode_streamed_segment(frame, 0, index, streamed_entries(index), table, rules));
    }

    const auto rewrite_first = [&](std::uint64_t profile_id) {
        std::vector<Segment> rewritten{segments[0], segments[1]};
        const SegmentHeader  header = decode_segment_header(rewritten[0].header);
        rewritten[0].header = encode_segment_header(
            SegmentHeader{profile_id, header.index_in_frame, header.entry_count, header.body_length});
        return rewritten;
    };

    const std::vector<Segment> other_profile = rewrite_first(1);
    expect_refusal(
        [&] {
            (void)decode_streamed_segment(dictionaries, std::span<const Segment>(other_profile.data(), 2), 1,
                                          table, rules);
        },
        RecordV3ErrorCode::BadProfile);

    const std::vector<Segment> unknown_profile = rewrite_first(table.profiles().size());
    expect_refusal(
        [&] {
            (void)decode_streamed_segment(dictionaries, std::span<const Segment>(unknown_profile.data(), 2), 1,
                                          table, rules);
        },
        RecordV3ErrorCode::BadProfile);
}

TEST(RecordV3Writer, ADroppedHandleLeavesTheNextWriteToRefeedTheCommittedBodies) {
    WriterFixture   fixture(41701);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    std::size_t              calls = 0;
    std::vector<std::string> loaded;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(first.segment().body, held.stored[0]);
    first.promote(committed_position(first));
    EXPECT_EQ(cache.size(), 1U);

    calls = 0;
    StreamWriteHandle voided = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(7));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(cache.hit_count(), 1U);
    voided.drop();
    EXPECT_EQ(cache.size(), 0U);

    calls  = 0;
    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(second.segment().body, held.stored[1]);
    second.promote(committed_position(second));

    calls  = 0;
    loaded = std::vector<std::string>{bodies[0], bodies[1]};
    StreamWriteHandle third = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::uint64_t{1}, std::uint64_t{1},
                                                     std::uint64_t{0}, 0, load,
                                                     streamed_entries(2));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(third.segment().body, held.stored[2]);
    EXPECT_FALSE(third.has_next_position());
    third.drop();

    const std::vector<Segment> segments{first.segment(), second.segment(), third.segment()};
    for (std::uint64_t target = 0; target < fixture.settings.restart_frame_k; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment decoded =
            decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }
}

TEST(RecordV3Writer, AHandleDestroyedUnresolvedLeavesTheStreamUncached) {
    WriterFixture   fixture(41702);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    std::size_t              calls = 0;
    std::vector<std::string> loaded;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(first.segment().body, held.stored[0]);
    first.promote(committed_position(first));
    EXPECT_EQ(cache.size(), 1U);

    {
        calls = 0;
        StreamWriteHandle unresolved = write_streamed_segment(cache, fixture.table, rules,
                                                             "stream", "head", std::uint64_t{0}, std::uint64_t{0},
                                                              std::uint64_t{0},
                                                             0, load, streamed_entries(7));
        EXPECT_EQ(calls, 0U);
        EXPECT_EQ(cache.size(), 0U);
        EXPECT_NE(unresolved.segment().body, held.stored[1]);
    }
    EXPECT_EQ(cache.size(), 0U);

    calls  = 0;
    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(second.segment().body, held.stored[1]);
    second.promote(committed_position(second));

    calls  = 0;
    loaded = std::vector<std::string>{bodies[0], bodies[1]};
    StreamWriteHandle third = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::uint64_t{1}, std::uint64_t{1},
                                                     std::uint64_t{0}, 0, load,
                                                     streamed_entries(2));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(third.segment().body, held.stored[2]);
    third.drop();

    const std::vector<Segment> segments{first.segment(), second.segment(), third.segment()};
    for (std::uint64_t target = 0; target < fixture.settings.restart_frame_k; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment decoded =
            decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }
}

TEST(RecordV3Writer, TwoStreamsInOneBatchCommitOneAndRefuseTheOther) {
    WriterFixture   fixture(41703);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    std::size_t              calls = 0;
    std::vector<std::string> loaded;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle a0 = write_streamed_segment(cache, fixture.table, rules, "a", "head",
                                                  std::nullopt, std::nullopt,
                                                  std::nullopt, 0, load, streamed_entries(0));
    StreamWriteHandle b0 = write_streamed_segment(cache, fixture.table, rules, "b", "head",
                                                  std::nullopt, std::nullopt,
                                                  std::nullopt, 0, load, streamed_entries(0));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(a0.segment().body, held.stored[0]);
    EXPECT_EQ(b0.segment().body, held.stored[0]);
    a0.promote(committed_position(a0));
    b0.promote(committed_position(b0));
    EXPECT_EQ(cache.size(), 2U);

    calls = 0;
    StreamWriteHandle a1 = write_streamed_segment(cache, fixture.table, rules, "a", "head",
                                                  std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{0}, 0, load,
                                                  streamed_entries(1));
    StreamWriteHandle b1 = write_streamed_segment(cache, fixture.table, rules, "b", "head",
                                                  std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{0}, 0, load,
                                                  streamed_entries(1));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(a1.segment().body, held.stored[1]);
    EXPECT_EQ(b1.segment().body, held.stored[1]);
    a1.promote(committed_position(a1));
    b1.drop();
    EXPECT_EQ(cache.size(), 1U);
    EXPECT_EQ(cache.hit_count(), 2U);

    calls  = 0;
    loaded = std::vector<std::string>{bodies[0], bodies[1]};
    StreamWriteHandle a2 = write_streamed_segment(cache, fixture.table, rules, "a", "head",
                                                  std::uint64_t{1}, std::uint64_t{1}, std::uint64_t{0}, 0, load,
                                                  streamed_entries(2));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(a2.segment().body, held.stored[2]);
    a2.drop();

    calls  = 0;
    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle b1_retry = write_streamed_segment(cache, fixture.table, rules, "b",
                                                        "head", std::uint64_t{0}, std::uint64_t{0},
                                                        std::uint64_t{0}, 0, load,
                                                        streamed_entries(1));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(b1_retry.segment().body, held.stored[1]);
    b1_retry.promote(committed_position(b1_retry));
    EXPECT_EQ(cache.miss_count(), 1U);

    const std::vector<Segment> a_segments{a0.segment(), a1.segment(), a2.segment()};
    for (std::uint64_t target = 0; target < fixture.settings.restart_frame_k; ++target) {
        const std::span<const Segment> prefix(a_segments.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment decoded =
            decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }
    const std::vector<Segment> b_segments{b0.segment(), b1_retry.segment()};
    for (std::uint64_t target = 0; target < 2; ++target) {
        const std::span<const Segment> prefix(b_segments.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment decoded =
            decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }
}

TEST(RecordV3Writer, TwoWritersWithSeparateCachesAlternatingOnOneStream) {
    WriterFixture   fixture(41704);
    ContextCache          first_cache(fixture.dictionaries, fixture.memory * 8);
    ContextCache          second_cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const std::vector<std::string> next_bodies{raw_body_of(streamed_entries(3), rules),
                                               raw_body_of(streamed_entries(4), rules)};
    const CompressedFrame          held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);
    const CompressedFrame next_held = compress_frame(*fixture.dictionaries, fixture.dictionary.id,
                                                     fixture.settings, next_bodies);

    std::size_t              calls = 0;
    std::vector<std::string> loaded;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle a0 = write_streamed_segment(first_cache, fixture.table, rules, "stream",
                                                  "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                  streamed_entries(0));
    EXPECT_EQ(a0.segment().body, held.stored[0]);
    a0.promote(committed_position(a0));
    EXPECT_EQ(first_cache.size(), 1U);

    calls  = 0;
    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle b1 = write_streamed_segment(second_cache, fixture.table, rules, "stream",
                                                  "head", std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{0}, 0, load,
                                                  streamed_entries(1));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(second_cache.miss_count(), 1U);
    EXPECT_EQ(b1.segment().body, held.stored[1]);
    b1.promote(committed_position(b1));

    calls  = 0;
    loaded = std::vector<std::string>{bodies[0], bodies[1]};
    StreamWriteHandle a2 = write_streamed_segment(first_cache, fixture.table, rules, "stream",
                                                  "head", std::uint64_t{1}, std::uint64_t{1}, std::uint64_t{0}, 0, load,
                                                  streamed_entries(2));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(first_cache.miss_count(), 1U);
    EXPECT_EQ(first_cache.size(), 0U);
    EXPECT_EQ(a2.segment().body, held.stored[2]);
    a2.drop();

    calls = 0;
    StreamWriteHandle b3 = write_streamed_segment(second_cache, fixture.table, rules, "stream",
                                                  "head", std::uint64_t{2}, std::uint64_t{2}, std::uint64_t{0}, 0, load,
                                                  streamed_entries(3));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(b3.index_in_frame(), 0U);
    EXPECT_EQ(b3.segment().body, next_held.stored[0]);
    b3.promote(committed_position(b3));

    calls  = 0;
    loaded = std::vector<std::string>{next_bodies[0]};
    StreamWriteHandle a4 = write_streamed_segment(first_cache, fixture.table, rules, "stream",
                                                  "head", std::uint64_t{3}, std::uint64_t{0}, std::uint64_t{0}, 0, load,
                                                  streamed_entries(4));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(first_cache.miss_count(), 2U);
    EXPECT_EQ(a4.index_in_frame(), 1U);
    EXPECT_EQ(a4.segment().body, next_held.stored[1]);
    a4.promote(committed_position(a4));

    const std::vector<Segment> first_frame{a0.segment(), b1.segment(), a2.segment()};
    for (std::uint64_t target = 0; target < fixture.settings.restart_frame_k; ++target) {
        const std::span<const Segment> prefix(first_frame.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment decoded =
            decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }
    const std::vector<Segment> second_frame{b3.segment(), a4.segment()};
    for (std::uint64_t target = 0; target < 2; ++target) {
        const std::span<const Segment> prefix(second_frame.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment decoded =
            decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules);
        EXPECT_EQ(decoded.entries, streamed_entries(3 + target));
    }
}

TEST(RecordV3Writer, ABudgetOfOneContextEvictsBetweenTwoStreamsWithoutChangingBytes) {
    WriterFixture   fixture(41705);
    ContextCache          cache(fixture.dictionaries, fixture.memory);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    std::vector<Segment> a_segments;
    std::vector<Segment> b_segments;
    std::size_t          promotes = 0;
    for (std::uint64_t index = 0; index < fixture.settings.restart_frame_k; ++index) {
        for (const std::string key : {std::string("a"), std::string("b")}) {
            std::size_t              calls = 0;
            std::vector<std::string> loaded(bodies.begin(),
                                            bodies.begin() + static_cast<std::ptrdiff_t>(index));
            const auto load = [&calls, &loaded]() {
                ++calls;
                return loaded;
            };
            const std::optional<std::uint64_t> committed =
                index == 0 ? std::nullopt : std::optional<std::uint64_t>{index - 1};
            const std::optional<std::uint64_t> committed_profile =
                index == 0 ? std::nullopt : std::optional<std::uint64_t>{0};
            StreamWriteHandle handle = write_streamed_segment(cache, fixture.table, rules,
                                                              key, "head", committed, committed,
                                                              committed_profile, 0, load,
                                                              streamed_entries(index));
            if (index == 0) {
                EXPECT_EQ(calls, 0U);
            }
            if (index == 1) {
                EXPECT_EQ(calls, 1U);
            }
            EXPECT_EQ(handle.segment().body, held.stored[index]);
            (key == "a" ? a_segments : b_segments).push_back(handle.segment());
            if (handle.has_next_position()) {
                handle.promote(committed_position(handle));
                ++promotes;
                EXPECT_LE(cache.size(), 1U);
                EXPECT_LE(cache.bytes(), cache.budget_bytes());
            } else {
                handle.drop();
            }
        }
    }
    EXPECT_EQ(cache.hit_count(), 1U);
    EXPECT_EQ(cache.miss_count(), 3U);
    EXPECT_EQ(cache.eviction_count(), promotes - 1);

    for (std::uint64_t target = 0; target < fixture.settings.restart_frame_k; ++target) {
        const std::span<const Segment> a_prefix(a_segments.data(), static_cast<std::size_t>(target) + 1);
        EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, a_prefix, target, fixture.table, rules).entries,
                  streamed_entries(target));
        const std::span<const Segment> b_prefix(b_segments.data(), static_cast<std::size_t>(target) + 1);
        EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, b_prefix, target, fixture.table, rules).entries,
                  streamed_entries(target));
    }
}

TEST(RecordV3Writer, AZeroBudgetHoldsNothingAndEveryWriteRefeeds) {
    WriterFixture   fixture(41706);
    ContextCache          cache(fixture.dictionaries, 0);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    std::size_t              calls = 0;
    std::vector<std::string> loaded;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    std::vector<Segment> segments;
    for (std::uint64_t index = 0; index < fixture.settings.restart_frame_k; ++index) {
        calls  = 0;
        loaded = std::vector<std::string>(bodies.begin(), bodies.begin() + static_cast<std::ptrdiff_t>(index));
        const std::optional<std::uint64_t> committed =
            index == 0 ? std::nullopt : std::optional<std::uint64_t>{index - 1};
        const std::optional<std::uint64_t> committed_profile =
            index == 0 ? std::nullopt : std::optional<std::uint64_t>{0};
        StreamWriteHandle handle = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                          "head", committed, committed, committed_profile, 0, load,
                                                          streamed_entries(index));
        EXPECT_EQ(calls, index == 0 ? 0U : 1U);
        EXPECT_EQ(handle.segment().body, held.stored[index]);
        segments.push_back(handle.segment());
        if (handle.has_next_position()) {
            handle.promote(committed_position(handle));
            EXPECT_EQ(cache.size(), 0U);
            EXPECT_EQ(cache.bytes(), 0U);
        } else {
            handle.drop();
        }
    }
    EXPECT_EQ(cache.hit_count(), 0U);
    EXPECT_EQ(cache.miss_count(), 2U);

    for (std::uint64_t target = 0; target < fixture.settings.restart_frame_k; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment decoded =
            decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }
}

TEST(RecordV3Writer, AnEndedFrameIsKeptNeitherByTheCacheNorByTheHandle) {
    WriterFixture   fixture(41707);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    FrameCompressor ended(*fixture.dictionaries, fixture.dictionary.id, fixture.settings);
    for (std::uint64_t index = 0; index < fixture.settings.restart_frame_k; ++index) {
        (void)ended.append(index, bodies[index]);
    }
    ASSERT_TRUE(ended.ended());
    cache.promote(StreamContextKey{"stream", StreamPosition{2, "head"}}, std::move(ended));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);

    std::size_t              calls = 0;
    std::vector<std::string> loaded;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(first.segment().body, held.stored[0]);
    first.promote(committed_position(first));
    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(second.segment().body, held.stored[1]);
    second.promote(committed_position(second));
    loaded = std::vector<std::string>{bodies[0], bodies[1]};
    StreamWriteHandle third = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::uint64_t{1}, std::uint64_t{1},
                                                     std::uint64_t{0}, 0, load,
                                                     streamed_entries(2));
    EXPECT_EQ(third.segment().body, held.stored[2]);
    EXPECT_FALSE(third.has_next_position());
    EXPECT_NO_THROW(third.promote(committed_position(third)));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);
    third.drop();

    calls  = 0;
    loaded = std::vector<std::string>{bodies[2]};
    StreamWriteHandle next = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                    "head", std::uint64_t{2}, std::uint64_t{2},
                                                    std::uint64_t{0}, 0, load,
                                                    streamed_entries(3));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(next.index_in_frame(), 0U);
    const CompressedFrame fresh =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings,
                       {raw_body_of(streamed_entries(3), rules)});
    EXPECT_EQ(next.segment().body, fresh.stored[0]);

    const std::vector<Segment> segments{first.segment(), second.segment(), third.segment()};
    for (std::uint64_t target = 0; target < fixture.settings.restart_frame_k; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment decoded =
            decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }
}

TEST(RecordV3Writer, ACachedContextAtAnotherSequenceIsNotUsedAndIsDestroyed) {
    WriterFixture   fixture(41708);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    std::size_t              calls = 0;
    std::vector<std::string> loaded;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(first.segment().body, held.stored[0]);
    first.promote(committed_position(first));
    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(second.segment().body, held.stored[1]);
    second.promote(committed_position(second));
    EXPECT_EQ(cache.size(), 1U);

    calls  = 0;
    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle retry = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::uint64_t{0}, std::uint64_t{0},
                                                     std::uint64_t{0}, 0, load,
                                                     streamed_entries(1));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(cache.hit_count(), 1U);
    EXPECT_EQ(cache.miss_count(), 1U);
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(retry.segment().body, held.stored[1]);
    retry.promote(committed_position(retry));
    EXPECT_EQ(cache.size(), 1U);

    const std::vector<Segment> segments{first.segment(), retry.segment()};
    for (std::uint64_t target = 0; target < 2; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment decoded =
            decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }
}

TEST(RecordV3Writer, ACachedContextFromAnotherHeadIsNotUsedAndIsDestroyed) {
    WriterFixture   fixture(41709);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    std::size_t              calls = 0;
    std::vector<std::string> loaded;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(first.segment().body, held.stored[0]);
    first.promote(committed_position(first));
    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(second.segment().body, held.stored[1]);
    second.promote(committed_position(second));
    EXPECT_EQ(cache.size(), 1U);

    calls  = 0;
    loaded = std::vector<std::string>{bodies[0], bodies[1]};
    StreamWriteHandle retry = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "other-head", std::uint64_t{1}, std::uint64_t{1},
                                                     std::uint64_t{0}, 0, load,
                                                     streamed_entries(2));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(cache.hit_count(), 1U);
    EXPECT_EQ(cache.miss_count(), 1U);
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(retry.segment().body, held.stored[2]);
    EXPECT_FALSE(retry.has_next_position());
    retry.drop();

    const std::vector<Segment> segments{first.segment(), second.segment(), retry.segment()};
    for (std::uint64_t target = 0; target < fixture.settings.restart_frame_k; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment decoded =
            decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }
}

TEST(RecordV3Writer, TheCommittedBodiesCallbackRunsOnlyWhenARefeedIsNeeded) {
    WriterFixture   fixture(41710);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    std::size_t              calls = 0;
    std::vector<std::string> loaded;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(first.segment().body, held.stored[0]);
    first.promote(committed_position(first));

    calls = 0;
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(second.segment().body, held.stored[1]);
    EXPECT_EQ(cache.hit_count(), 1U);
    second.promote(committed_position(second));

    calls = 0;
    StreamWriteHandle third = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::uint64_t{1}, std::uint64_t{1},
                                                     std::uint64_t{0}, 0, load,
                                                     streamed_entries(2));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(third.segment().body, held.stored[2]);
    third.drop();

    const std::vector<Segment> segments{first.segment(), second.segment(), third.segment()};
    for (std::uint64_t target = 0; target < fixture.settings.restart_frame_k; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment decoded =
            decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }

    ContextCache cold(fixture.dictionaries, 0);
    calls  = 0;
    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle missed = write_streamed_segment(cold, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(missed.segment().body, held.stored[1]);

    ContextCache short_cold(fixture.dictionaries, 0);
    calls  = 0;
    loaded = std::vector<std::string>{bodies[0]};
    expect_refusal(
        [&] {
            (void)write_streamed_segment(short_cold, fixture.table, rules, "stream", "head",
                                         std::uint64_t{1}, std::uint64_t{1},
                                         std::uint64_t{0}, 0, load, streamed_entries(2));
        },
        RecordV3ErrorCode::FrameBroken);
    EXPECT_EQ(calls, 1U);

    ContextCache long_cold(fixture.dictionaries, 0);
    calls  = 0;
    loaded = std::vector<std::string>{bodies[0], bodies[1], bodies[2]};
    expect_refusal(
        [&] {
            (void)write_streamed_segment(long_cold, fixture.table, rules, "stream", "head",
                                         std::uint64_t{0}, std::uint64_t{0},
                                         std::uint64_t{0}, 0, load, streamed_entries(1));
        },
        RecordV3ErrorCode::FrameBroken);
    EXPECT_EQ(calls, 1U);
}

TEST(RecordV3ContextCache, PromoteReplacesTheStreamsEntryAndTheChargedBytesFollow) {
    WriterFixture fixture(41711);
    ContextCache        cache(fixture.dictionaries, fixture.memory * 8);

    FrameCompressor fresh = make_context(*fixture.dictionaries, fixture.dictionary.id, fixture.settings);
    const std::uint64_t fresh_memory = fresh.memory_bytes();
    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}}, std::move(fresh));
    EXPECT_EQ(cache.size(), 1U);
    EXPECT_EQ(cache.bytes(), fresh_memory);
    EXPECT_EQ(cache.eviction_count(), 0U);

    FrameCompressor used = make_context(*fixture.dictionaries, fixture.dictionary.id, fixture.settings);
    (void)used.append(0, raw_body_of(streamed_entries(0), fixture.rules));
    const std::uint64_t used_memory = used.memory_bytes();
    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}}, std::move(used));
    EXPECT_EQ(cache.size(), 1U);
    EXPECT_EQ(cache.bytes(), used_memory);
    EXPECT_EQ(cache.eviction_count(), 0U);

    FrameCompressor next = make_context(*fixture.dictionaries, fixture.dictionary.id, fixture.settings);
    (void)next.append(0, raw_body_of(streamed_entries(0), fixture.rules));
    (void)next.append(1, raw_body_of(streamed_entries(1), fixture.rules));
    const std::uint64_t next_memory = next.memory_bytes();
    cache.promote(StreamContextKey{"stream", StreamPosition{1, "head"}}, std::move(next));
    EXPECT_EQ(cache.size(), 1U);
    EXPECT_EQ(cache.bytes(), next_memory);
    EXPECT_EQ(cache.eviction_count(), 0U);

    const std::optional<FrameCompressor> taken =
        cache.take(StreamContextKey{"stream", StreamPosition{1, "head"}});
    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(taken->position(), 2U);
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.hit_count(), 1U);
}

TEST(RecordV3Codec, AcceptsSettingsAtTheLibraryBounds) {
    const ZSTD_bounds level_bounds   = ZSTD_cParam_getBounds(ZSTD_c_compressionLevel);
    const ZSTD_bounds window_bounds  = ZSTD_cParam_getBounds(ZSTD_c_windowLog);
    const ZSTD_bounds decoder_bounds = ZSTD_dParam_getBounds(ZSTD_d_windowLogMax);
    ASSERT_FALSE(ZSTD_isError(level_bounds.error));
    ASSERT_FALSE(ZSTD_isError(window_bounds.error));
    ASSERT_FALSE(ZSTD_isError(decoder_bounds.error));

    const int window_low  = std::max(window_bounds.lowerBound, decoder_bounds.lowerBound);
    const int window_high = std::min(window_bounds.upperBound, decoder_bounds.upperBound);
    EXPECT_NO_THROW(neograph::program::detail::record_v3::validate_codec_settings(
        CodecSettings{level_bounds.lowerBound, static_cast<std::uint64_t>(window_low), 1}));
    EXPECT_NO_THROW(neograph::program::detail::record_v3::validate_codec_settings(
        CodecSettings{level_bounds.upperBound, static_cast<std::uint64_t>(window_high), 1}));
}

TEST(RecordV3Codec, AMovedFromCompressorRefusesEveryCall) {
    const TestDictionary dictionary = trained(41331);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};

    FrameCompressor original(dictionaries, dictionary.id, settings);
    FrameCompressor moved(std::move(original));

    EXPECT_FALSE(original.usable());
    EXPECT_EQ(original.position(), 0U);
    EXPECT_TRUE(original.ended());
    EXPECT_EQ(original.dictionary_id(), 0U);
    EXPECT_EQ(original.settings(), CodecSettings{});
    EXPECT_FALSE(original.frame_profile().has_value());
    EXPECT_EQ(original.memory_bytes(), 0U);
    EXPECT_EQ(original.compression_call_count(), 0U);
    expect_refusal([&] { (void)original.append(0, "body"); }, RecordV3ErrorCode::FrameBroken);

    EXPECT_TRUE(moved.usable());
    EXPECT_EQ(moved.position(), 0U);
    EXPECT_EQ(moved.dictionary_id(), dictionary.id);
    EXPECT_EQ(moved.settings(), settings);
    EXPECT_GT(moved.memory_bytes(), 0U);
    (void)moved.append(0, "body");
    EXPECT_EQ(moved.position(), 1U);
    EXPECT_FALSE(moved.ended());
    EXPECT_GE(moved.compression_call_count(), 1U);
}

TEST(RecordV3ContextCache, AMovedFromCacheRefusesEveryOperation) {
    const TestDictionary dictionary = trained(41514);
    const auto           dictionaries = shared_set(dictionary);
    const CodecSettings  settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const std::uint64_t  budget =
        make_context(*dictionaries, dictionary.id, settings).memory_bytes() * 2;

    ContextCache original(dictionaries, budget);
    ContextCache moved(std::move(original));

    EXPECT_EQ(original.size(), 0U);
    EXPECT_EQ(original.bytes(), 0U);
    EXPECT_EQ(original.budget_bytes(), 0U);
    EXPECT_EQ(original.hit_count(), 0U);
    EXPECT_EQ(original.miss_count(), 0U);
    EXPECT_EQ(original.eviction_count(), 0U);
    expect_refusal([&] { (void)original.dictionaries(); }, RecordV3ErrorCode::FrameBroken);
    EXPECT_FALSE(original.take(StreamContextKey{"stream", StreamPosition{0, "head"}}).has_value());
    EXPECT_NO_THROW(original.promote(StreamContextKey{"stream", StreamPosition{0, "head"}},
                                     make_context(*dictionaries, dictionary.id, settings)));
    EXPECT_FALSE(original.drop("stream"));
    EXPECT_NO_THROW(original.clear());

    EXPECT_EQ(moved.budget_bytes(), budget);
    moved.promote(StreamContextKey{"stream", StreamPosition{0, "head"}},
                  make_context(*dictionaries, dictionary.id, settings));
    EXPECT_EQ(moved.size(), 1U);

    FrameCompressor sample = make_context(*dictionaries, dictionary.id, settings);
    FrameCompressor keeper(std::move(sample));
    EXPECT_TRUE(keeper.usable());
    moved.promote(StreamContextKey{"other", StreamPosition{0, "head"}}, std::move(sample));
    EXPECT_EQ(moved.size(), 1U);
    EXPECT_FALSE(moved.take(StreamContextKey{"other", StreamPosition{0, "head"}}).has_value());
    EXPECT_TRUE(moved.take(StreamContextKey{"stream", StreamPosition{0, "head"}}).has_value());
}

TEST(RecordV3Writer, ACompressorWhoseCompressionCallFailedRefusesLaterCallsAndIsNotKept) {
    WriterFixture         fixture(41714);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 2);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    FrameCompressor frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings);
    const Segment first = encode_streamed_segment(frame, 0, 0, streamed_entries(0), fixture.table, rules);
    EXPECT_EQ(first.body, held.stored[0]);
    EXPECT_TRUE(frame.usable());

    const std::size_t calls_before = frame.compression_call_count();
    ASSERT_GE(calls_before, 1U);
    frame.fail_next_compression();
    expect_refusal(
        [&] { (void)encode_streamed_segment(frame, 0, 1, streamed_entries(1), fixture.table, rules); },
        RecordV3ErrorCode::AllocationFailed);
    EXPECT_EQ(frame.compression_call_count(), calls_before);
    EXPECT_FALSE(frame.usable());

    expect_refusal([&] { (void)frame.append(1, bodies[1]); }, RecordV3ErrorCode::FrameBroken);
    EXPECT_EQ(frame.compression_call_count(), calls_before);

    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}}, std::move(frame));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);

    std::size_t              calls = 0;
    std::vector<std::string> loaded{bodies[0]};
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(cache.miss_count(), 1U);
    EXPECT_EQ(second.segment().body, held.stored[1]);
    second.promote(committed_position(second));

    const std::vector<Segment> segments{first, second.segment()};
    for (std::uint64_t target = 0; target < 2; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment decoded =
            decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }
}

TEST(RecordV3Writer, AMovedFromHandleIsResolvedAndKeepsNothing) {
    WriterFixture         fixture(41715);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;
    const auto            load  = [] { return std::vector<std::string>{}; };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "a", "head",
                                                     std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    StreamWriteHandle moved(std::move(first));

    EXPECT_EQ(first.index_in_frame(), 0U);
    EXPECT_EQ(first.sequence(), 0U);
    EXPECT_FALSE(first.has_next_position());
    EXPECT_TRUE(first.segment().header.empty());
    EXPECT_TRUE(first.segment().body.empty());
    EXPECT_NO_THROW(first.promote(committed_position(first)));
    EXPECT_NO_THROW(first.drop());
    EXPECT_EQ(cache.size(), 0U);

    EXPECT_EQ(moved.index_in_frame(), 0U);
    EXPECT_TRUE(moved.has_next_position());
    EXPECT_FALSE(moved.segment().body.empty());
    moved.promote(committed_position(moved));
    EXPECT_EQ(cache.size(), 1U);
    EXPECT_TRUE(cache.take(StreamContextKey{"a", StreamPosition{0, "head"}}).has_value());
}

TEST(RecordV3Writer, MoveAssignmentDiscardsTheOverwrittenHandle) {
    WriterFixture         fixture(41716);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;
    const auto            load  = [] { return std::vector<std::string>{}; };

    StreamWriteHandle a = write_streamed_segment(cache, fixture.table, rules, "a", "head",
                                                 std::nullopt, std::nullopt,
                                                 std::nullopt, 0, load, streamed_entries(0));
    StreamWriteHandle b = write_streamed_segment(cache, fixture.table, rules, "b", "head",
                                                 std::nullopt, std::nullopt,
                                                 std::nullopt, 0, load, streamed_entries(0));
    a = std::move(b);
    a.promote(committed_position(a));
    EXPECT_EQ(cache.size(), 1U);
    EXPECT_FALSE(cache.take(StreamContextKey{"a", StreamPosition{0, "head"}}).has_value());
    EXPECT_TRUE(cache.take(StreamContextKey{"b", StreamPosition{0, "head"}}).has_value());
    EXPECT_NO_THROW(b.promote(committed_position(b)));
    EXPECT_EQ(cache.size(), 0U);
}

TEST(RecordV3Writer, AOneSegmentFrameRoundTrips) {
    WriterFixture         fixture(41717, 1);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules  = fixture.rules;
    const std::vector<std::string> bodies = frame_bodies(rules, 2);
    const CompressedFrame held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, {bodies[0]});
    ASSERT_TRUE(held.ended);

    std::size_t calls = 0;
    const auto  load  = [&calls]() {
        ++calls;
        return std::vector<std::string>{};
    };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(first.index_in_frame(), 0U);
    EXPECT_FALSE(first.has_next_position());
    EXPECT_EQ(first.segment().body, held.stored[0]);
    EXPECT_NO_THROW(first.promote(committed_position(first)));
    EXPECT_EQ(cache.size(), 0U);

    calls = 0;
    const CompressedFrame next_held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, {bodies[1]});
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(second.index_in_frame(), 0U);
    EXPECT_EQ(second.segment().body, next_held.stored[0]);

    const std::vector<Segment> first_frame{first.segment()};
    const std::span<const Segment> first_prefix(first_frame.data(), 1);
    EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, first_prefix, 0, fixture.table, rules).entries,
              streamed_entries(0));
    const std::vector<Segment> second_frame{second.segment()};
    const std::span<const Segment> second_prefix(second_frame.data(), 1);
    EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, second_prefix, 0, fixture.table, rules).entries,
              streamed_entries(1));
}

TEST(RecordV3Codec, RefusesAStatedLengthOnAMiddleSegmentWithNoStoredBytes) {
    const TestDictionary dictionary = trained(41332);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};
    const std::vector<std::string> bodies{raw_body_of(streamed_entries(0), rules), std::string{},
                                          raw_body_of(streamed_entries(2), rules)};
    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);
    ASSERT_TRUE(frame.stored[1].empty());
    std::vector<std::uint64_t> lengths = frame.lengths;
    lengths[1] = 5;
    const std::uint64_t max_body = std::max<std::uint64_t>(largest_length(bodies), lengths[1]);

    for (const std::uint64_t target : {std::uint64_t{1}, std::uint64_t{2}}) {
        expect_refusal(
            [&] {
                (void)read_segments(dictionaries, dictionary.id, settings, max_body, frame.stored, lengths,
                                    static_cast<std::size_t>(target) + 1, target);
            },
            RecordV3ErrorCode::BodyLengthMismatch);
    }
}

TEST(RecordV3Codec, RefusesAStatedLengthOnALeadingSegmentWithNoStoredBytes) {
    const TestDictionary dictionary = trained(41333);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};
    const std::vector<std::string> bodies{std::string{}, raw_body_of(streamed_entries(1), rules),
                                          raw_body_of(streamed_entries(2), rules)};
    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);
    ASSERT_TRUE(frame.stored[0].empty());
    std::vector<std::uint64_t> lengths = frame.lengths;
    lengths[0] = 5;
    const std::uint64_t max_body = std::max<std::uint64_t>(largest_length(bodies), lengths[0]);

    for (std::uint64_t target = 0; target < settings.restart_frame_k; ++target) {
        expect_refusal(
            [&] {
                (void)read_segments(dictionaries, dictionary.id, settings, max_body, frame.stored, lengths,
                                    static_cast<std::size_t>(target) + 1, target);
            },
            RecordV3ErrorCode::BodyLengthMismatch);
    }
}

TEST(RecordV3Codec, RefusesATargetSegmentWhoseStoredBytesAreMissing) {
    const TestDictionary dictionary = trained(41334);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies   = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);

    for (const std::uint64_t target : {std::uint64_t{1}, std::uint64_t{2}}) {
        ASSERT_GT(frame.lengths[static_cast<std::size_t>(target)], 0U);
        std::vector<std::string> stored = frame.stored;
        stored[static_cast<std::size_t>(target)].clear();
        expect_refusal(
            [&] {
                (void)read_segments(dictionaries, dictionary.id, settings, max_body, stored, frame.lengths,
                                    static_cast<std::size_t>(target) + 1, target);
            },
            RecordV3ErrorCode::BodyLengthMismatch);
    }
}

TEST(RecordV3Codec, RefusesStoredBytesThatStateALengthOfZero) {
    const TestDictionary dictionary = trained(41335);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies   = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const CompressedFrame frame = compress_frame(dictionaries, dictionary.id, settings, bodies);

    for (std::uint64_t target = 0; target < settings.restart_frame_k; ++target) {
        std::vector<std::uint64_t> lengths = frame.lengths;
        lengths[static_cast<std::size_t>(target)] = 0;
        expect_refusal(
            [&] {
                (void)read_segments(dictionaries, dictionary.id, settings, max_body, frame.stored, lengths,
                                    static_cast<std::size_t>(target) + 1, target);
            },
            RecordV3ErrorCode::BodyLengthMismatch);
    }

    // The frame header alone, given as a segment of length 0, holds bytes and no frame end.
    const std::size_t header_size = ZSTD_frameHeaderSize(frame.stored[0].data(), frame.stored[0].size());
    ASSERT_FALSE(ZSTD_isError(header_size));
    ASSERT_LT(header_size, frame.stored[0].size());
    const std::vector<std::string> split{frame.stored[0].substr(0, header_size), frame.stored[0].substr(header_size),
                                         frame.stored[1]};
    const std::vector<std::uint64_t> split_lengths{0, frame.lengths[0], frame.lengths[1]};
    expect_refusal(
        [&] {
            (void)read_segments(dictionaries, dictionary.id, settings, max_body, split, split_lengths, 3, 2);
        },
        RecordV3ErrorCode::BodyLengthMismatch);
}

TEST(RecordV3Codec, RefusesManySegmentsWithNoStoredBytesAtTheFirstOne) {
    const TestDictionary dictionary = trained(41336);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies = three_bodies();
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const CompressedFrame frame    = compress_frame(dictionaries, dictionary.id, settings, bodies);
    const std::uint64_t   max_body = std::uint64_t{1} << 20;
    ASSERT_GE(max_body, largest_length(bodies));

    const std::size_t              empty_count = 16;
    std::vector<FrameSegmentBytes> given{FrameSegmentBytes{frame.lengths[0], frame.stored[0], 0}};
    for (std::size_t i = 1; i <= empty_count; ++i) {
        given.push_back(FrameSegmentBytes{max_body, std::string_view{}, static_cast<std::uint64_t>(i)});
    }
    expect_refusal(
        [&] {
            (void)read_frame(dictionaries, streamed_profile(dictionary.id, settings.window_log), max_body, given,
                             empty_count);
        },
        RecordV3ErrorCode::BodyLengthMismatch);

    // A later segment out of its slot would be refused FrameBroken; the refusal comes at the first empty one.
    given.back().index_in_frame = 0;
    expect_refusal(
        [&] {
            (void)read_frame(dictionaries, streamed_profile(dictionary.id, settings.window_log), max_body, given,
                             empty_count);
        },
        RecordV3ErrorCode::BodyLengthMismatch);
}

TEST(RecordV3Codec, RefusesBytesAfterTheFrameEndWhenTheStatedLengthsAreExact) {
    const TestDictionary dictionary = trained(41337);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies   = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);
    const std::uint64_t            window   = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings            settings{3, window, 3};
    const CompressedFrame          frame = compress_frame(dictionaries, dictionary.id, settings, bodies);
    ASSERT_TRUE(frame.ended);

    std::vector<std::string> trailing = frame.stored;
    trailing[2].push_back('\0');
    expect_refusal(
        [&] {
            (void)read_segments(dictionaries, dictionary.id, settings, max_body, trailing, frame.lengths, 3, 2);
        },
        RecordV3ErrorCode::FrameBroken);

    const CodecSettings one{3, window, 1};
    const CodecSettings two{3, window, 2};
    FrameCompressor     first(dictionaries, dictionary.id, one);
    const std::string   stored0 = first.append(0, bodies[0]);
    FrameCompressor     second(dictionaries, dictionary.id, one);
    const std::string   stored1 = second.append(0, bodies[1]);
    const std::vector<std::string>   two_frames{stored0 + stored1, stored1};
    const std::vector<std::uint64_t> two_lengths{bodies[0].size(), bodies[1].size()};
    expect_refusal(
        [&] {
            (void)read_segments(dictionaries, dictionary.id, two, max_body, two_frames, two_lengths, 2, 1);
        },
        RecordV3ErrorCode::FrameBroken);

    FrameCompressor                  empty(dictionaries, dictionary.id, one);
    const std::string                empty_frame = empty.append(0, std::string_view{});
    ASSERT_FALSE(empty_frame.empty());
    const std::vector<std::string>   empty_trailing{empty_frame + '\0'};
    const std::vector<std::uint64_t> empty_length{0};
    expect_refusal(
        [&] { (void)read_segments(dictionaries, dictionary.id, one, 0, empty_trailing, empty_length, 1, 0); },
        RecordV3ErrorCode::FrameBroken);
}

TEST(RecordV3Codec, ABrokenCompressorRefusesToReportItsMemory) {
    const TestDictionary dictionary = trained(41338);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const CodecSettings settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};

    FrameCompressor compressor(dictionaries, dictionary.id, settings);
    EXPECT_GT(compressor.memory_bytes(), 0U);
    compressor.fail_next_compression();
    expect_refusal([&] { (void)compressor.append(0, "body"); }, RecordV3ErrorCode::AllocationFailed);
    ASSERT_FALSE(compressor.usable());
    expect_refusal([&] { (void)compressor.memory_bytes(); }, RecordV3ErrorCode::FrameBroken);
}

TEST(RecordV3Container, RefusesAStatedLengthOnASegmentWithNoStoredBytes) {
    const TestDictionary dictionary = trained(41421);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};
    CodecProfileTable    table;
    ASSERT_EQ(table.intern(streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k),
                           rules), 0ULL);

    FrameCompressor      frame(dictionaries, dictionary.id, settings);
    std::vector<Segment> segments;
    segments.push_back(encode_streamed_segment(frame, 0, 0, streamed_entries(0), table, rules));
    segments.push_back(encode_streamed_segment(frame, 0, 1, std::vector<SegmentEntry>{}, table, rules));
    segments.push_back(encode_streamed_segment(frame, 0, 2, streamed_entries(2), table, rules));
    ASSERT_TRUE(segments[1].body.empty());
    segments[1].header = encode_segment_header(SegmentHeader{0, 1, 0, 5});

    for (const std::uint64_t target : {std::uint64_t{1}, std::uint64_t{2}}) {
        expect_refusal(
            [&] {
                (void)decode_streamed_segment(
                    dictionaries, std::span<const Segment>(segments.data(), static_cast<std::size_t>(target) + 1),
                    target, table, rules);
            },
            RecordV3ErrorCode::BodyLengthMismatch);
    }
}

TEST(RecordV3Container, AFrameKeepsTheProfileOfItsFirstSegment) {
    const TestDictionary dictionary = trained(41422);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};
    CodecProfileTable    table;
    ASSERT_EQ(table.intern(streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k),
                           rules), 0ULL);
    // Profile 1 differs from profile 0 only in its field table version, so the rules that write it write version 2.
    const ContainerRules rules_two = streamed_rules_writing(2);
    ASSERT_EQ(table.intern(streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k, 2),
                           rules_two), 1ULL);

    FrameCompressor frame(dictionaries, dictionary.id, settings);
    const Segment   s0 = encode_streamed_segment(frame, 0, 0, streamed_entries(0), table, rules);
    expect_refusal([&] { (void)encode_streamed_segment(frame, 1, 1, streamed_entries(1), table, rules_two); },
                   RecordV3ErrorCode::FrameBroken);
    EXPECT_TRUE(frame.usable());
    EXPECT_EQ(frame.position(), 1U);
    const Segment              s1 = encode_streamed_segment(frame, 0, 1, streamed_entries(1), table, rules);
    const std::vector<Segment> segments{s0, s1};
    for (std::uint64_t target = 0; target < 2; ++target) {
        const DecodedSegment decoded = decode_streamed_segment(
            dictionaries, std::span<const Segment>(segments.data(), static_cast<std::size_t>(target) + 1), target,
            table, rules);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }

    FrameCompressor other(dictionaries, dictionary.id, settings);
    (void)encode_streamed_segment(other, 1, 0, streamed_entries(0), table, rules_two);
    expect_refusal([&] { (void)encode_streamed_segment(other, 0, 1, streamed_entries(1), table, rules); },
                   RecordV3ErrorCode::FrameBroken);
}

TEST(RecordV3Container, AStreamedProfileNeedsALevel) {
    const ContainerRules rules = streamed_rules();
    CodecProfileTable    table;
    expect_refusal([&] { (void)table.intern(CodecProfile{1, 1, 1, 7ULL, 19ULL, std::nullopt, 3ULL}, rules); },
                   RecordV3ErrorCode::BadProfile);
    expect_refusal(
        [&] { (void)CodecProfileTable::restore({CodecProfile{1, 1, 1, 7ULL, 19ULL, std::nullopt, 3ULL}}, rules); },
        RecordV3ErrorCode::BadProfile);
    EXPECT_TRUE(table.profiles().empty());
}

TEST(RecordV3ContextCache, ANullDictionarySetIsRefused) {
    expect_refusal(
        [] {
            ContextCache cache(nullptr, 1024);
            (void)cache;
        },
        RecordV3ErrorCode::BadProfile);
    expect_refusal(
        [] {
            ContextCache cache(std::shared_ptr<const DictionarySet>{}, 0);
            (void)cache;
        },
        RecordV3ErrorCode::BadProfile);
}

TEST(RecordV3ContextCache, AContextBuiltFromAnotherSetIsNotKept) {
    const TestDictionary dictionary = trained(41515);
    const auto           own   = shared_set(dictionary);
    const auto           other = shared_set(dictionary);
    const CodecSettings  settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const std::uint64_t  memory = make_context(*own, dictionary.id, settings).memory_bytes();
    ContextCache         cache(own, memory * 4);

    FrameCompressor foreign(*other, dictionary.id, settings);
    (void)foreign.append(0, "body");
    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}}, std::move(foreign));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);

    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}}, make_context(*own, dictionary.id, settings));
    ASSERT_EQ(cache.size(), 1U);
    cache.promote(StreamContextKey{"stream", StreamPosition{1, "head"}},
                  make_context(*other, dictionary.id, settings));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);
    EXPECT_FALSE(cache.take(StreamContextKey{"stream", StreamPosition{0, "head"}}).has_value());
}

TEST(RecordV3ContextCache, AnEndedOrBrokenContextPromotedOntoAnOccupiedStreamLeavesNoEntry) {
    const TestDictionary dictionary = trained(41516);
    const auto           dictionaries = shared_set(dictionary);
    const CodecSettings  settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const std::uint64_t  memory = make_context(*dictionaries, dictionary.id, settings).memory_bytes();
    ContextCache         cache(dictionaries, memory * 4);
    const std::vector<std::string> bodies = three_bodies();

    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}},
                  make_context(*dictionaries, dictionary.id, settings));
    ASSERT_EQ(cache.size(), 1U);
    FrameCompressor ended = make_context(*dictionaries, dictionary.id, settings);
    for (std::uint64_t index = 0; index < settings.restart_frame_k; ++index) {
        (void)ended.append(index, bodies[static_cast<std::size_t>(index)]);
    }
    ASSERT_TRUE(ended.ended());
    cache.promote(StreamContextKey{"stream", StreamPosition{2, "head"}}, std::move(ended));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);

    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}},
                  make_context(*dictionaries, dictionary.id, settings));
    ASSERT_EQ(cache.size(), 1U);
    FrameCompressor broken = make_context(*dictionaries, dictionary.id, settings);
    broken.fail_next_compression();
    expect_refusal([&] { (void)broken.append(0, bodies[0]); }, RecordV3ErrorCode::AllocationFailed);
    ASSERT_FALSE(broken.usable());
    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}}, std::move(broken));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);
}

TEST(RecordV3Writer, AFrameStartWriteWhoseHandleIsDestroyedLeavesTheStreamUncached) {
    WriterFixture         fixture(41718);
    ContextCache          first_cache(fixture.dictionaries, fixture.memory * 8);
    ContextCache          second_cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame          held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);
    const CompressedFrame next_held = compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings,
                                                     {raw_body_of(streamed_entries(3), rules)});

    std::size_t              calls = 0;
    std::vector<std::string> loaded;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle a0 = write_streamed_segment(first_cache, fixture.table, rules, "stream",
                                                  "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                  streamed_entries(0));
    EXPECT_EQ(a0.segment().body, held.stored[0]);
    a0.promote(committed_position(a0));

    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle b1 = write_streamed_segment(second_cache, fixture.table, rules, "stream",
                                                  "head", std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{0}, 0, load,
                                                  streamed_entries(1));
    EXPECT_EQ(b1.segment().body, held.stored[1]);
    b1.promote(committed_position(b1));
    ASSERT_EQ(second_cache.size(), 1U);

    loaded = std::vector<std::string>{bodies[0], bodies[1]};
    StreamWriteHandle a2 = write_streamed_segment(first_cache, fixture.table, rules, "stream",
                                                  "head", std::uint64_t{1}, std::uint64_t{1}, std::uint64_t{0}, 0, load,
                                                  streamed_entries(2));
    EXPECT_EQ(a2.segment().body, held.stored[2]);
    a2.drop();

    Segment frame_start;
    {
        calls = 0;
        StreamWriteHandle b3 = write_streamed_segment(second_cache, fixture.table, rules,
                                                      "stream", "head", std::uint64_t{2}, std::uint64_t{2},
                                                      std::uint64_t{0}, 0,
                                                      load, streamed_entries(3));
        EXPECT_EQ(calls, 0U);
        EXPECT_EQ(b3.index_in_frame(), 0U);
        EXPECT_EQ(b3.segment().body, next_held.stored[0]);
        EXPECT_EQ(second_cache.size(), 0U);
        frame_start = b3.segment();
    }
    EXPECT_EQ(second_cache.size(), 0U);
    EXPECT_EQ(second_cache.bytes(), 0U);
    EXPECT_EQ(second_cache.eviction_count(), 0U);

    const std::vector<Segment> first_frame{a0.segment(), b1.segment(), a2.segment()};
    for (std::uint64_t target = 0; target < fixture.settings.restart_frame_k; ++target) {
        const std::span<const Segment> prefix(first_frame.data(), static_cast<std::size_t>(target) + 1);
        EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules).entries,
                  streamed_entries(target));
    }
    EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, std::span<const Segment>(&frame_start, 1), 0,
                                      fixture.table, rules)
                  .entries,
              streamed_entries(3));
}

TEST(RecordV3Writer, AFrameStartWriteDoesNotLetTheNextWriteContinueAnEarlierFrame) {
    WriterFixture         fixture(41719);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::string     restarted_body = raw_body_of(streamed_entries(5), rules);
    const CompressedFrame restarted      = compress_frame(*fixture.dictionaries, fixture.dictionary.id,
                                                          fixture.settings,
                                                          {restarted_body, raw_body_of(streamed_entries(1), rules)});
    const CompressedFrame earlier = compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings,
                                                   {raw_body_of(streamed_entries(0), rules)});

    std::size_t              calls = 0;
    std::vector<std::string> loaded;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle old_start = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                         "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                         streamed_entries(0));
    EXPECT_EQ(old_start.segment().body, earlier.stored[0]);
    old_start.promote(committed_position(old_start));
    ASSERT_EQ(cache.size(), 1U);

    StreamWriteHandle new_start = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                         "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                         streamed_entries(5));
    EXPECT_EQ(new_start.index_in_frame(), 0U);
    EXPECT_EQ(new_start.segment().body, restarted.stored[0]);
    EXPECT_EQ(cache.size(), 0U);
    new_start.drop();

    calls  = 0;
    loaded = std::vector<std::string>{restarted_body};
    StreamWriteHandle next = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                    "head", std::uint64_t{0}, std::uint64_t{0},
                                                    std::uint64_t{0}, 0, load,
                                                    streamed_entries(1));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(cache.hit_count(), 0U);
    EXPECT_EQ(next.segment().body, restarted.stored[1]);

    const std::vector<Segment> segments{new_start.segment(), next.segment()};
    for (std::uint64_t target = 0; target < 2; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules).entries,
                  streamed_entries(target == 0 ? 5 : 1));
    }
}

TEST(RecordV3Writer, ACachedContextFromAnEarlierFrameIsDestroyedByTheNextFrameStart) {
    WriterFixture         fixture(41720);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame          held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);
    const CompressedFrame next_held = compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings,
                                                     {raw_body_of(streamed_entries(3), rules)});

    std::size_t              calls = 0;
    std::vector<std::string> loaded;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(first.segment().body, held.stored[0]);
    first.promote(committed_position(first));
    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(second.segment().body, held.stored[1]);
    second.promote(committed_position(second));
    ASSERT_EQ(cache.size(), 1U);

    calls = 0;
    StreamWriteHandle start = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::uint64_t{2}, std::uint64_t{2},
                                                     std::uint64_t{0}, 0, load,
                                                     streamed_entries(3));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(start.index_in_frame(), 0U);
    EXPECT_EQ(start.segment().body, next_held.stored[0]);
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);
    start.drop();
    EXPECT_EQ(cache.size(), 0U);
}

TEST(RecordV3Writer, ACachedContextFromAnEarlierFrameIsNotUsedAtTheSamePositionOfALaterFrame) {
    WriterFixture         fixture(41721);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    ContextCache          other(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame          held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);
    const std::vector<std::string> next_bodies{raw_body_of(streamed_entries(3), rules),
                                               raw_body_of(streamed_entries(4), rules)};
    const CompressedFrame next_held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, next_bodies);

    std::size_t              calls = 0;
    std::vector<std::string> loaded;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(first.segment().body, held.stored[0]);
    first.promote(committed_position(first));
    ASSERT_EQ(cache.size(), 1U);

    StreamWriteHandle start = write_streamed_segment(other, fixture.table, rules, "stream",
                                                     "head", std::uint64_t{2}, std::uint64_t{2},
                                                     std::uint64_t{0}, 0, load,
                                                     streamed_entries(3));
    EXPECT_EQ(start.index_in_frame(), 0U);
    EXPECT_EQ(start.segment().body, next_held.stored[0]);
    start.drop();

    calls  = 0;
    loaded = std::vector<std::string>{next_bodies[0]};
    StreamWriteHandle later = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::uint64_t{3}, std::uint64_t{0},
                                                     std::uint64_t{0}, 0, load,
                                                     streamed_entries(4));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(cache.hit_count(), 0U);
    EXPECT_EQ(cache.miss_count(), 1U);
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(later.index_in_frame(), 1U);
    EXPECT_EQ(later.segment().body, next_held.stored[1]);

    const std::vector<Segment> segments{start.segment(), later.segment()};
    for (std::uint64_t target = 0; target < 2; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules).entries,
                  streamed_entries(3 + target));
    }
}

TEST(RecordV3Writer, TheHandleOfAnEndedFrameLeavesNoEntryForAStreamThatHasOne) {
    WriterFixture         fixture(41722);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame          held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    std::vector<std::string> loaded;
    const auto               load = [&loaded]() { return loaded; };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(first.segment().body, held.stored[0]);
    first.promote(committed_position(first));
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(second.segment().body, held.stored[1]);
    second.promote(committed_position(second));
    StreamWriteHandle third = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::uint64_t{1}, std::uint64_t{1},
                                                     std::uint64_t{0}, 0, load,
                                                     streamed_entries(2));
    EXPECT_EQ(third.segment().body, held.stored[2]);
    ASSERT_FALSE(third.has_next_position());
    ASSERT_EQ(cache.size(), 0U);

    // Another writer's promote leaves an entry for the stream before this handle is promoted.
    const std::span<const std::string> committed(bodies.data(), 1);
    cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}},
                  refeed_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, committed));
    ASSERT_EQ(cache.size(), 1U);
    EXPECT_NO_THROW(third.promote(committed_position(third)));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);

    const std::vector<Segment> segments{first.segment(), second.segment(), third.segment()};
    for (std::uint64_t target = 0; target < fixture.settings.restart_frame_k; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules).entries,
                  streamed_entries(target));
    }
}

TEST(RecordV3Writer, AWriteUnderAnotherProfileThanTheOpenFramesIsRefused) {
    WriterFixture         fixture(41723);
    const ContainerRules& rules = fixture.rules;
    const TestDictionary  second_dictionary = trained(41724);
    add(*fixture.dictionaries, second_dictionary);
    const std::uint64_t window = fixture.settings.window_log;
    // Profile 1 differs from profile 0 only in its field table version: the rules that write it write version 2.
    const ContainerRules rules_two = streamed_rules_writing(2);
    const auto           rules_writing_profile = [&](std::uint64_t profile_id) -> const ContainerRules& {
        return profile_id == 1 ? rules_two : rules;
    };
    ASSERT_EQ(fixture.table.intern(
                  streamed_profile_of(fixture.dictionary.id, window,
                                      fixture.settings.level, fixture.settings.restart_frame_k, 2),
                  rules_two),
              1ULL);
    ASSERT_EQ(fixture.table.intern(
                  streamed_profile_of(second_dictionary.id, window,
                                      fixture.settings.level, fixture.settings.restart_frame_k),
                  rules),
              2ULL);
    // Profile 3 differs from profile 0 only in the level.
    ASSERT_EQ(fixture.table.intern(
                  streamed_profile_of(fixture.dictionary.id, window,
                                      fixture.settings.level - 1, fixture.settings.restart_frame_k),
                  rules),
              3ULL);

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame          held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);
    std::size_t                    calls = 0;
    std::vector<std::string>       loaded;
    const auto                     load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    for (const std::uint64_t budget : {fixture.memory * 8, std::uint64_t{0}}) {
        for (const std::uint64_t profile_id : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{3}}) {
            SCOPED_TRACE("budget " + std::to_string(budget) + ", profile " + std::to_string(profile_id));
            ContextCache      cache(fixture.dictionaries, budget);
            StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                             "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                             streamed_entries(0));
            EXPECT_EQ(first.segment().body, held.stored[0]);
            first.promote(committed_position(first));
            const std::size_t held_entries = cache.size();
            calls  = 0;
            loaded = std::vector<std::string>{bodies[0]};
            expect_refusal(
                [&] {
                    (void)write_streamed_segment(cache, fixture.table, rules_writing_profile(profile_id), "stream",
                                                 "head", std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{0},
                                                 profile_id, load, streamed_entries(1));
                },
                RecordV3ErrorCode::FrameBroken);
            // The refusal comes before the cache and the callback, so a held context and a re-feed refuse alike.
            EXPECT_EQ(calls, 0U);
            EXPECT_EQ(cache.hit_count() + cache.miss_count(), 0U);
            EXPECT_EQ(cache.size(), held_entries);

            // The same position under the frame's profile continues the frame.
            StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                              "head", std::uint64_t{0}, std::uint64_t{0},
                                                              std::uint64_t{0}, 0, load, streamed_entries(1));
            EXPECT_EQ(second.segment().body, held.stored[1]);
            const std::vector<Segment> segments{first.segment(), second.segment()};
            EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, segments, 1, fixture.table, rules).entries,
                      streamed_entries(1));
        }
    }

    // A cached context whose frame was started under another profile than the committed one is not continued: it
    // is destroyed and the write re-feeds, as on a cache that holds nothing.
    {
        ContextCache    cache(fixture.dictionaries, fixture.memory * 8);
        FrameCompressor other_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings);
        (void)encode_streamed_segment(other_frame, 1, 0, streamed_entries(0), fixture.table, rules_two);
        ASSERT_EQ(other_frame.frame_profile(), std::optional<std::uint64_t>{1});
        cache.promote(StreamContextKey{"stream", StreamPosition{0, "head"}}, std::move(other_frame));
        ASSERT_EQ(cache.size(), 1U);
        expect_cached_context_is_replaced_by_a_refeed(fixture, cache);
    }

    // A frame start may take another profile, the level's among them.
    for (const std::uint64_t profile_id : {std::uint64_t{1}, std::uint64_t{3}}) {
        ContextCache      cache(fixture.dictionaries, fixture.memory * 8);
        StreamWriteHandle start = write_streamed_segment(cache, fixture.table, rules_writing_profile(profile_id),
                                                         "stream", "head", std::uint64_t{2}, std::uint64_t{2},
                                                         std::uint64_t{0}, profile_id, load, streamed_entries(3));
        EXPECT_EQ(start.index_in_frame(), 0U);
        const DecodedSegment decoded = decode_streamed_segment(
            *fixture.dictionaries, std::span<const Segment>(&start.segment(), 1), 0, fixture.table, rules);
        EXPECT_EQ(decoded.header.profile_id, profile_id);
        EXPECT_EQ(decoded.entries, streamed_entries(3));
    }
}

TEST(RecordV3Writer, AHandleOutstandingAcrossACacheReassignmentKeepsNothingInTheNewCache) {
    WriterFixture         fixture(41725);
    const ContainerRules& rules = fixture.rules;
    const std::vector<std::string> bodies = frame_bodies(rules, 2);
    const CompressedFrame          held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);
    const auto first_set  = shared_set(fixture.dictionary);
    const auto second_set = shared_set(fixture.dictionary);

    std::size_t              calls = 0;
    std::vector<std::string> loaded;
    const auto load = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    ContextCache      cache(first_set, fixture.memory * 8);
    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(first.segment().body, held.stored[0]);
    cache = ContextCache(second_set, fixture.memory * 8);
    EXPECT_NO_THROW(first.promote(committed_position(first)));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.bytes(), 0U);

    calls  = 0;
    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                      "head", std::uint64_t{0}, std::uint64_t{0},
                                                      std::uint64_t{0}, 0, load,
                                                      streamed_entries(1));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(cache.hit_count(), 0U);
    EXPECT_EQ(cache.miss_count(), 1U);
    EXPECT_EQ(second.segment().body, held.stored[1]);

    const std::vector<Segment> segments{first.segment(), second.segment()};
    for (std::uint64_t target = 0; target < 2; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        EXPECT_EQ(decode_streamed_segment(*second_set, prefix, target, fixture.table, rules).entries,
                  streamed_entries(target));
    }
}

TEST(RecordV3Writer, AContextTakenOutOfACacheKeepsTheCachesDictionarySetAlive) {
    WriterFixture         fixture(41726);
    const ContainerRules& rules = fixture.rules;
    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame          held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);

    std::shared_ptr<DictionarySet>     owned = shared_set(fixture.dictionary);
    const std::weak_ptr<DictionarySet> watch = owned;
    const DictionarySet&               set   = *owned;
    std::vector<std::string>           loaded;
    const auto                         load = [&loaded]() { return loaded; };

    std::optional<FrameCompressor> written;
    std::optional<FrameCompressor> built;
    {
        ContextCache cache(std::move(owned), fixture.memory * 8);
        EXPECT_FALSE(watch.expired());
        EXPECT_EQ(&cache.dictionaries(), &set);

        StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream",
                                                         "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                         streamed_entries(0));
        EXPECT_EQ(first.segment().body, held.stored[0]);
        first.promote(committed_position(first));
        written = cache.take(StreamContextKey{"stream", StreamPosition{0, "head"}});
        ASSERT_TRUE(written.has_value());

        FrameCompressor direct(set, fixture.dictionary.id, fixture.settings);
        (void)direct.append(0, bodies[0]);
        cache.promote(StreamContextKey{"other", StreamPosition{0, "head"}}, std::move(direct));
        built = cache.take(StreamContextKey{"other", StreamPosition{0, "head"}});
        ASSERT_TRUE(built.has_value());
    }
    ASSERT_FALSE(watch.expired());
    EXPECT_EQ(written->append(1, bodies[1]), held.stored[1]);
    EXPECT_EQ(built->append(1, bodies[1]), held.stored[1]);
}

TEST(RecordV3Container, AStreamedProfileLevelIsCheckedAgainstTheLibraryBounds) {
    const ContainerRules rules        = streamed_rules();
    const ZSTD_bounds    level_bounds = ZSTD_cParam_getBounds(ZSTD_c_compressionLevel);
    ASSERT_FALSE(ZSTD_isError(level_bounds.error));
    const std::uint64_t window   = static_cast<std::uint64_t>(smallest_window_log());
    const auto          at_level = [window](std::int64_t level) {
        return CodecProfile{1, 1, 1, 7ULL, window, level, 3ULL};
    };
    const std::int64_t lowest  = level_bounds.lowerBound;
    const std::int64_t highest = level_bounds.upperBound;

    CodecProfileTable table;
    for (const std::int64_t outside : {lowest - 1, highest + 1, std::numeric_limits<std::int64_t>::max(),
                                       std::numeric_limits<std::int64_t>::min()}) {
        SCOPED_TRACE("level " + std::to_string(outside));
        expect_refusal([&] { (void)table.intern(at_level(outside), rules); }, RecordV3ErrorCode::BadProfile);
        // A stored table is read back whatever the linked library's bounds; interning the same profile into it is
        // still checked.
        CodecProfileTable restored = CodecProfileTable::restore({at_level(outside)}, rules);
        EXPECT_EQ(restored.at(0), at_level(outside));
        expect_refusal([&] { (void)restored.intern(at_level(outside), rules); }, RecordV3ErrorCode::BadProfile);
    }
    EXPECT_TRUE(table.profiles().empty());

    EXPECT_EQ(table.intern(at_level(lowest), rules), 0ULL);
    EXPECT_EQ(table.intern(at_level(highest), rules), 1ULL);
    const CodecProfileTable restored = CodecProfileTable::restore({at_level(lowest), at_level(highest)}, rules);
    EXPECT_EQ(restored.at(0).level, std::optional<std::int64_t>{lowest});
    EXPECT_EQ(restored.at(1).level, std::optional<std::int64_t>{highest});
}

TEST(RecordV3Container, EncodingRefusesACompressorAtAnotherLevelThanTheProfiles) {
    const TestDictionary dictionary = trained(41423);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};
    CodecProfileTable    table;
    ASSERT_EQ(table.intern(streamed_profile_of(dictionary.id, window, settings.level - 1, settings.restart_frame_k),
                           rules), 0ULL);
    ASSERT_EQ(table.intern(streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k),
                           rules), 1ULL);

    FrameCompressor frame(dictionaries, dictionary.id, settings);
    expect_refusal([&] { (void)encode_streamed_segment(frame, 0, 0, streamed_entries(0), table, rules); },
                   RecordV3ErrorCode::BadProfile);
    EXPECT_TRUE(frame.usable());
    EXPECT_EQ(frame.position(), 0U);
    EXPECT_EQ(frame.compression_call_count(), 0U);
    EXPECT_FALSE(frame.frame_profile().has_value());

    const CompressedFrame held =
        compress_frame(dictionaries, dictionary.id, settings, {raw_body_of(streamed_entries(0), rules)});
    const Segment first = encode_streamed_segment(frame, 1, 0, streamed_entries(0), table, rules);
    EXPECT_EQ(first.body, held.stored[0]);
    EXPECT_EQ(frame.frame_profile(), std::optional<std::uint64_t>{1});
    EXPECT_EQ(decode_streamed_segment(dictionaries, std::span<const Segment>(&first, 1), 0, table, rules).entries,
              streamed_entries(0));

    // A frame re-fed outside the writer's entry point has no profile, so no later segment is encoded on it.
    const std::vector<std::string> committed{raw_body_of(streamed_entries(0), rules)};
    FrameCompressor refed = refeed_frame(dictionaries, dictionary.id, settings, committed);
    EXPECT_FALSE(refed.frame_profile().has_value());
    expect_refusal([&] { (void)encode_streamed_segment(refed, 1, 1, streamed_entries(1), table, rules); },
                   RecordV3ErrorCode::FrameBroken);
    EXPECT_TRUE(refed.usable());
    EXPECT_EQ(refed.position(), 1U);
}

TEST(RecordV3Codec, TheReaderIgnoresTheProfilesLevel) {
    const TestDictionary dictionary = trained(41342);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const std::vector<std::string> bodies   = three_bodies();
    const std::uint64_t            max_body = largest_length(bodies);
    const std::uint64_t            window   = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings            settings{3, window, 3};
    const CompressedFrame          frame = compress_frame(dictionaries, dictionary.id, settings, bodies);
    const ZSTD_bounds              level_bounds = ZSTD_cParam_getBounds(ZSTD_c_compressionLevel);
    ASSERT_FALSE(ZSTD_isError(level_bounds.error));

    std::vector<FrameSegmentBytes> given;
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        given.push_back(FrameSegmentBytes{frame.lengths[i], frame.stored[i], static_cast<std::uint64_t>(i)});
    }
    const std::vector<std::optional<std::int64_t>> levels{std::nullopt, std::int64_t{settings.level},
                                                          std::int64_t{level_bounds.lowerBound},
                                                          std::int64_t{level_bounds.upperBound}};
    for (const std::optional<std::int64_t>& level : levels) {
        CodecProfile profile = streamed_profile(dictionary.id, window);
        profile.level        = level;
        for (std::uint64_t target = 0; target < settings.restart_frame_k; ++target) {
            const std::vector<std::string> expected(bodies.begin(),
                                                    bodies.begin() + static_cast<std::ptrdiff_t>(target) + 1);
            EXPECT_EQ(read_frame(dictionaries, profile, max_body, given, target), expected);
        }
    }
}

TEST(RecordV3Writer, TheWriterTakesTheLevelFromTheProfile) {
    WriterFixture         fixture(41727);
    const ContainerRules& rules        = fixture.rules;
    const ZSTD_bounds     level_bounds = ZSTD_cParam_getBounds(ZSTD_c_compressionLevel);
    ASSERT_FALSE(ZSTD_isError(level_bounds.error));
    const int other_level = level_bounds.lowerBound;
    ASSERT_NE(other_level, fixture.settings.level);
    ASSERT_EQ(fixture.table.intern(
                  streamed_profile_of(fixture.dictionary.id, fixture.settings.window_log,
                                      other_level, fixture.settings.restart_frame_k),
                  rules),
              1ULL);

    const std::vector<std::string> texts = three_bodies();
    const auto text_entries = [&texts](std::uint64_t index) {
        std::string tuple;
        neograph::program::detail::record_v3::cbor_append_text(tuple, texts[static_cast<std::size_t>(index)]);
        return std::vector<SegmentEntry>{SegmentEntry{3 + index, 1, std::nullopt, tuple}};
    };
    std::vector<std::string> bodies;
    for (std::uint64_t index = 0; index < fixture.settings.restart_frame_k; ++index) {
        bodies.push_back(raw_body_of(text_entries(index), rules));
    }

    std::vector<std::string> loaded;
    std::size_t              calls = 0;
    const auto               load  = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    std::vector<std::vector<std::string>> written;
    const std::vector<std::pair<std::uint64_t, int>> profiles{{0, fixture.settings.level}, {1, other_level}};
    for (const auto& [profile_id, level] : profiles) {
        const CodecSettings settings{level, fixture.settings.window_log, fixture.settings.restart_frame_k};
        const CompressedFrame held = compress_frame(*fixture.dictionaries, fixture.dictionary.id, settings, bodies);
        for (const std::uint64_t budget : {fixture.memory * 64, std::uint64_t{0}}) {
            SCOPED_TRACE("profile " + std::to_string(profile_id) + ", budget " + std::to_string(budget));
            ContextCache         cache(fixture.dictionaries, budget);
            std::vector<Segment> segments;
            calls = 0;
            for (std::uint64_t index = 0; index < fixture.settings.restart_frame_k; ++index) {
                loaded = std::vector<std::string>(bodies.begin(),
                                                  bodies.begin() + static_cast<std::ptrdiff_t>(index));
                const std::optional<std::uint64_t> committed =
                    index == 0 ? std::nullopt : std::optional<std::uint64_t>{index - 1};
                const std::optional<std::uint64_t> committed_profile =
                    index == 0 ? std::nullopt : std::optional<std::uint64_t>{profile_id};
                StreamWriteHandle handle = write_streamed_segment(
                    cache, fixture.table, rules, "stream", "head", committed, committed,
                    committed_profile, profile_id, load, text_entries(index));
                EXPECT_EQ(handle.segment().body, held.stored[static_cast<std::size_t>(index)]);
                segments.push_back(handle.segment());
                handle.promote(committed_position(handle));
            }
            if (budget == 0) {
                EXPECT_EQ(calls, fixture.settings.restart_frame_k - 1);
                EXPECT_EQ(cache.hit_count(), 0U);
            } else {
                EXPECT_EQ(calls, 0U);
                EXPECT_EQ(cache.hit_count(), fixture.settings.restart_frame_k - 1);
            }
            for (std::uint64_t target = 0; target < fixture.settings.restart_frame_k; ++target) {
                const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
                EXPECT_EQ(
                    decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules).entries,
                    text_entries(target));
            }
        }
        written.push_back(held.stored);
    }
    // The two levels write other bytes, so the comparisons above show that the level is the profile's.
    EXPECT_NE(written[0], written[1]);
}

TEST(RecordV3Writer, ACachedContextIsUsedWhenTheHeadTokenChangesAtEveryCommit) {
    WriterFixture         fixture(41728);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame          held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);
    std::vector<std::string> loaded;
    std::size_t              calls = 0;
    const auto               load  = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream", "none",
                                                     std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(first.sequence(), 0U);
    EXPECT_EQ(first.segment().body, held.stored[0]);
    first.promote(StreamPosition{0, "h0"});
    ASSERT_EQ(cache.size(), 1U);

    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream", "h0",
                                                      std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{0}, 0,
                                                      load, streamed_entries(1));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(cache.hit_count(), 1U);
    EXPECT_EQ(second.sequence(), 1U);
    EXPECT_EQ(second.segment().body, held.stored[1]);
    second.promote(StreamPosition{1, "h1"});
    ASSERT_EQ(cache.size(), 1U);

    StreamWriteHandle third = write_streamed_segment(cache, fixture.table, rules, "stream", "h1",
                                                     std::uint64_t{1}, std::uint64_t{1}, std::uint64_t{0}, 0, load,
                                                     streamed_entries(2));
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(cache.hit_count(), 2U);
    EXPECT_EQ(cache.miss_count(), 0U);
    EXPECT_EQ(third.sequence(), 2U);
    EXPECT_EQ(third.segment().body, held.stored[2]);

    const std::vector<Segment> segments{first.segment(), second.segment(), third.segment()};
    for (std::uint64_t target = 0; target < fixture.settings.restart_frame_k; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules).entries,
                  streamed_entries(target));
    }
}

TEST(RecordV3Writer, APromoteAtAnotherSequenceThanTheSegmentsIsRefusedAndKeepsNothing) {
    WriterFixture         fixture(41729);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;

    const std::vector<std::string> bodies = frame_bodies(rules, 2);
    const CompressedFrame          held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);
    std::vector<std::string> loaded;
    std::size_t              calls = 0;
    const auto               load  = [&calls, &loaded]() {
        ++calls;
        return loaded;
    };

    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, rules, "stream", "head",
                                                     std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    EXPECT_EQ(first.segment().body, held.stored[0]);
    expect_refusal([&] { first.promote(StreamPosition{1, "head"}); }, RecordV3ErrorCode::FrameBroken);
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_NO_THROW(first.promote(StreamPosition{0, "head"}));
    EXPECT_EQ(cache.size(), 0U);
    EXPECT_EQ(cache.eviction_count(), 0U);

    loaded = std::vector<std::string>{bodies[0]};
    StreamWriteHandle second = write_streamed_segment(cache, fixture.table, rules, "stream", "head",
                                                      std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{0}, 0,
                                                      load, streamed_entries(1));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(cache.miss_count(), 1U);
    EXPECT_EQ(second.sequence(), 1U);
    EXPECT_EQ(second.segment().body, held.stored[1]);
    second.promote(StreamPosition{1, "head"});
    EXPECT_EQ(cache.size(), 1U);

    const std::vector<Segment> segments{first.segment(), second.segment()};
    for (std::uint64_t target = 0; target < 2; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules).entries,
                  streamed_entries(target));
    }
}

TEST(RecordV3Codec, TheAllocationFailureCodeHasItsName) {
    EXPECT_EQ(neograph::program::detail::record_v3::to_string(RecordV3ErrorCode::AllocationFailed),
              "AllocationFailed");
}

TEST(RecordV3Container, ARestoredProfileWhoseLevelIsOutsideTheLibraryBoundsStillDecodes) {
    const TestDictionary dictionary = trained(41425);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};
    CodecProfileTable    written;
    ASSERT_EQ(written.intern(streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k),
                             rules), 0ULL);

    FrameCompressor      frame(dictionaries, dictionary.id, settings);
    std::vector<Segment> segments;
    for (std::uint64_t index = 0; index < settings.restart_frame_k; ++index) {
        segments.push_back(encode_streamed_segment(frame, 0, index, streamed_entries(index), written, rules));
    }

    const ZSTD_bounds level_bounds = ZSTD_cParam_getBounds(ZSTD_c_compressionLevel);
    ASSERT_FALSE(ZSTD_isError(level_bounds.error));
    for (const std::int64_t outside : {std::int64_t{level_bounds.lowerBound} - 1,
                                       std::int64_t{level_bounds.upperBound} + 1}) {
        SCOPED_TRACE("level " + std::to_string(outside));
        CodecProfile stored = streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k);
        stored.level        = outside;
        const CodecProfileTable restored = CodecProfileTable::restore({stored}, rules);

        // Decoding reads no level, so the frame decodes at every target through the restored table.
        for (std::uint64_t target = 0; target < settings.restart_frame_k; ++target) {
            const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
            EXPECT_EQ(decode_streamed_segment(dictionaries, prefix, target, restored, rules).entries,
                      streamed_entries(target));
        }

        // Writing under the profile is refused: by the encoder and by the writer's entry point.
        FrameCompressor fresh(dictionaries, dictionary.id, settings);
        expect_refusal([&] { (void)encode_streamed_segment(fresh, 0, 0, streamed_entries(0), restored, rules); },
                       RecordV3ErrorCode::BadProfile);
        ContextCache cache(shared_set(dictionary), std::numeric_limits<std::uint64_t>::max());
        const auto   load = [] { return std::vector<std::string>{}; };
        expect_refusal(
            [&] {
                (void)write_streamed_segment(cache, restored, rules, "stream", "head", std::nullopt, std::nullopt,
                                             std::nullopt, 0, load, streamed_entries(0));
            },
            RecordV3ErrorCode::BadProfile);
        EXPECT_EQ(cache.size(), 0U);
    }
}

TEST(RecordV3Writer, AHandleFromAFrameStartKeepsTheSetAliveUntilItIsResolved) {
    WriterFixture                      fixture(41730);
    std::shared_ptr<DictionarySet>     owned = shared_set(fixture.dictionary);
    const std::weak_ptr<DictionarySet> watch = owned;
    const auto                         load  = [] { return std::vector<std::string>{}; };

    ContextCache      cache(std::move(owned), fixture.memory * 8);
    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, fixture.rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    cache = ContextCache(fixture.dictionaries, fixture.memory * 8);
    // The handle's context is the set's only owner now.
    EXPECT_FALSE(watch.expired());
    first.drop();
    EXPECT_TRUE(watch.expired());
}

TEST(RecordV3Writer, AHandleFromARefedFrameKeepsTheSetAliveUntilItIsResolved) {
    WriterFixture                      fixture(41731);
    std::shared_ptr<DictionarySet>     owned = shared_set(fixture.dictionary);
    const std::weak_ptr<DictionarySet> watch = owned;
    const std::vector<std::string>     bodies = frame_bodies(fixture.rules, 1);
    std::size_t                        calls  = 0;
    const auto                         load   = [&calls, &bodies]() {
        ++calls;
        return bodies;
    };

    ContextCache      cache(std::move(owned), 0);
    StreamWriteHandle second = write_second_position(cache, fixture, load);
    EXPECT_EQ(calls, 1U);
    cache = ContextCache(fixture.dictionaries, fixture.memory * 8);
    // The handle's re-fed context is the set's only owner now.
    EXPECT_FALSE(watch.expired());
    second.drop();
    EXPECT_TRUE(watch.expired());
}

TEST(RecordV3Writer, AHandleFromACachedContextKeepsTheSetAliveUntilItIsResolved) {
    WriterFixture                      fixture(41732);
    std::shared_ptr<DictionarySet>     owned = shared_set(fixture.dictionary);
    const std::weak_ptr<DictionarySet> watch = owned;
    std::size_t                        calls = 0;
    const auto                         load  = [&calls]() {
        ++calls;
        return std::vector<std::string>{};
    };

    ContextCache      cache(std::move(owned), fixture.memory * 8);
    StreamWriteHandle first = write_streamed_segment(cache, fixture.table, fixture.rules, "stream",
                                                     "head", std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                     streamed_entries(0));
    first.promote(committed_position(first));
    ASSERT_EQ(cache.size(), 1U);
    StreamWriteHandle second = write_second_position(cache, fixture, load);
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(cache.hit_count(), 1U);
    cache = ContextCache(fixture.dictionaries, fixture.memory * 8);
    // The handle's cached context is the set's only owner now.
    EXPECT_FALSE(watch.expired());
    second.drop();
    EXPECT_TRUE(watch.expired());
}

TEST(RecordV3ContextCache, AContextPromotedDirectlyKeepsTheCachesSetAliveOnceTakenOut) {
    const TestDictionary               dictionary = trained(41517);
    std::shared_ptr<DictionarySet>     owned      = shared_set(dictionary);
    const std::weak_ptr<DictionarySet> watch      = owned;
    const CodecSettings                settings{3, static_cast<std::uint64_t>(smallest_window_log()), 3};
    const StreamContextKey             key{"stream", StreamPosition{0, "head"}};

    ContextCache cache(std::move(owned), std::numeric_limits<std::uint64_t>::max());
    // The compressor is built from the set by reference and owns no part of it before the cache keeps it.
    cache.promote(key, FrameCompressor(cache.dictionaries(), dictionary.id, settings));
    ASSERT_EQ(cache.size(), 1U);
    std::optional<FrameCompressor> taken = cache.take(key);
    ASSERT_TRUE(taken.has_value());
    cache = ContextCache(shared_set(dictionary), std::numeric_limits<std::uint64_t>::max());
    // The taken context is the set's only owner now.
    EXPECT_FALSE(watch.expired());
    taken.reset();
    EXPECT_TRUE(watch.expired());
}

TEST(RecordV3Writer, AProfileWithAnotherKStartsAFrameOnlyAfterTheCommittedFrameEnds) {
    WriterFixture         fixture(41733);
    const ContainerRules& rules  = fixture.rules;
    const std::uint64_t   window = fixture.settings.window_log;
    const int             level  = fixture.settings.level;
    ASSERT_EQ(fixture.settings.restart_frame_k, 3U);
    // Profiles 0, 1 and 2 differ only in K: 3, 4 and 2.
    ASSERT_EQ(fixture.table.intern(streamed_profile_of(fixture.dictionary.id, window, level, 4), rules), 1ULL);
    ASSERT_EQ(fixture.table.intern(streamed_profile_of(fixture.dictionary.id, window, level, 2), rules), 2ULL);

    const std::vector<std::string> bodies = frame_bodies(rules, 4);
    const auto held_with_k = [&](std::uint64_t k) {
        const std::vector<std::string> first(bodies.begin(), bodies.begin() + static_cast<std::ptrdiff_t>(k));
        return compress_frame(*fixture.dictionaries, fixture.dictionary.id, CodecSettings{level, window, k}, first);
    };
    const CompressedFrame held3 = held_with_k(3);
    const CompressedFrame held4 = held_with_k(4);
    const CompressedFrame held2 = held_with_k(2);
    ASSERT_TRUE(held3.ended && held4.ended && held2.ended);

    for (const std::uint64_t budget : {fixture.memory * 64, std::uint64_t{0}}) {
        SCOPED_TRACE("budget " + std::to_string(budget));
        ContextCache             cache(fixture.dictionaries, budget);
        std::vector<std::string> loaded;
        std::size_t              calls = 0;
        const auto               load  = [&calls, &loaded]() {
            ++calls;
            return loaded;
        };
        std::vector<Segment> segments;
        // Writes the segment after the committed (sequence, index, profile), or a stream's first segment, under
        // `profile`, with the frame's committed bodies for a re-feed, and promotes it.
        const auto write = [&](std::optional<std::uint64_t> sequence, std::optional<std::uint64_t> index,
                               std::optional<std::uint64_t> committed_profile, std::uint64_t profile,
                               std::uint64_t position) {
            loaded = std::vector<std::string>(bodies.begin(), bodies.begin() + static_cast<std::ptrdiff_t>(position));
            StreamWriteHandle handle = write_streamed_segment(cache, fixture.table, rules, "stream", "head", sequence,
                                                              index, committed_profile, profile, load,
                                                              streamed_entries(position));
            EXPECT_EQ(handle.index_in_frame(), position);
            segments.push_back(handle.segment());
            handle.promote(committed_position(handle));
        };
        const auto refused = [&](std::uint64_t sequence, std::uint64_t index, std::uint64_t committed_profile,
                                 std::uint64_t profile) {
            const std::size_t calls_before = calls;
            const std::size_t takes_before = cache.hit_count() + cache.miss_count();
            const std::size_t held_before  = cache.size();
            expect_refusal(
                [&] {
                    (void)write_streamed_segment(cache, fixture.table, rules, "stream", "head", sequence, index,
                                                 committed_profile, profile, load, streamed_entries(index + 1));
                },
                RecordV3ErrorCode::FrameBroken);
            EXPECT_EQ(calls, calls_before);
            EXPECT_EQ(cache.hit_count() + cache.miss_count(), takes_before);
            EXPECT_EQ(cache.size(), held_before);
        };

        // A frame under profile 0 (K 3): sequences 0 to 2.
        write(std::nullopt, std::nullopt, std::nullopt, 0, 0);
        write(0, 0, 0, 0, 1);
        write(1, 1, 0, 0, 2);
        // Its K ended it, so the next segment starts a frame under profile 1 (K 4): sequences 3 to 6.
        write(2, 2, 0, 1, 0);
        write(3, 0, 1, 1, 1);
        // Mid-frame, a profile with another K is refused, whether its K is smaller or larger.
        refused(4, 1, 1, 0);
        refused(4, 1, 1, 2);
        write(4, 1, 1, 1, 2);
        // A K that the committed index already reaches does not end the frame either.
        refused(5, 2, 1, 2);
        write(5, 2, 1, 1, 3);
        // Profile 1's K ended the frame, so profile 2 (K 2) starts one: sequences 7 and 8.
        write(6, 3, 1, 2, 0);
        write(7, 0, 2, 2, 1);
        EXPECT_EQ(calls, budget == 0 ? 6U : 0U);
        EXPECT_EQ(cache.size(), 0U);

        ASSERT_EQ(segments.size(), 9U);
        const std::vector<std::pair<std::size_t, const CompressedFrame*>> frames{{0, &held3}, {3, &held4}, {7, &held2}};
        for (const auto& [start, held] : frames) {
            for (std::size_t position = 0; position < held->stored.size(); ++position) {
                EXPECT_EQ(segments[start + position].body, held->stored[position]);
                const std::span<const Segment> prefix(segments.data() + start, position + 1);
                const DecodedSegment decoded =
                    decode_streamed_segment(*fixture.dictionaries, prefix, position, fixture.table, rules);
                EXPECT_EQ(decoded.entries, streamed_entries(position));
            }
        }
    }
}

TEST(RecordV3Writer, AStreamMovesFromCodecZeroToTheStreamedCodec) {
    WriterFixture         fixture(41734);
    const ContainerRules& rules = fixture.rules;
    // Profile 1 is of the uncompressed construction, so a segment under it leaves no streamed frame open.
    ASSERT_EQ(fixture.table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 4ULL}, rules), 1ULL);
    ASSERT_EQ(fixture.settings.restart_frame_k, 3U);

    const std::vector<std::string> bodies = frame_bodies(rules, 3);
    const CompressedFrame          held =
        compress_frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings, bodies);
    ASSERT_TRUE(held.ended);

    // The codec 0 segment is at sequence 4. Its index in the frame has no frame to bound it.
    for (const std::uint64_t committed_index : {std::uint64_t{0}, std::uint64_t{1}, std::uint64_t{7}}) {
        for (const std::uint64_t budget : {fixture.memory * 8, std::uint64_t{0}}) {
            SCOPED_TRACE("committed index " + std::to_string(committed_index) + ", budget " + std::to_string(budget));
            ContextCache             cache(fixture.dictionaries, budget);
            std::size_t              calls = 0;
            std::vector<std::string> loaded;
            const auto               load = [&calls, &loaded]() {
                ++calls;
                return loaded;
            };
            // The cache holds a context for the stream at the codec 0 segment's position: it is no frame's.
            cache.promote(StreamContextKey{"stream", StreamPosition{4, "head"}},
                          FrameCompressor(cache.dictionaries(), fixture.dictionary.id, fixture.settings));
            ASSERT_EQ(cache.size(), budget == 0 ? 0U : 1U);

            std::vector<Segment> segments;
            // Writes the segment after the committed (sequence, index, profile) under profile 0.
            const auto write = [&](std::uint64_t sequence, std::uint64_t index, std::uint64_t committed_profile,
                                   std::uint64_t position) {
                loaded = std::vector<std::string>(bodies.begin(),
                                                  bodies.begin() + static_cast<std::ptrdiff_t>(position));
                StreamWriteHandle handle = write_streamed_segment(cache, fixture.table, rules, "stream", "head",
                                                                  sequence, index, committed_profile, 0, load,
                                                                  streamed_entries(position));
                EXPECT_EQ(handle.index_in_frame(), position);
                EXPECT_EQ(handle.sequence(), sequence + 1);
                EXPECT_EQ(handle.segment().body, held.stored[position]);
                EXPECT_EQ(decode_segment_header(handle.segment().header).index_in_frame, position);
                segments.push_back(handle.segment());
                handle.promote(committed_position(handle));
            };

            write(4, committed_index, 1, 0);
            // A frame start destroys what the stream's cache entry held, takes nothing and asks for no body.
            EXPECT_EQ(calls, 0U);
            EXPECT_EQ(cache.hit_count() + cache.miss_count(), 0U);
            write(5, 0, 0, 1);
            write(6, 1, 0, 2);
            EXPECT_EQ(cache.size(), 0U);
            EXPECT_EQ(calls, budget == 0 ? 2U : 0U);

            ASSERT_EQ(segments.size(), 3U);
            for (std::uint64_t target = 0; target < segments.size(); ++target) {
                const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
                EXPECT_EQ(decode_streamed_segment(*fixture.dictionaries, prefix, target, fixture.table, rules).entries,
                          streamed_entries(target));
            }
        }
    }
}

TEST(RecordV3Writer, AWriteAfterACodecZeroSegmentIsRefusedUnderAProfileThatIsNotStreamed) {
    WriterFixture         fixture(41735);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;
    ASSERT_EQ(fixture.table.intern(CodecProfile{1, 1, 0, std::nullopt, std::nullopt, std::nullopt, 4ULL}, rules), 1ULL);

    std::size_t calls = 0;
    const auto  load  = [&calls]() {
        ++calls;
        return std::vector<std::string>{};
    };
    // Profile 1 is codec 0, and no profile has the id 2.
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, fixture.table, rules, "stream", "head", std::uint64_t{0},
                                         std::uint64_t{0}, std::uint64_t{1}, 1, load, streamed_entries(1));
        },
        RecordV3ErrorCode::CodecUnavailable);
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, fixture.table, rules, "stream", "head", std::uint64_t{0},
                                         std::uint64_t{0}, std::uint64_t{2}, 0, load, streamed_entries(1));
        },
        RecordV3ErrorCode::UnknownProfile);
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(cache.hit_count() + cache.miss_count(), 0U);
}

TEST(RecordV3Writer, AWriteAfterAStreamedSegmentWhoseProfileDeclaresZeroKIsRefused) {
    WriterFixture         fixture(41736);
    ContextCache          cache(fixture.dictionaries, fixture.memory * 8);
    const ContainerRules& rules = fixture.rules;
    // A stored table is read back without the check of the values a frame is written with, so K may be 0 in it.
    CodecProfile zero_k = fixture.table.at(0);
    zero_k.restart_frame_k = 0;
    const CodecProfileTable restored = CodecProfileTable::restore({fixture.table.at(0), zero_k}, rules);

    std::size_t calls = 0;
    const auto  load  = [&calls]() {
        ++calls;
        return std::vector<std::string>{};
    };
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, restored, rules, "stream", "head", std::uint64_t{0},
                                         std::uint64_t{0}, std::uint64_t{1}, 0, load, streamed_entries(1));
        },
        RecordV3ErrorCode::BadProfile);
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(cache.hit_count() + cache.miss_count(), 0U);
}

TEST(RecordV3Writer, AWriteUnderARestoredProfileOfAnOlderFieldTableVersionIsRefused) {
    WriterFixture fixture(41737);
    // Profile 0 of the fixture is of field table version 1. A build that reads 1 and 2 and writes 2 restores it: the
    // profile is read, and is not written under.
    const ContainerRules rules_two = streamed_rules_writing(2);
    CodecProfileTable    restored  = CodecProfileTable::restore({fixture.table.at(0)}, rules_two);
    expect_every_write_under_profile_0_refused(fixture, restored, rules_two, RecordV3ErrorCode::UnknownFieldTableVersion);
    EXPECT_EQ(restored.profiles().size(), 1U);

    // The refusal of the profile comes before every other refusal of the call, so a call that the writer's own checks
    // would refuse for another reason is refused for the profile: by the code, not only by what was left untouched.
    {
        ContextCache refusals_cache(fixture.dictionaries, fixture.memory * 8);
        std::size_t  calls = 0;
        const auto   load  = [&calls]() {
            ++calls;
            return std::vector<std::string>{};
        };
        // A committed position stated in part.
        expect_refusal(
            [&] {
                (void)write_streamed_segment(refusals_cache, restored, rules_two, "stream", "head", std::uint64_t{0},
                                             std::nullopt, std::nullopt, 0, load, streamed_entries(1));
            },
            RecordV3ErrorCode::UnknownFieldTableVersion);
        // A committed sequence that has no successor.
        expect_refusal(
            [&] {
                (void)write_streamed_segment(refusals_cache, restored, rules_two, "stream", "head",
                                             std::numeric_limits<std::uint64_t>::max(), std::uint64_t{0},
                                             std::uint64_t{0}, 0, load, streamed_entries(1));
            },
            RecordV3ErrorCode::UnknownFieldTableVersion);
        // A committed segment of a profile the table does not hold.
        expect_refusal(
            [&] {
                (void)write_streamed_segment(refusals_cache, restored, rules_two, "stream", "head", std::uint64_t{0},
                                             std::uint64_t{0}, std::uint64_t{7}, 0, load, streamed_entries(1));
            },
            RecordV3ErrorCode::UnknownFieldTableVersion);
        EXPECT_EQ(calls, 0U);
        EXPECT_EQ(refusals_cache.hit_count() + refusals_cache.miss_count(), 0U);
    }

    // Control: a profile of the write version in the same table is written under and read back, by each entry point;
    // the refusals above are not those of the fixture.
    CodecProfile current       = restored.at(0);
    current.field_table_version = 2;
    ASSERT_EQ(restored.intern(current, rules_two), 1ULL);
    const std::vector<Segment>     held   = written_segments(fixture, 2);
    const std::vector<std::string> bodies = frame_bodies(fixture.rules, 2);
    const auto                     load   = [&bodies]() { return std::vector<std::string>{bodies[0]}; };
    ContextCache                   cache(fixture.dictionaries, fixture.memory * 8);
    StreamWriteHandle first = write_streamed_segment(cache, restored, rules_two, "stream", "head", std::nullopt,
                                                     std::nullopt, std::nullopt, 1, load, streamed_entries(0));
    EXPECT_EQ(first.segment().body, held[0].body);
    first.promote(committed_position(first));
    StreamWriteHandle second = write_streamed_segment(cache, restored, rules_two, "stream", "head",
                                                      std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{1}, 1, load,
                                                      streamed_entries(1));
    EXPECT_EQ(second.segment().body, held[1].body);
    const std::vector<Segment> segments{first.segment(), second.segment()};
    for (std::uint64_t target = 0; target < 2; ++target) {
        const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
        const DecodedSegment decoded = decode_streamed_segment(*fixture.dictionaries, prefix, target, restored, rules_two);
        EXPECT_EQ(decoded.header.profile_id, 1ULL);
        EXPECT_EQ(decoded.entries, streamed_entries(target));
    }
    FrameCompressor frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings);
    EXPECT_EQ(encode_streamed_segment(frame, 1, 0, streamed_entries(0), restored, rules_two).body, held[0].body);
}

TEST(RecordV3Writer, AWriteUnderACodecTheRulesDeclareAsDecodedButNotEncodedIsRefused) {
    WriterFixture  fixture(41738);
    ContainerRules decode_only = streamed_rules();
    for (auto& declaration : decode_only.codecs) {
        if (declaration.construction == CodecConstruction::StreamedZstd) {
            declaration.encodes = false;
        }
    }
    CodecProfileTable restored = CodecProfileTable::restore({fixture.table.at(0)}, decode_only);
    expect_every_write_under_profile_0_refused(fixture, restored, decode_only, RecordV3ErrorCode::CodecUnavailable);

    // Control: the same table under the fixture's rules, which declare the construction as encoded.
    const std::vector<Segment>     held   = written_segments(fixture, 2);
    const std::vector<std::string> bodies = frame_bodies(fixture.rules, 2);
    const auto                     load   = [&bodies]() { return std::vector<std::string>{bodies[0]}; };
    ContextCache                   cache(fixture.dictionaries, fixture.memory * 8);
    StreamWriteHandle              first = write_streamed_segment(cache, restored, fixture.rules, "stream", "head",
                                                                  std::nullopt, std::nullopt, std::nullopt, 0, load,
                                                                  streamed_entries(0));
    EXPECT_EQ(first.segment(), held[0]);
    FrameCompressor frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings);
    EXPECT_EQ(encode_streamed_segment(frame, 0, 0, streamed_entries(0), restored, fixture.rules), held[0]);
}

TEST(RecordV3Writer, AWriteUnderAContainerVersionTheRulesDoNotDeclareIsRefused) {
    // The rules list the container versions this code reads and writes, and name no separate write version: a profile
    // is written under when its container version is declared, as intern takes it.
    WriterFixture  fixture(41739);
    ContainerRules both_versions = streamed_rules();
    both_versions.container_versions = {1, 2};
    CodecProfile second_version      = fixture.table.at(0);
    second_version.container_version = 2;
    CodecProfileTable table;
    ASSERT_EQ(table.intern(fixture.table.at(0), both_versions), 0ULL);
    ASSERT_EQ(table.intern(second_version, both_versions), 1ULL);

    std::size_t calls = 0;
    const auto  load  = [&calls]() {
        ++calls;
        return std::vector<std::string>{};
    };
    ContextCache cache(fixture.dictionaries, fixture.memory * 8);
    expect_refusal(
        [&] {
            (void)write_streamed_segment(cache, table, fixture.rules, "stream", "head", std::nullopt, std::nullopt,
                                         std::nullopt, 1, load, streamed_entries(0));
        },
        RecordV3ErrorCode::UnknownContainerVersion);
    EXPECT_EQ(calls, 0U);
    EXPECT_EQ(cache.hit_count() + cache.miss_count(), 0U);
    EXPECT_EQ(cache.size(), 0U);
    FrameCompressor frame(*fixture.dictionaries, fixture.dictionary.id, fixture.settings);
    expect_refusal([&] { (void)encode_streamed_segment(frame, 1, 0, streamed_entries(0), table, fixture.rules); },
                   RecordV3ErrorCode::UnknownContainerVersion);
    EXPECT_EQ(frame.position(), 0U);
    EXPECT_EQ(frame.compression_call_count(), 0U);

    // Control: rules that declare both versions write under either profile.
    StreamWriteHandle handle = write_streamed_segment(cache, table, both_versions, "stream", "head", std::nullopt,
                                                      std::nullopt, std::nullopt, 1, load, streamed_entries(0));
    EXPECT_EQ(handle.index_in_frame(), 0U);
    EXPECT_EQ(encode_streamed_segment(frame, 1, 0, streamed_entries(0), table, both_versions).body,
              handle.segment().body);
}

TEST(RecordV3Container, TheDeclaredRulesEncodeAndDecodeTheStreamedCodecInABuildWithTheLibrary) {
    const ContainerRules rules = container_rules(1u << 20, 4);
    const auto           streamed = std::find_if(rules.codecs.begin(), rules.codecs.end(), [](const auto& codec) {
        return codec.construction == neograph::program::detail::record_v3::CodecConstruction::StreamedZstd;
    });
    ASSERT_NE(streamed, rules.codecs.end());
    EXPECT_TRUE(streamed->encodes);
    EXPECT_TRUE(streamed->decodes);

    const CodecProfile profile{rules.container_versions.front(), rules.write_field_table_version, streamed->id,
                               std::uint64_t{7}, static_cast<std::uint64_t>(smallest_window_log()), std::int64_t{3},
                               std::uint64_t{4}};
    CodecProfileTable table;
    EXPECT_EQ(table.intern(profile, rules), 0ULL);
    EXPECT_EQ(CodecProfileTable::restore({profile}, rules).at(0), profile);
}

TEST(RecordV3Container, EncodingRefusesACompressorWithAnotherKThanTheProfiles) {
    const TestDictionary dictionary = trained(41426);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};
    CodecProfileTable    table;
    ASSERT_EQ(table.intern(streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k + 1),
                           rules),
              0ULL);

    FrameCompressor frame(dictionaries, dictionary.id, settings);
    expect_refusal([&] { (void)encode_streamed_segment(frame, 0, 0, streamed_entries(0), table, rules); },
                   RecordV3ErrorCode::BadProfile);
    EXPECT_TRUE(frame.usable());
    EXPECT_EQ(frame.position(), 0U);
    EXPECT_EQ(frame.compression_call_count(), 0U);
    EXPECT_FALSE(frame.frame_profile().has_value());
}

TEST(RecordV3Container, DecodingIgnoresTheProfilesK) {
    const TestDictionary dictionary = trained(41427);
    DictionarySet        dictionaries;
    add(dictionaries, dictionary);
    const ContainerRules rules  = streamed_rules();
    const std::uint64_t  window = static_cast<std::uint64_t>(smallest_window_log());
    const CodecSettings  settings{3, window, 3};
    CodecProfileTable    written;
    ASSERT_EQ(written.intern(streamed_profile_of(dictionary.id, window, settings.level, settings.restart_frame_k),
                             rules),
              0ULL);
    FrameCompressor      frame(dictionaries, dictionary.id, settings);
    std::vector<Segment> segments;
    for (std::uint64_t index = 0; index < settings.restart_frame_k; ++index) {
        segments.push_back(encode_streamed_segment(frame, 0, index, streamed_entries(index), written, rules));
    }

    // The sizes a table can be restored with: a stored 0 and sizes up to the rules' bound, which no read uses.
    for (const std::uint64_t k : {std::uint64_t{0}, std::uint64_t{1}, settings.restart_frame_k + 1,
                                  rules.max_restart_frame_k}) {
        SCOPED_TRACE("K " + std::to_string(k));
        CodecProfile stored    = written.at(0);
        stored.restart_frame_k = k;
        const CodecProfileTable restored = CodecProfileTable::restore({stored}, rules);
        for (std::uint64_t target = 0; target < settings.restart_frame_k; ++target) {
            const std::span<const Segment> prefix(segments.data(), static_cast<std::size_t>(target) + 1);
            EXPECT_EQ(decode_streamed_segment(dictionaries, prefix, target, restored, rules).entries,
                      streamed_entries(target));
        }
    }
    // A size above the bound the rules accept is refused when the table is restored, so no read sees it.
    CodecProfile above    = written.at(0);
    above.restart_frame_k = rules.max_restart_frame_k + 1;
    expect_refusal([&] { (void)CodecProfileTable::restore({above}, rules); }, RecordV3ErrorCode::BadProfile);
}

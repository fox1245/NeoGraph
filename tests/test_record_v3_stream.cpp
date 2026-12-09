#include "fixtures/record_v3_cases.h"
#include "record_v3_cbor.h"
#include "record_v3_error.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "record_v3_stream.h"
#include "record_v3_tuple.h"
#include "record_v3_typed.h"

#include "../src/core/canonical_json.h"
#include "../src/core/sha256.h"

#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)
#define ZDICT_STATIC_LINKING_ONLY
#include "record_v3_codec.h"
#include "record_v3_dictionary.h"

#include <zdict.h>
#include <zstd.h>
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::detail::record_v3 {
namespace {

using neograph::json;

constexpr RecordLimits kLimits{300};

template <typename Fn>
void expect_refusal(Fn&& fn, RecordV3ErrorCode expected, std::string_view context = {}) {
    try {
        fn();
        ADD_FAILURE() << "expected a RecordV3Error " << to_string(expected) << " " << context;
    } catch (const RecordV3Error& error) {
        EXPECT_EQ(error.code(), expected) << context << ": " << error.what();
    } catch (...) {
        ADD_FAILURE() << "expected a RecordV3Error, got another exception " << context;
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// The source: stored segments in a map, and a record of what was asked for.
// ---------------------------------------------------------------------------------------------------------------------

class MemorySource final : public SegmentSource {
public:
    std::map<SegmentKey, StoredSegment> held;
    std::vector<SegmentKey>             requested;  // every key asked for, in order
    std::size_t                         calls = 0;  // round trips
    bool                                drop_last_answer = false;

    std::vector<std::optional<StoredSegment>> fetch(std::span<const SegmentKey> keys) override {
        ++calls;
        std::vector<std::optional<StoredSegment>> out;
        for (const SegmentKey& key : keys) {
            requested.push_back(key);
            const auto at = held.find(key);
            if (at == held.end()) {
                out.push_back(std::nullopt);
            } else {
                out.push_back(at->second);
            }
        }
        if (drop_last_answer && !out.empty()) {
            out.pop_back();
        }
        return out;
    }

    void reset_counters() {
        requested.clear();
        calls = 0;
    }

    [[nodiscard]] std::vector<SegmentKey> sorted_requests() const {
        std::vector<SegmentKey> keys = requested;
        std::sort(keys.begin(), keys.end());
        return keys;
    }
};

// ---------------------------------------------------------------------------------------------------------------------
// The writer side: the product's own encoders, in the scopes a writer gives them.
// ---------------------------------------------------------------------------------------------------------------------

struct CodecChoice {
    bool          streamed = false;
    std::uint64_t k = 1;  // the restart frame size the writer uses; a streamed profile declares it
};

std::string codec_name(const CodecChoice& choice) {
    return std::string(choice.streamed ? "streamed" : "none") + "_k" + std::to_string(choice.k);
}

#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)

std::string sha256_lower_hex(std::string_view bytes) {
    const auto digest = neograph::detail::sha256_digest(bytes);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (const std::uint8_t byte : digest) {
        out.push_back(kHex[byte >> 4u]);
        out.push_back(kHex[byte & 0x0fu]);
    }
    return out;
}

// A dictionary trained on small event-shaped samples; the frames the tests write are small.
const std::vector<std::uint8_t>& trained_dictionary_bytes(std::uint32_t id) {
    static const std::vector<std::uint8_t> bytes = [id] {
        std::string                buffer;
        std::vector<std::size_t>   sizes;
        for (std::size_t i = 0; i < 96; ++i) {
            const std::string sample = "{\"format\":\"neograph-program-event\",\"version\":2,\"seq\":" +
                                       std::to_string(i) + ",\"run_id\":\"run-" + std::to_string(i % 17) +
                                       "\",\"payload\":{\"node\":\"worker_" + std::to_string(i % 5) +
                                       "\",\"attempt\":1,\"tokens\":" + std::to_string(120 + (i * 37) % 400) + "}}";
            sizes.push_back(sample.size());
            buffer.append(sample);
        }
        ZDICT_fastCover_params_t parameters{};
        parameters.d                         = 8;
        parameters.steps                     = 4;
        parameters.f                         = 20;
        parameters.accel                     = 1;
        parameters.nbThreads                 = 1;
        parameters.zParams.compressionLevel  = 3;
        parameters.zParams.notificationLevel = 0;
        parameters.zParams.dictID            = id;
        std::vector<std::uint8_t> dictionary(2048);
        const std::size_t size = ZDICT_optimizeTrainFromBuffer_fastCover(
            dictionary.data(), dictionary.size(), buffer.data(), sizes.data(), static_cast<unsigned>(sizes.size()),
            &parameters);
        if (ZDICT_isError(size)) {
            throw std::runtime_error("dictionary training failed");
        }
        dictionary.resize(size);
        return dictionary;
    }();
    return bytes;
}

constexpr std::uint32_t kDictionaryId = 4242;
constexpr int           kLevel = 3;
constexpr std::uint64_t kWindowLog = 17;

#endif

// What the test knows of a stream, apart from the stored segments: the frame compressor of the open streamed frame, and
// what a later segment may reference by the entries' own texts, kept for the one test that compares the product's writer
// scope with an independent account of it (see Harness::model_scope).
struct StreamState {
    std::optional<StreamHead>    head;
    std::optional<std::uint64_t> last_index;
    std::uint64_t                last_sequence = 0;
    std::vector<VisibleEntry>    first_segment;
    std::vector<VisibleEntry>    frame_prefix;
#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)
    std::optional<FrameCompressor> frame;
    std::optional<FrameCompressor> frame_damaged;
#endif
};

struct Spec {
    StreamKind    kind;
    std::uint64_t subject;
};

struct WrittenTxn {
    std::vector<SegmentKey>                    keys;
    std::vector<StreamScope>                   scopes;   // the scope the writer encoded each segment in
    std::vector<std::uint64_t>                 indexes;  // the index in its frame each segment was written at
    std::vector<std::vector<SegmentEntry>>     entries;
    std::vector<std::vector<std::string>>      texts;    // each segment's entries rebuilt by the transaction's decoder
    std::vector<std::vector<TransactionPeer>>  peers;
};

using Fill = std::function<void(TransactionEncoder&, const std::vector<std::size_t>&)>;

class Harness {
public:
    explicit Harness(CodecChoice choice) : choice_(choice), rules_(container_rules(1u << 24, 300)) {
        profile_none_ = profiles_.intern(
            CodecProfile{rules_.container_versions.front(), rules_.write_field_table_version, 0, std::nullopt,
                         std::nullopt, std::nullopt, choice.k},
            rules_);
#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)
        const auto& bytes = trained_dictionary_bytes(kDictionaryId);
        const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        dictionaries_.add(DictionaryEntry{kDictionaryId, sha256_lower_hex(text), bytes.size()}, text);
        profile_streamed_ = profiles_.intern(
            CodecProfile{rules_.container_versions.front(), rules_.write_field_table_version, 1, kDictionaryId,
                         kWindowLog, std::int64_t{kLevel}, choice.k},
            rules_);
#endif
    }

    [[nodiscard]] StreamReadEnv env() {
#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)
        return StreamReadEnv(profiles_, rules_, &dictionaries_);
#else
        return StreamReadEnv(profiles_, rules_);
#endif
    }

    MemorySource      source;
    CodecChoice       choice_;
    ContainerRules    rules_;
    CodecProfileTable profiles_;
    /// A hook that may change the entries of the segment at `sequence` of any stream. The changed segments are stored in
    /// `damaged`, beside the unchanged ones in `source`: a writer's scope is built from `source`, which holds what was
    /// written, and a reader is given `damaged`.
    std::function<void(const Spec&, std::uint64_t, std::vector<SegmentEntry>&)> tamper_entries;
    MemorySource damaged;

    /// The profile the harness writes under.
    [[nodiscard]] std::uint64_t write_profile() const {
#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)
        if (choice_.streamed) {
            return profile_streamed_;
        }
#endif
        return profile_none_;
    }
    [[nodiscard]] std::uint64_t none_profile() const { return profile_none_; }

    /// The product's scope for the next segment of the stream, written under the harness profile.
    WriteScope write_scope(const Spec& spec, bool starts_frame = false) {
        return build_write_scope(env(), source, spec.kind, spec.subject, streams_[{spec.kind, spec.subject}].head,
                                 write_profile(), starts_frame);
    }

    /// As write_scope, in `env` (which may count the checks), and as checked runs.
    WriteScope write_scope_in(const StreamReadEnv& env, const Spec& spec, bool starts_frame = false) {
        return build_write_scope(env, source, spec.kind, spec.subject, streams_[{spec.kind, spec.subject}].head,
                                 write_profile(), starts_frame);
    }
    CheckedWriteScope write_state_in(const StreamReadEnv& env, const Spec& spec, bool starts_frame = false) {
        return build_write_state(env, source, spec.kind, spec.subject, streams_[{spec.kind, spec.subject}].head,
                                 write_profile(), starts_frame);
    }
    [[nodiscard]] std::optional<StreamHead> head_of(const Spec& spec) { return streams_[{spec.kind, spec.subject}].head; }

    /// The scope the next segment of the stream is encoded in.
    StreamScope next_scope(const Spec& spec, bool starts_frame = false) {
        return write_scope(spec, starts_frame).scope;
    }

    /// The independent account of the same scope: the entries that have an id, with the texts the test knows. It is
    /// right for a stream whose entries all rebuild without a peer.
    StreamScope model_scope(const Spec& spec, bool starts_frame = false) {
        StreamState&        state = streams_[{spec.kind, spec.subject}];
        const std::uint64_t sequence = state.last_sequence + 1;
        const std::uint64_t index = next_index_in_frame(state.last_index, choice_.k, starts_frame);
        StreamScope scope;
        scope.kind = spec.kind;
        scope.sequence = sequence;
        if (sequence != 1) {
            scope.first_segment = state.first_segment;
        }
        if (index != 0) {
            scope.frame_prefix = state.frame_prefix;
        }
        return scope;
    }

    /// Writes one transaction: one segment per spec, encoded by the product's encoder in the product's writer scopes,
    /// stored under the codec of the choice.
    WrittenTxn txn(const std::vector<Spec>& specs, const Fill& fill, bool starts_frame = false) {
        TransactionEncoder       encoder(kLimits);
        std::vector<std::size_t> segments;
        WrittenTxn               out;
        for (const Spec& spec : specs) {
            WriteScope written = write_scope(spec, starts_frame);
            out.keys.push_back(SegmentKey{spec.kind, spec.subject, written.sequence});
            out.scopes.push_back(written.scope);
            out.indexes.push_back(written.index_in_frame);
            segments.push_back(encoder.add_segment(std::move(written.scope)));
        }
        fill(encoder, segments);
        out.entries = encoder.finish();

        TransactionDecoder model(kLimits);
        for (std::size_t s = 0; s < segments.size(); ++s) {
            (void)model.add_segment(encoder.scope(s), out.entries[s], encoder.peers(s));
        }
        for (std::size_t s = 0; s < segments.size(); ++s) {
            out.texts.push_back(model.rebuild_segment(s));
            std::vector<TransactionPeer> peers;
            for (const std::size_t peer : encoder.peers(s)) {
                peers.push_back(TransactionPeer{specs[peer].kind, specs[peer].subject, out.keys[peer].sequence});
            }
            out.peers.push_back(std::move(peers));
        }
        for (std::size_t s = 0; s < segments.size(); ++s) {
            store(specs[s], out.keys[s].sequence, out.indexes[s], out.entries[s], out.texts[s], out.peers[s]);
        }
        return out;
    }

    [[nodiscard]] std::uint64_t head(const Spec& spec) { return streams_[{spec.kind, spec.subject}].last_sequence; }

private:
    void store(const Spec& spec, std::uint64_t sequence, std::uint64_t index, std::vector<SegmentEntry> entries,
               const std::vector<std::string>& texts, const std::vector<TransactionPeer>& peers) {
        StreamState& state = streams_[{spec.kind, spec.subject}];
        // The texts of the entries as the transaction knows them, kept before a test changes what is stored.
        std::vector<VisibleEntry> visible;
        for (std::size_t j = 0; j < entries.size(); ++j) {
            if (!entries[j].own_id.has_value()) {
                continue;
            }
            visible.push_back(VisibleEntry{sequence, static_cast<std::uint32_t>(entries[j].format_code),
                                           static_cast<std::uint32_t>(entries[j].storage_schema_version),
                                           *entries[j].own_id, texts[j]});
        }
        const auto encode = [&](const std::vector<SegmentEntry>& to_encode,
                                [[maybe_unused]] auto& frame_slot) -> Segment {
#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)
            if (choice_.streamed) {
                if (index == 0) {
                    frame_slot.emplace(dictionaries_, kDictionaryId, CodecSettings{kLevel, kWindowLog, choice_.k});
                }
                return encode_streamed_segment(*frame_slot, profile_streamed_, index, to_encode, profiles_, rules_);
            }
#endif
            return encode_segment(profile_none_, index, to_encode, profiles_, rules_);
        };

        StoredSegment stored;
        stored.key = SegmentKey{spec.kind, spec.subject, sequence};
#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)
        stored.segment = encode(entries, state.frame);
#else
        int unused = 0;
        stored.segment = encode(entries, unused);
#endif
        if (!peers.empty()) {
            stored.peers = encode_transaction_peers(peers);
        }
        state.head = StreamHead{sequence, decode_segment_header(stored.segment.header)};
        if (tamper_entries) {
            std::vector<SegmentEntry> changed = entries;
            tamper_entries(spec, sequence, changed);
            StoredSegment copy = stored;
#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)
            copy.segment = encode(changed, state.frame_damaged);
#else
            int unused_damaged = 0;
            copy.segment = encode(changed, unused_damaged);
#endif
            damaged.held[copy.key] = std::move(copy);
        } else {
            damaged.held[stored.key] = stored;
        }
        source.held[stored.key] = std::move(stored);

        if (index == 0) {
            state.frame_prefix.clear();
        }
        if (sequence == 1) {
            state.first_segment = visible;
        }
        state.frame_prefix.insert(state.frame_prefix.end(), visible.begin(), visible.end());
        state.last_sequence = sequence;
        state.last_index = index;
    }

    std::map<std::pair<StreamKind, std::uint64_t>, StreamState> streams_;
    std::uint64_t                                               profile_none_ = 0;
#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)
    DictionarySet dictionaries_;
    std::uint64_t profile_streamed_ = 0;
#endif
};

// ---------------------------------------------------------------------------------------------------------------------
// The records the streams hold.
// ---------------------------------------------------------------------------------------------------------------------

std::string event_text(std::uint64_t sequence) {
    for (const auto& [name, event] : record_v3_cases::events()) {
        if (name == "terminal") {
            return record_v3_cases::crafted(event.serialize_canonical(), [&](json& v) { v["sequence"] = sequence; });
        }
    }
    ADD_FAILURE() << "no terminal event fixture";
    return {};
}

std::string lineage_head_text(std::uint64_t updated_at_ms) {
    const auto lineage = record_v3_cases::generation_and_lineage().second;
    return record_v3_cases::crafted(lineage.serialize_canonical(), [&](json& v) { v["updated_at_ms"] = updated_at_ms; });
}

std::string result_text(const std::string& child) {
    return record_v3_cases::relation_child_result(child).serialize_canonical();
}

std::string run_record_ended_by(const std::string& child) {
    return record_v3_cases::crafted(record_v3_cases::run_record(record_v3_cases::first_journal()).serialize_canonical(),
                                    [&](json& v) { v["terminal_result"] = json::parse(result_text(child)); });
}

constexpr Spec kRun{StreamKind::Run, 7};
constexpr std::uint64_t kRunSegments = 11;

// What segment `n` of the run stream holds: the first the run invocation and the result of child-1; the fifth the result
// of child-2; the sixth a run record ended by child-2 (named from the frame prefix, or restated when the frame does not
// hold it); the ninth one ended by child-1 (named from the first segment); every segment one event.
Fill run_fill(std::uint64_t n) {
    return [n](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
        if (n == 1) {
            (void)encoder.add_record(s[0], record_v3_cases::invocation().serialize_canonical());
            (void)encoder.add_record(s[0], result_text("child-1"));
        }
        (void)encoder.add_record(s[0], event_text(n));
        if (n == 5) {
            (void)encoder.add_record(s[0], result_text("child-2"));
        }
        if (n == 6) {
            (void)encoder.add_record(s[0], run_record_ended_by("child-2"));
        }
        if (n == 9) {
            (void)encoder.add_record(s[0], run_record_ended_by("child-1"));
        }
    };
}

std::vector<WrittenTxn> write_run_stream(Harness& harness, std::uint64_t segments = kRunSegments) {
    std::vector<WrittenTxn> written;
    for (std::uint64_t n = 1; n <= segments; ++n) {
        written.push_back(harness.txn({kRun}, run_fill(n)));
    }
    return written;
}

// ---------------------------------------------------------------------------------------------------------------------
// Comparisons and expectations.
// ---------------------------------------------------------------------------------------------------------------------

void expect_same_visible(const std::vector<VisibleEntry>& got, const std::vector<VisibleEntry>& want,
                         const std::string& what) {
    ASSERT_EQ(got.size(), want.size()) << what;
    for (std::size_t i = 0; i < got.size(); ++i) {
        EXPECT_EQ(got[i].sequence, want[i].sequence) << what << " entry " << i;
        EXPECT_EQ(got[i].format_code, want[i].format_code) << what << " entry " << i;
        EXPECT_EQ(got[i].storage_schema_version, want[i].storage_schema_version) << what << " entry " << i;
        EXPECT_EQ(got[i].own_id, want[i].own_id) << what << " entry " << i;
        EXPECT_EQ(got[i].text, want[i].text) << what << " entry " << i;
    }
}

void expect_same_scope(const StreamScope& got, const StreamScope& want, const std::string& what) {
    EXPECT_EQ(got.kind, want.kind) << what;
    EXPECT_EQ(got.sequence, want.sequence) << what;
    expect_same_visible(got.first_segment, want.first_segment, what + " first_segment");
    expect_same_visible(got.frame_prefix, want.frame_prefix, what + " frame_prefix");
}

// The keys a read of the segment at `sequence` of a stream whose frames hold k segments needs: its frame from the
// frame start through itself, and the stream's first segment.
std::vector<SegmentKey> keys_of_a_read(const Spec& spec, std::uint64_t sequence, std::uint64_t k) {
    const std::uint64_t index = (sequence - 1) % k;
    const std::uint64_t start = sequence - index;
    std::set<SegmentKey> keys;
    for (std::uint64_t s = start; s <= sequence; ++s) {
        keys.insert(SegmentKey{spec.kind, spec.subject, s});
    }
    keys.insert(SegmentKey{spec.kind, spec.subject, 1});
    return std::vector<SegmentKey>(keys.begin(), keys.end());
}

// ---------------------------------------------------------------------------------------------------------------------
// The matrix: both constructions, restart frames of 1, 2 and 8.
// ---------------------------------------------------------------------------------------------------------------------

std::vector<CodecChoice> codec_choices() {
    std::vector<CodecChoice> choices;
    for (const std::uint64_t k : {1u, 2u, 8u}) {
        choices.push_back(CodecChoice{false, k});
    }
#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)
    for (const std::uint64_t k : {1u, 2u, 8u}) {
        choices.push_back(CodecChoice{true, k});
    }
#endif
    return choices;
}

class RecordV3StreamMatrix : public ::testing::TestWithParam<CodecChoice> {};

INSTANTIATE_TEST_SUITE_P(Codecs, RecordV3StreamMatrix, ::testing::ValuesIn(codec_choices()),
                         [](const ::testing::TestParamInfo<CodecChoice>& info) { return codec_name(info.param); });

TEST_P(RecordV3StreamMatrix, ASegmentDecodesFromItsFrameStartThroughItself) {
    const CodecChoice choice = GetParam();
    Harness           harness(choice);
    (void)write_run_stream(harness);
    const StreamReadEnv env = harness.env();

    for (std::uint64_t k = 1; k <= kRunSegments; ++k) {
        harness.source.reset_counters();
        std::optional<StreamScope> scope;
        ASSERT_NO_THROW(scope = build_scope(env, harness.source, SegmentKey{kRun.kind, kRun.subject, k}))
            << codec_name(choice) << " segment " << k;
        const std::vector<SegmentKey> expected = keys_of_a_read(kRun, k, choice.k);
        EXPECT_EQ(harness.source.sorted_requests(), expected) << codec_name(choice) << " segment " << k;
        // The target first, then everything its frame and its first segment need in one more round trip; a segment at
        // a frame start that is the first segment needs nothing more.
        EXPECT_EQ(harness.source.calls, expected.size() == 1 ? 1u : 2u) << codec_name(choice) << " segment " << k;
    }
}

TEST_P(RecordV3StreamMatrix, AScopeBuiltFromStoredSegmentsEqualsTheScopeTheWriterUsed) {
    const CodecChoice choice = GetParam();
    Harness           harness(choice);
    std::vector<WrittenTxn> written;
    for (std::uint64_t n = 1; n <= kRunSegments; ++n) {
        // The product's writer scope equals the independent account of what the stream's entries make visible.
        const StreamScope model = harness.model_scope(kRun);
        written.push_back(harness.txn({kRun}, run_fill(n)));
        expect_same_scope(written.back().scopes[0], model,
                          codec_name(choice) + " writer scope against the account of the entries, segment " +
                              std::to_string(n));
    }
    const StreamReadEnv env = harness.env();
    for (std::uint64_t k = 1; k <= kRunSegments; ++k) {
        const StreamScope built = build_scope(env, harness.source, SegmentKey{kRun.kind, kRun.subject, k});
        expect_same_scope(built, written[static_cast<std::size_t>(k - 1)].scopes[0],
                          codec_name(choice) + " segment " + std::to_string(k));
    }
}

// The scope of the next segment, asked for before it is written, is the scope build_scope gives it once written; it
// costs one round trip (none for the stream's first segment), and the index it names is the one the segment is stored at.
TEST_P(RecordV3StreamMatrix, TheWriterSideScopeIsTheScopeOfTheSegmentOnceWritten) {
    const CodecChoice choice = GetParam();
    Harness           harness(choice);
    const StreamReadEnv env = harness.env();
    for (std::uint64_t n = 1; n <= kRunSegments; ++n) {
        harness.source.reset_counters();
        const WriteScope ahead = harness.write_scope(kRun);
        EXPECT_EQ(ahead.sequence, n);
        EXPECT_EQ(ahead.index_in_frame, (n - 1) % choice.k) << codec_name(choice) << " segment " << n;
        EXPECT_EQ(harness.source.calls, n == 1 ? 0u : 1u) << codec_name(choice) << " segment " << n;
        // The head's frame from its start, and the first segment, in that one call.
        std::set<SegmentKey> wanted;
        if (n > 1) {
            wanted.insert(SegmentKey{kRun.kind, kRun.subject, 1});
            for (std::uint64_t s = n - ahead.index_in_frame; s < n; ++s) {
                wanted.insert(SegmentKey{kRun.kind, kRun.subject, s});
            }
        }
        EXPECT_EQ(harness.source.sorted_requests(), std::vector<SegmentKey>(wanted.begin(), wanted.end()))
            << codec_name(choice) << " segment " << n;

        const WrittenTxn written = harness.txn({kRun}, run_fill(n));
        expect_same_scope(ahead.scope, written.scopes[0], "the scope asked for ahead, segment " + std::to_string(n));
        EXPECT_EQ(written.indexes[0], ahead.index_in_frame);
        const SegmentKey key{kRun.kind, kRun.subject, n};
        EXPECT_EQ(decode_segment_header(harness.source.held.at(key).segment.header).index_in_frame,
                  ahead.index_in_frame);
        expect_same_scope(ahead.scope, build_scope(env, harness.source, key),
                          "against build_scope once written, " + codec_name(choice) + " segment " + std::to_string(n));
    }
}

TEST_P(RecordV3StreamMatrix, EverySegmentOfTheStreamRebuildsToItsStoredTextsThroughAPointRead) {
    const CodecChoice choice = GetParam();
    Harness           harness(choice);
    const std::vector<WrittenTxn> written = write_run_stream(harness);
    const StreamReadEnv           env = harness.env();
    for (std::uint64_t k = 1; k <= kRunSegments; ++k) {
        harness.source.reset_counters();
        PointRead read = assemble_point_read(env, harness.source, SegmentKey{kRun.kind, kRun.subject, k});
        EXPECT_TRUE(read.peers.empty());
        // Without a peer a point read makes one call for the target and one for the rest of what it needs, if any.
        EXPECT_EQ(harness.source.calls, keys_of_a_read(kRun, k, choice.k).size() > 1 ? 2u : 1u)
            << codec_name(choice) << " segment " << k;
        EXPECT_EQ(read.decoder.rebuild_segment(read.target), written[static_cast<std::size_t>(k - 1)].texts[0])
            << codec_name(choice) << " segment " << k;
    }
}

// Segment 9 holds a run record ended by the result of child-1, which only segment 1 holds: it rebuilds in the built
// scope, and not in a scope without the stream's first segment.
TEST_P(RecordV3StreamMatrix, TheBuiltScopeIsWhatReferencesToEarlierSegmentsResolveIn) {
    const CodecChoice choice = GetParam();
    Harness           harness(choice);
    (void)write_run_stream(harness);
    const StreamReadEnv env = harness.env();

    PointRead read = assemble_point_read(env, harness.source, SegmentKey{kRun.kind, kRun.subject, 9});
    EXPECT_NO_THROW((void)read.decoder.rebuild_segment(read.target));

    std::vector<SegmentEntry> entries;
    for (std::size_t i = 0;; ++i) {
        try {
            entries.push_back(read.decoder.entry(read.target, i));
        } catch (const RecordV3Error&) {
            break;
        }
    }
    StreamScope scope = build_scope(env, harness.source, SegmentKey{kRun.kind, kRun.subject, 9});
    ASSERT_FALSE(scope.first_segment.empty());
    scope.first_segment.clear();
    scope.frame_prefix.clear();
    TransactionDecoder bare(kLimits);
    const std::size_t  at = bare.add_segment(std::move(scope), entries, {});
    expect_refusal([&] { (void)bare.rebuild_segment(at); }, RecordV3ErrorCode::MissingReference, codec_name(choice));
}

// A run-segment point read fetches exactly the one lineage peer its column lists: the target's frame and first segment,
// the peer's frame and first segment, and no other segment.
TEST_P(RecordV3StreamMatrix, ARunSegmentPointReadFetchesExactlyItsLineagePeer) {
    const CodecChoice choice = GetParam();
    Harness           harness(choice);
    constexpr Spec    kLineage{StreamKind::Lineage, 5};
    (void)write_run_stream(harness, 5);
    for (std::uint64_t n = 1; n <= 3; ++n) {
        harness.txn({kLineage}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
            (void)encoder.add_record(s[0], lineage_head_text(100 + n));
        });
    }
    const std::string head_text = lineage_head_text(104);
    const std::string pub_text = record_v3_cases::crafted(
        record_v3_cases::publication_v8_lineage().serialize_canonical(),
        [&](json& v) { v["run_lineage"] = json::parse(head_text); });
    EntryRef root{};
    const WrittenTxn written = harness.txn({kLineage, kRun}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
        (void)encoder.add_record(s[0], head_text);
        root = encoder.add_record_tree(s[1], pub_text, [&](StreamKind kind) -> std::optional<std::size_t> {
            return kind == StreamKind::Lineage ? s[0] : s[1];
        });
    });
    ASSERT_EQ(written.keys[0].sequence, 4u);
    ASSERT_EQ(written.keys[1].sequence, 6u);
    ASSERT_EQ(written.peers[1].size(), 1u);

    const StreamReadEnv env = harness.env();
    harness.source.reset_counters();
    PointRead read = assemble_point_read(env, harness.source, written.keys[1]);

    std::set<SegmentKey> expected;
    for (const SegmentKey& key : keys_of_a_read(kRun, 6, choice.k)) {
        expected.insert(key);
    }
    for (const SegmentKey& key : keys_of_a_read(kLineage, 4, choice.k)) {
        expected.insert(key);
    }
    EXPECT_EQ(harness.source.sorted_requests(), std::vector<SegmentKey>(expected.begin(), expected.end()))
        << codec_name(choice);
    // The calls: the target, then its frame and first segment when there is more than the target; the one peer, then its
    // frame and first segment when there is more than the peer. Up to four.
    const std::size_t target_extra = keys_of_a_read(kRun, 6, choice.k).size() > 1 ? 1 : 0;
    const std::size_t peer_extra = keys_of_a_read(kLineage, 4, choice.k).size() > 1 ? 1 : 0;
    EXPECT_EQ(harness.source.calls, 1 + target_extra + 1 + peer_extra) << codec_name(choice);
    ASSERT_EQ(read.peers.size(), 1u);
    EXPECT_EQ(read.peers[0], (TransactionPeer{StreamKind::Lineage, 5, 4}));
    EXPECT_EQ(read.decoder.rebuild_and_verify(read.target, root.index), pub_text);
    EXPECT_EQ(read.decoder.rebuild_segment(read.target), written.texts[1]);
}

// ---------------------------------------------------------------------------------------------------------------------
// Peers: the column names segments by (kind, subject, sequence), sorted; the decoder takes indexes.
// ---------------------------------------------------------------------------------------------------------------------

// A fork's first publication lists two lineage segments. The encoder names them in the order its tags first named them,
// the column is sorted by subject, and the point read takes each peer into the decoder at the index the column's
// position gives.
struct ForkStore {
    explicit ForkStore(const CodecChoice& choice) : harness(choice) {
        (void)write_run_stream(harness, 2);
        for (std::uint64_t n = 1; n <= 2; ++n) {
            harness.txn({own_stream}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
                (void)encoder.add_record(s[0], lineage_head_text(200 + n));
            });
        }
        harness.txn({source_stream}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
            (void)encoder.add_record(s[0], lineage_head_text(300));
        });
        const json pub = neograph::detail::parse_json_strict(pub_text);
        generation_text = neograph::detail::canonical_json_bytes(pub[std::string("run_generation")]);
        own_head_text = neograph::detail::canonical_json_bytes(pub[std::string("run_lineage")]);
        source_head_text = neograph::detail::canonical_json_bytes(pub[std::string("fork_source_lineage")]);
        written = harness.txn({own_stream, source_stream, kRun},
                              [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
                                  (void)encoder.add_record(s[0], generation_text);
                                  (void)encoder.add_record(s[0], own_head_text);
                                  (void)encoder.add_record(s[1], source_head_text);
                                  encoder_peer_order = {};
                                  root = encoder.add_record_tree(s[2], pub_text,
                                                                 [&](StreamKind kind) -> std::optional<std::size_t> {
                                                                     return kind == StreamKind::Lineage ? s[0] : s[2];
                                                                 });
                                  encoder_peer_order = encoder.peers(s[2]);
                              });
        run_key = written.keys[2];
    }

    Harness                  harness;
    Spec                     own_stream{StreamKind::Lineage, 9};
    Spec                     source_stream{StreamKind::Lineage, 4};
    std::string              pub_text = record_v3_cases::publication_fork_text();
    std::string              generation_text;
    std::string              own_head_text;
    std::string              source_head_text;
    WrittenTxn               written;
    SegmentKey               run_key;
    EntryRef                 root{};
    std::vector<std::size_t> encoder_peer_order;
};

class RecordV3StreamPeers : public ::testing::TestWithParam<CodecChoice> {};
INSTANTIATE_TEST_SUITE_P(Codecs, RecordV3StreamPeers, ::testing::ValuesIn(codec_choices()),
                         [](const ::testing::TestParamInfo<CodecChoice>& info) { return codec_name(info.param); });

bool holds_own_id(const TransactionDecoder& decoder, std::size_t segment, const std::string& text) {
    const std::string id = own_id_bytes(compute_own_id(text));
    for (std::size_t i = 0;; ++i) {
        try {
            if (decoder.entry(segment, i).own_id == id) {
                return true;
            }
        } catch (const RecordV3Error&) {
            return false;
        }
    }
}

TEST_P(RecordV3StreamPeers, TwoPeersWhoseColumnOrderDiffersFromFirstUseRoundTripEndToEnd) {
    const CodecChoice choice = GetParam();
    ForkStore         fork(choice);

    // The two orders differ: the encoder names the own lineage (subject 9) first, the column sorts the source's (4) first.
    ASSERT_EQ(fork.written.peers[2].size(), 2u);
    EXPECT_EQ(fork.encoder_peer_order, (std::vector<std::size_t>{0, 1}));
    const std::string column = *fork.harness.source.held.at(fork.run_key).peers;
    const std::vector<TransactionPeer> listed = decode_transaction_peers(column);
    ASSERT_EQ(listed.size(), 2u);
    EXPECT_EQ(listed[0].subject, 4u);
    EXPECT_EQ(listed[1].subject, 9u);
    EXPECT_NE(listed[0], fork.written.peers[2][0]);

    const StreamReadEnv env = fork.harness.env();
    PointRead           read = assemble_point_read(env, fork.harness.source, fork.run_key);
    ASSERT_EQ(read.peers, listed);
    ASSERT_EQ(read.peer_segments.size(), 2u);
    // The decoder index of each peer, by the column's position: the source's lineage first, then the run's own.
    EXPECT_TRUE(holds_own_id(read.decoder, read.peer_segments[0], fork.source_head_text));
    EXPECT_FALSE(holds_own_id(read.decoder, read.peer_segments[0], fork.own_head_text));
    EXPECT_TRUE(holds_own_id(read.decoder, read.peer_segments[1], fork.own_head_text));
    EXPECT_TRUE(holds_own_id(read.decoder, read.peer_segments[1], fork.generation_text));

    EXPECT_EQ(read.decoder.rebuild_and_verify(read.target, fork.root.index), fork.pub_text);
    // The unused-peer check holds: both peers are named by a tag.
    EXPECT_EQ(read.decoder.rebuild_segment(read.target), fork.written.texts[2]);
}

TEST_P(RecordV3StreamPeers, AColumnThatDropsAPeerLeavesAMissingReference) {
    const CodecChoice choice = GetParam();
    ForkStore         fork(choice);
    fork.harness.source.held.at(fork.run_key).peers =
        encode_transaction_peers(std::vector<TransactionPeer>{fork.written.peers[2][0]});  // the own lineage only
    const StreamReadEnv env = fork.harness.env();
    PointRead           read = assemble_point_read(env, fork.harness.source, fork.run_key);
    expect_refusal([&] { (void)read.decoder.rebuild_segment(read.target); }, RecordV3ErrorCode::MissingReference);
}

TEST_P(RecordV3StreamPeers, AColumnThatListsAnUnusedPeerIsRefusedOnAFullSegmentDecode) {
    const CodecChoice choice = GetParam();
    ForkStore         fork(choice);
    // A lineage segment the transaction did not write: the first of the own lineage, which exists in the store.
    std::vector<TransactionPeer> peers = fork.written.peers[2];
    peers.push_back(TransactionPeer{StreamKind::Lineage, 9, 1});
    fork.harness.source.held.at(fork.run_key).peers = encode_transaction_peers(peers);
    const StreamReadEnv env = fork.harness.env();
    PointRead           read = assemble_point_read(env, fork.harness.source, fork.run_key);
    ASSERT_EQ(read.peer_segments.size(), 3u);
    expect_refusal([&] { (void)read.decoder.rebuild_segment(read.target); }, RecordV3ErrorCode::UnusedPeer);
}

TEST_P(RecordV3StreamPeers, AColumnThatNamesAnotherSequenceOfAPeersStreamLeavesAMissingReference) {
    const CodecChoice choice = GetParam();
    ForkStore         fork(choice);
    std::vector<TransactionPeer> peers = fork.written.peers[2];
    for (TransactionPeer& peer : peers) {
        if (peer.subject == 9) {
            peer.sequence = 2;  // the segment before the one the tag names
        }
    }
    fork.harness.source.held.at(fork.run_key).peers = encode_transaction_peers(peers);
    const StreamReadEnv env = fork.harness.env();
    PointRead           read = assemble_point_read(env, fork.harness.source, fork.run_key);
    expect_refusal([&] { (void)read.decoder.rebuild_segment(read.target); }, RecordV3ErrorCode::MissingReference);
}

TEST_P(RecordV3StreamPeers, AColumnThatNamesASegmentTheSourceDoesNotHoldIsRefused) {
    const CodecChoice choice = GetParam();
    ForkStore         fork(choice);
    std::vector<TransactionPeer> peers = fork.written.peers[2];
    peers.push_back(TransactionPeer{StreamKind::Lineage, 9, 40});
    fork.harness.source.held.at(fork.run_key).peers = encode_transaction_peers(peers);
    const StreamReadEnv env = fork.harness.env();
    expect_refusal([&] { (void)assemble_point_read(env, fork.harness.source, fork.run_key); },
                   RecordV3ErrorCode::MissingReference);
}

TEST_P(RecordV3StreamPeers, APeerStoredUnderAnotherKeyThanTheColumnNamesIsRefused) {
    const CodecChoice choice = GetParam();
    ForkStore         fork(choice);
    // The store answers the request for the source's lineage segment with the own lineage's segment of the same position.
    const SegmentKey asked = fork.written.keys[1];
    StoredSegment    other = fork.harness.source.held.at(fork.written.keys[0]);
    fork.harness.source.held[asked] = other;  // the key it echoes is not `asked`
    const StreamReadEnv env = fork.harness.env();
    expect_refusal([&] { (void)assemble_point_read(env, fork.harness.source, fork.run_key); },
                   RecordV3ErrorCode::BadPeers);
}

TEST_P(RecordV3StreamPeers, AColumnNamingTheTargetsOwnStreamIsRefused) {
    const CodecChoice choice = GetParam();
    ForkStore         fork(choice);
    std::vector<TransactionPeer> peers = fork.written.peers[2];
    peers.push_back(TransactionPeer{kRun.kind, kRun.subject, 1});
    fork.harness.source.held.at(fork.run_key).peers = encode_transaction_peers(peers);
    const StreamReadEnv env = fork.harness.env();
    expect_refusal([&] { (void)assemble_point_read(env, fork.harness.source, fork.run_key); },
                   RecordV3ErrorCode::BadPeers);
}

TEST_P(RecordV3StreamPeers, AMalformedColumnIsRefusedWithTheColumnsOwnCode) {
    const CodecChoice choice = GetParam();
    ForkStore         fork(choice);
    fork.harness.source.held.at(fork.run_key).peers = std::string("\x80", 1);  // an array of no peer
    const StreamReadEnv env = fork.harness.env();
    expect_refusal([&] { (void)assemble_point_read(env, fork.harness.source, fork.run_key); },
                   RecordV3ErrorCode::BadPeers);
}

// A peer is never read for its own peers: a peer that holds a column of its own is fetched, and nothing it names is.
TEST_P(RecordV3StreamPeers, APeersOwnPeersAreNotRead) {
    const CodecChoice choice = GetParam();
    ForkStore         fork(choice);
    // Give the source's lineage segment a column that names a segment the store does not hold.
    fork.harness.source.held.at(fork.written.keys[1]).peers =
        encode_transaction_peers(std::vector<TransactionPeer>{TransactionPeer{StreamKind::Relation, 77, 5}});
    const StreamReadEnv env = fork.harness.env();
    fork.harness.source.reset_counters();
    PointRead read = assemble_point_read(env, fork.harness.source, fork.run_key);
    for (const SegmentKey& key : fork.harness.source.requested) {
        EXPECT_NE(key.kind, StreamKind::Relation);
    }
    EXPECT_NO_THROW((void)read.decoder.rebuild_segment(read.target));
}

// The wiring of the two tests below, which differ only in the head the run segment's tag names. A run segment is encoded
// against a lineage segment of sequence 3 that holds `named_head` among its own entries; it is stored as the next
// segment of the run stream, listing the lineage segment 3 that the store holds. The store's lineage segment 3 holds
// the head of updated_at_ms 102, and the heads 100 and 101 are in the segments before it, in its frame prefix.
struct PeerPrefixCase {
    PeerPrefixCase() : harness(CodecChoice{false, 4}) {
        (void)write_run_stream(harness, 5);
        for (const std::uint64_t updated_at : {100u, 101u, 102u}) {
            harness.txn({lineage_stream}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
                (void)encoder.add_record(s[0], lineage_head_text(updated_at));
            });
        }
    }

    // Stores the run segment whose tag names the head of `updated_at`, and returns its key.
    SegmentKey store_run_segment(std::uint64_t updated_at) {
        named_head = lineage_head_text(updated_at);
        pub_text = record_v3_cases::crafted(record_v3_cases::publication_v8_lineage().serialize_canonical(),
                                            [&](json& v) { v["run_lineage"] = json::parse(named_head); });
        TransactionEncoder encoder(kLimits);
        const std::size_t  lineage = encoder.add_segment(StreamScope{StreamKind::Lineage, 3, {}, {}});
        const std::size_t  run = encoder.add_segment(harness.next_scope(kRun));
        (void)encoder.add_record(lineage, named_head);
        root = encoder.add_record_tree(run, pub_text, [&](StreamKind kind) -> std::optional<std::size_t> {
            return kind == StreamKind::Lineage ? lineage : run;
        });
        EXPECT_EQ(encoder.peers(run), std::vector<std::size_t>{lineage});

        const SegmentKey key{kRun.kind, kRun.subject, harness.head(kRun) + 1};
        StoredSegment    stored;
        stored.key = key;
        stored.segment = encode_segment(harness.none_profile(), harness.write_scope(kRun).index_in_frame,
                                        encoder.finish()[run], harness.profiles_, harness.rules_);
        stored.peers = encode_transaction_peers(std::vector<TransactionPeer>{TransactionPeer{StreamKind::Lineage, 5, 3}});
        harness.source.held[key] = std::move(stored);
        return key;
    }

    Harness           harness;
    Spec              lineage_stream{StreamKind::Lineage, 5};
    std::string       named_head;
    std::string       pub_text;
    EntryRef          root{};
};

// A peer whose own frame prefix holds the record is not used to resolve a tag: the tag names the head of the peer's frame
// prefix, and the lineage segment's own entries hold another.
TEST(RecordV3Stream, ATagIsNotResolvedInAPeersFramePrefix) {
    PeerPrefixCase test;
    const SegmentKey key = test.store_run_segment(101);

    // The lineage segment the store holds at sequence 3 does hold the named head, but only in its frame prefix.
    const StreamReadEnv env = test.harness.env();
    const StreamScope   peer_scope = build_scope(env, test.harness.source, SegmentKey{StreamKind::Lineage, 5, 3});
    bool                in_prefix = false;
    for (const VisibleEntry& entry : peer_scope.frame_prefix) {
        in_prefix = in_prefix || entry.text == test.named_head;
    }
    ASSERT_TRUE(in_prefix);

    PointRead read = assemble_point_read(env, test.harness.source, key);
    expect_refusal([&] { (void)read.decoder.rebuild_segment(read.target); }, RecordV3ErrorCode::MissingReference);
}

// The control of the test above, with the same wiring: the tag names the head the peer's own entries hold, and the point
// read rebuilds the publication and passes the unused-peer check, so a wiring that cannot resolve any tag cannot pass.
TEST(RecordV3Stream, ATagIsResolvedAmongThePeersOwnEntriesInTheSameWiring) {
    PeerPrefixCase test;
    const SegmentKey key = test.store_run_segment(102);

    const StreamReadEnv env = test.harness.env();
    PointRead           read = assemble_point_read(env, test.harness.source, key);
    ASSERT_EQ(read.peers.size(), 1u);
    EXPECT_EQ(read.decoder.rebuild_and_verify(read.target, test.root.index), test.pub_text);
    EXPECT_NO_THROW((void)read.decoder.rebuild_segment(read.target));
}

// ---------------------------------------------------------------------------------------------------------------------
// Entries a scope does not carry.
// ---------------------------------------------------------------------------------------------------------------------

// A publication's root entry holds tagged references; it has no id to be named by, and it is not visible to later
// segments. The entries beside it, which rebuild without a peer, are.
TEST(RecordV3Stream, ATaggedEntryIsNotVisibleToLaterSegments) {
    Harness       harness(CodecChoice{false, 4});
    constexpr Spec kLineage{StreamKind::Lineage, 5};
    (void)write_run_stream(harness, 1);
    const std::string head_text = lineage_head_text(500);
    const std::string pub_text = record_v3_cases::crafted(
        record_v3_cases::publication_v8_lineage().serialize_canonical(),
        [&](json& v) { v["run_lineage"] = json::parse(head_text); });
    const WrittenTxn written = harness.txn({kLineage, kRun}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
        (void)encoder.add_record(s[0], head_text);
        (void)encoder.add_record_tree(s[1], pub_text, [&](StreamKind kind) -> std::optional<std::size_t> {
            return kind == StreamKind::Lineage ? s[0] : s[1];
        });
    });
    ASSERT_EQ(written.peers[1].size(), 1u);
    const WrittenTxn third = harness.txn({kRun}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
        (void)encoder.add_record(s[0], event_text(77));
    });

    // The only entry of the publication's segment without an id is the root, and the scope the writer used for the
    // next segment holds every other entry of that segment: the built scope equals it.
    EXPECT_EQ(std::count_if(written.entries[1].begin(), written.entries[1].end(),
                            [](const SegmentEntry& entry) { return !entry.own_id.has_value(); }),
              1);
    const StreamReadEnv env = harness.env();
    const StreamScope   built = build_scope(env, harness.source, third.keys[0]);
    expect_same_scope(built, third.scopes[0], "the segment after a publication");
}

// The tagged own-id entry of a relation row is not visible either, whether or not a later segment would name it.
TEST(RecordV3Stream, ARelationRowThatTagsAPeerIsNotVisibleToLaterSegments) {
    Harness       harness(CodecChoice{false, 4});
    constexpr Spec kParent{StreamKind::Relation, 3};
    constexpr Spec kOwn{StreamKind::Relation, 4};
    constexpr Spec kChild{StreamKind::Run, 21};
    const std::string pub_text = record_v3_cases::publication_child_final_text();
    const std::string row_text = record_v3_cases::relation_completed(2).serialize_canonical();
    const std::string head_text = record_v3_cases::head_closed().serialize_canonical();
    const WrittenTxn  first = harness.txn({kChild, kParent, kOwn}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
        (void)encoder.add_record_tree(s[0], pub_text, [&](StreamKind kind) -> std::optional<std::size_t> {
            return kind == StreamKind::Run ? s[0] : s[1];
        });
        (void)encoder.add_record(s[1], row_text);
        (void)encoder.add_record(s[2], head_text);
    });
    ASSERT_EQ(first.peers[1].size(), 1u);  // the parent's relation segment names the child's run segment
    // The next row of the same relation embeds the same result. The row of the first transaction tags a peer, so the
    // scope the product gives the writer leaves it out; the result is not in the relation stream either, so the encoder
    // restates it in the new segment (a result is reference-only) and writes no reference to an entry the reader could not
    // resolve.
    const WrittenTxn second_txn = harness.txn({kParent}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
        (void)encoder.add_record(s[0], record_v3_cases::relation_completed(3).serialize_canonical());
    });
    EXPECT_TRUE(second_txn.scopes[0].frame_prefix.empty());
    EXPECT_TRUE(second_txn.scopes[0].first_segment.empty());
    ASSERT_EQ(second_txn.entries[0].size(), 2u);
    EXPECT_EQ(second_txn.entries[0][0].format_code, find_format("neograph-program-result")->code);
    EXPECT_TRUE(second_txn.peers[0].empty());

    const StreamReadEnv env = harness.env();
    const SegmentKey    second{kParent.kind, kParent.subject, 2};
    const StreamScope   built = build_scope(env, harness.source, second);
    expect_same_scope(built, second_txn.scopes[0], "the scope after a row that tags a peer");
    PointRead read = assemble_point_read(env, harness.source, second);
    EXPECT_EQ(read.decoder.rebuild_segment(read.target), second_txn.texts[0]);

    // The replay of the relation stream carries the column of each segment: the first names the run segment, the second
    // none.
    StreamReplay replay(env, harness.source, kParent.kind, kParent.subject, 2);
    const std::optional<ReplayedSegment> first_segment = replay.next();
    const std::optional<ReplayedSegment> second_segment = replay.next();
    ASSERT_TRUE(first_segment.has_value());
    ASSERT_TRUE(second_segment.has_value());
    EXPECT_EQ(first_segment->peers, first.peers[1]);
    EXPECT_TRUE(second_segment->peers.empty());
    EXPECT_FALSE(replay.next().has_value());
}

// A record of a format without an own id cannot be named by a reference, so no scope carries it, however simply it
// rebuilds: the scope is the one of the entries that have an id, and the entry is not parsed and hashed again at every
// later segment.
TEST(RecordV3Stream, AnEntryWithoutAnOwnIdIsNotMadeVisible) {
    Harness harness(CodecChoice{false, 4});
    const std::string pending = record_v3_cases::pending_input_absent().serialize_canonical();
    const WrittenTxn first = harness.txn({kRun}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
        (void)encoder.add_record(s[0], event_text(1));
        (void)encoder.add_record(s[0], pending);
    });
    ASSERT_EQ(first.entries[0].size(), 2u);
    ASSERT_FALSE(first.entries[0][1].own_id.has_value());
    const WrittenTxn second = harness.txn({kRun}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
        (void)encoder.add_record(s[0], event_text(2));
    });
    ASSERT_EQ(second.scopes[0].frame_prefix.size(), 1u);  // the event only
    EXPECT_FALSE(second.scopes[0].frame_prefix[0].own_id.empty());
    const StreamReadEnv env = harness.env();
    expect_same_scope(build_scope(env, harness.source, second.keys[0]), second.scopes[0], "after a record without an id");

    // The segment that holds it still rebuilds.
    PointRead read = assemble_point_read(env, harness.source, first.keys[0]);
    EXPECT_EQ(read.decoder.rebuild_segment(read.target), first.texts[0]);
}

// An entry without an own id that no reference names is not looked at by any walk of a stream: not for its format code,
// not for its version, not for anything else, as before the shallow rule existed. The same stored entry sits in the first
// segment of a frame of four and the walk of each later segment, a scope build and a replay must not refuse it.
TEST(RecordV3Stream, AnUnreferencedEntryWithoutAnOwnIdIsSkippedByEveryWalkWhateverItsFormatSays) {
    constexpr std::uint64_t k           = 4;
    constexpr std::uint64_t kUnknownFmt = 999;
    Harness                 harness(CodecChoice{false, k});
    harness.tamper_entries = [](const Spec&, std::uint64_t sequence, std::vector<SegmentEntry>& entries) {
        if (sequence == 1) {
            entries.push_back(SegmentEntry{kUnknownFmt, 1, std::nullopt, std::string("\x80", 1)});
        }
    };
    (void)write_run_stream(harness, k);
    const StreamReadEnv env = harness.env();
    const auto          key_of = [](std::uint64_t sequence) { return SegmentKey{kRun.kind, kRun.subject, sequence}; };
    for (std::uint64_t target = 2; target <= k; ++target) {
        SCOPED_TRACE("segment " + std::to_string(target));
        EXPECT_NO_THROW((void)assemble_point_read(env, harness.damaged, key_of(target)));
        EXPECT_NO_THROW((void)build_scope(env, harness.damaged, key_of(target)));
    }
    StreamReplay replay(env, harness.damaged, kRun.kind, kRun.subject, k);
    std::uint64_t replayed = 0;
    EXPECT_NO_THROW({
        while (replay.next().has_value()) ++replayed;
    });
    EXPECT_EQ(replayed, k);

    // The same entry with an own id is looked at: its format is not registered.
    Harness named(CodecChoice{false, k});
    named.tamper_entries = [](const Spec&, std::uint64_t sequence, std::vector<SegmentEntry>& entries) {
        if (sequence == 1) {
            entries.push_back(SegmentEntry{kUnknownFmt, 1, std::string(kOwnIdBytes, 'x'), std::string("\x80", 1)});
        }
    };
    (void)write_run_stream(named, k);
    expect_refusal([&] { (void)assemble_point_read(named.env(), named.damaged, key_of(2)); }, RecordV3ErrorCode::UnknownFormat,
                   "an entry with an own id and an unregistered format");
}

TEST(RecordV3Stream, RebuildWithoutTagsGivesTheTextOfAnEntryThatNamesNoPeerAndNothingForOneThatDoes) {
    TransactionEncoder encoder(kLimits);
    const std::size_t  lineage = encoder.add_segment(StreamScope{StreamKind::Lineage, 1, {}, {}});
    const std::size_t  run = encoder.add_segment(StreamScope{StreamKind::Run, 1, {}, {}});
    const std::string  head_text = lineage_head_text(900);
    const std::string  pub_text = record_v3_cases::crafted(
        record_v3_cases::publication_v8_lineage().serialize_canonical(),
        [&](json& v) { v["run_lineage"] = json::parse(head_text); });
    (void)encoder.add_record(lineage, head_text);
    const EntryRef root = encoder.add_record_tree(run, pub_text, [&](StreamKind kind) -> std::optional<std::size_t> {
        return kind == StreamKind::Lineage ? lineage : run;
    });
    const auto entries = encoder.finish();
    ASSERT_GT(entries[run].size(), 1u);

    TransactionDecoder bare(kLimits);
    const std::size_t  at = bare.add_segment(encoder.scope(run), entries[run], {});
    for (std::size_t i = 0; i < entries[run].size(); ++i) {
        const std::optional<std::string> text = bare.rebuild_without_tags(at, i);
        if (i == root.index) {
            EXPECT_FALSE(text.has_value());
        } else {
            EXPECT_TRUE(text.has_value()) << "entry " << i;
        }
    }
    // The tagged entry stays unbuilt, and a rebuild with no peer refuses it as before.
    expect_refusal([&] { (void)bare.rebuild(at, root.index); }, RecordV3ErrorCode::MissingReference);
    // With its peer listed, the same entry rebuilds.
    TransactionDecoder with_peer(kLimits);
    const std::size_t  head_at = 1;
    const std::size_t  run_at = with_peer.add_segment(encoder.scope(run), entries[run], {head_at});
    (void)with_peer.add_segment(encoder.scope(lineage), entries[lineage], {});
    EXPECT_EQ(with_peer.rebuild(run_at, root.index), pub_text);
}

// ---------------------------------------------------------------------------------------------------------------------
// Replay.
// ---------------------------------------------------------------------------------------------------------------------

class RecordV3StreamReplay : public ::testing::TestWithParam<CodecChoice> {};
INSTANTIATE_TEST_SUITE_P(Codecs, RecordV3StreamReplay, ::testing::ValuesIn([] {
                             std::vector<CodecChoice> choices;
                             choices.push_back(CodecChoice{false, 4});
#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)
                             choices.push_back(CodecChoice{true, 4});
#endif
                             return choices;
                         }()),
                         [](const ::testing::TestParamInfo<CodecChoice>& info) { return codec_name(info.param); });

TEST_P(RecordV3StreamReplay, TwoFullFramesAndAPartialOneAreFetchedOncePerSegment) {
    const CodecChoice choice = GetParam();
    Harness           harness(choice);
    constexpr std::uint64_t kHead = 10;  // frames of 4, 4 and 2
    const std::vector<WrittenTxn> written = write_run_stream(harness, kHead);
    const StreamReadEnv           env = harness.env();

    harness.source.reset_counters();
    StreamReplay            replay(env, harness.source, kRun.kind, kRun.subject, kHead);
    std::vector<ReplayedSegment> replayed;
    while (std::optional<ReplayedSegment> next = replay.next()) {
        replayed.push_back(std::move(*next));
    }
    ASSERT_EQ(replayed.size(), kHead);

    // Each segment was fetched once, none twice, none beyond the head.
    std::vector<SegmentKey> expected;
    for (std::uint64_t s = 1; s <= kHead; ++s) {
        expected.push_back(SegmentKey{kRun.kind, kRun.subject, s});
    }
    EXPECT_EQ(harness.source.sorted_requests(), expected);
    // A streamed frame is one call for its first segment, whose profile says how many follow, and one for the rest; an
    // uncompressed segment is one call.
    EXPECT_EQ(harness.source.calls, choice.streamed ? 6u : kHead);

    // The replay's scopes are the scopes the writer used and the ones a point read is decoded in, and its entries rebuild.
    for (std::uint64_t s = 1; s <= kHead; ++s) {
        const ReplayedSegment& got = replayed[static_cast<std::size_t>(s - 1)];
        const WrittenTxn&      want = written[static_cast<std::size_t>(s - 1)];
        EXPECT_EQ(got.sequence, s);
        EXPECT_TRUE(got.peers.empty());
        expect_same_scope(got.scope, want.scopes[0], "replay segment " + std::to_string(s));
        EXPECT_EQ(got.entries, want.entries[0]) << "segment " << s;
        expect_same_scope(got.scope, build_scope(env, harness.source, SegmentKey{kRun.kind, kRun.subject, s}),
                          "replay against build_scope, segment " + std::to_string(s));
        TransactionDecoder decoder(kLimits);
        const std::size_t  at = decoder.add_segment(got.scope, got.entries, {});
        EXPECT_EQ(decoder.rebuild_segment(at), want.texts[0]);
    }
}

TEST_P(RecordV3StreamReplay, AFrameThatEndsBeforeItsRestartFrameSizeIsReplayedWithoutRefetching) {
    const CodecChoice choice = GetParam();
    Harness           harness(choice);
    constexpr std::uint64_t kHead = 9;
    // A frame starts at segment 3, after two segments of a frame of four, and again at 7.
    for (std::uint64_t n = 1; n <= kHead; ++n) {
        harness.txn({kRun}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
            if (n == 1) {
                (void)encoder.add_record(s[0], record_v3_cases::invocation().serialize_canonical());
            }
            (void)encoder.add_record(s[0], event_text(n));
        }, n == 3);
    }
    const StreamReadEnv env = harness.env();
    harness.source.reset_counters();
    StreamReplay replay(env, harness.source, kRun.kind, kRun.subject, kHead);
    std::vector<ReplayedSegment> replayed;
    while (std::optional<ReplayedSegment> next = replay.next()) {
        replayed.push_back(std::move(*next));
    }
    ASSERT_EQ(replayed.size(), kHead);

    // Each segment was fetched once by the replay, though the frames end before their restart frame size.
    std::vector<SegmentKey> once;
    for (std::uint64_t s = 1; s <= kHead; ++s) {
        once.push_back(SegmentKey{kRun.kind, kRun.subject, s});
    }
    EXPECT_EQ(harness.source.sorted_requests(), once);

    for (const ReplayedSegment& got : replayed) {
        const bool starts_frame = got.sequence == 1 || got.sequence == 3 || got.sequence == 7;
        EXPECT_EQ(got.header.index_in_frame == 0, starts_frame) << "segment " << got.sequence;
        expect_same_scope(got.scope, build_scope(env, harness.source, SegmentKey{kRun.kind, kRun.subject, got.sequence}),
                          "segment " + std::to_string(got.sequence));
    }
}

TEST_P(RecordV3StreamReplay, ASegmentTheSourceDoesNotHoldBeforeTheHeadIsFrameBroken) {
    const CodecChoice choice = GetParam();
    Harness           harness(choice);
    (void)write_run_stream(harness, 6);
    harness.source.held.erase(SegmentKey{kRun.kind, kRun.subject, 3});
    const StreamReadEnv env = harness.env();
    StreamReplay        replay(env, harness.source, kRun.kind, kRun.subject, 6);
    expect_refusal(
        [&] {
            while (replay.next().has_value()) {
            }
        },
        RecordV3ErrorCode::FrameBroken);
}

TEST_P(RecordV3StreamReplay, AReplayCarriesTheColumnOfEachSegment) {
    const CodecChoice choice = GetParam();
    ForkStore         fork(choice);
    const StreamReadEnv env = fork.harness.env();
    StreamReplay        replay(env, fork.harness.source, kRun.kind, kRun.subject, fork.run_key.sequence);
    std::uint64_t seen = 0;
    while (std::optional<ReplayedSegment> next = replay.next()) {
        ++seen;
        EXPECT_EQ(next->sequence, seen);
        // Each segment carries the column the store holds for it: nothing for a segment without one.
        const StoredSegment& stored = fork.harness.source.held.at(SegmentKey{kRun.kind, kRun.subject, next->sequence});
        if (stored.peers.has_value()) {
            EXPECT_EQ(next->peers, decode_transaction_peers(*stored.peers)) << "segment " << seen;
            EXPECT_EQ(next->peers.size(), 2u);
        } else {
            EXPECT_TRUE(next->peers.empty()) << "segment " << seen;
        }
    }
    EXPECT_EQ(seen, fork.run_key.sequence);
}

// ---------------------------------------------------------------------------------------------------------------------
// The scope of the next segment: the index, the profile, and what it refuses.
// ---------------------------------------------------------------------------------------------------------------------

TEST(RecordV3Stream, TheWriterSideScopeFollowsTheHeadsFrameAndProfile) {
    Harness harness(CodecChoice{false, 4});
    (void)write_run_stream(harness, 4);  // sequences 1 to 4, at positions 0 to 3 of a frame of 4
    const StreamReadEnv env = harness.env();
    const auto          head_at = [&](std::uint64_t sequence) {
        return StreamHead{sequence, decode_segment_header(
                                        harness.source.held.at(SegmentKey{kRun.kind, kRun.subject, sequence}).segment.header)};
    };
    const StreamHead head = head_at(2);
    ASSERT_EQ(head.header.index_in_frame, 1u);
    const std::uint64_t same = harness.write_profile();
    const auto          scope_after = [&](const std::optional<StreamHead>& at, std::uint64_t profile, bool starts) {
        return build_write_scope(env, harness.source, kRun.kind, kRun.subject, at, profile, starts);
    };

    // Continues the frame under the head's profile; a declared cause starts a frame.
    EXPECT_EQ(scope_after(head, same, false).index_in_frame, 2u);
    EXPECT_EQ(scope_after(head, same, false).sequence, 3u);
    EXPECT_EQ(scope_after(head, same, true).index_in_frame, 0u);
    // A stream without a segment starts a frame at sequence 1, with an empty scope.
    const WriteScope first = scope_after(std::nullopt, same, false);
    EXPECT_EQ(first.sequence, 1u);
    EXPECT_EQ(first.index_in_frame, 0u);
    EXPECT_TRUE(first.scope.first_segment.empty());
    EXPECT_TRUE(first.scope.frame_prefix.empty());

    // A frame has one profile: another profile of the same construction continues no frame, but starts one.
    const std::uint64_t other = harness.profiles_.intern(
        CodecProfile{harness.rules_.container_versions.front(), harness.rules_.write_field_table_version, 0,
                     std::nullopt, std::nullopt, std::nullopt, 2ULL},
        harness.rules_);
    ASSERT_NE(other, same);
    expect_refusal([&] { (void)scope_after(head, other, false); }, RecordV3ErrorCode::FrameBroken);
    EXPECT_EQ(scope_after(head, other, true).index_in_frame, 0u);

    // The head at the last position of its frame: the next segment starts one, whatever the profile.
    ASSERT_EQ(head_at(4).header.index_in_frame, 3u);
    EXPECT_EQ(scope_after(head_at(4), same, false).index_in_frame, 0u);
    EXPECT_EQ(scope_after(head_at(4), other, false).index_in_frame, 0u);
    EXPECT_TRUE(scope_after(head_at(4), same, false).scope.frame_prefix.empty());

    // A head that does not follow from what is stored is refused.
    StreamHead wrong_header = head;
    wrong_header.header.entry_count += 1;
    expect_refusal([&] { (void)scope_after(wrong_header, same, false); }, RecordV3ErrorCode::BadScope);
    StreamHead outside = head;
    outside.header.index_in_frame = 4;  // not a position of a frame of 4
    expect_refusal([&] { (void)scope_after(outside, same, false); }, RecordV3ErrorCode::BadFramePosition);
    StreamHead no_successor{std::numeric_limits<std::uint64_t>::max(), head.header};
    expect_refusal([&] { (void)scope_after(no_successor, same, false); }, RecordV3ErrorCode::FrameBroken);
    // A head the source does not hold.
    StreamHead missing = head;
    missing.sequence = 9;
    expect_refusal([&] { (void)scope_after(missing, same, false); }, RecordV3ErrorCode::FrameBroken);
}

#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)

// A frame never spans two constructions: the segment after a head of the uncompressed construction starts a frame under
// a streamed profile, and the one after a streamed head starts one under an uncompressed profile.
TEST(RecordV3Stream, TheWriterSideScopeStartsAFrameWhenTheConstructionChanges) {
    Harness harness(CodecChoice{true, 4});
    (void)write_run_stream(harness, 2);
    const StreamReadEnv env = harness.env();
    const StreamHead    head{2, decode_segment_header(harness.source.held.at(SegmentKey{kRun.kind, kRun.subject, 2}).segment.header)};
    ASSERT_EQ(head.header.index_in_frame, 1u);
    EXPECT_EQ(build_write_scope(env, harness.source, kRun.kind, kRun.subject, head, harness.write_profile(), false)
                  .index_in_frame,
              2u);
    const WriteScope across =
        build_write_scope(env, harness.source, kRun.kind, kRun.subject, head, harness.none_profile(), false);
    EXPECT_EQ(across.index_in_frame, 0u);
    EXPECT_TRUE(across.scope.frame_prefix.empty());
    EXPECT_EQ(across.scope.first_segment.size(), 3u);  // the first segment still names what it holds
}

#endif

// ---------------------------------------------------------------------------------------------------------------------
// A replay after a refusal.
// ---------------------------------------------------------------------------------------------------------------------

// Drains the replay up to its first refusal and returns the code and how many segments it produced; the calls after it
// refuse with the same code and ask the source for nothing.
struct Refused {
    RecordV3ErrorCode code{};
    std::uint64_t     produced = 0;
};

Refused drain_to_the_refusal(StreamReplay& replay) {
    Refused out;
    for (;;) {
        try {
            if (!replay.next().has_value()) {
                ADD_FAILURE() << "the replay ended without a refusal";
                return out;
            }
            ++out.produced;
        } catch (const RecordV3Error& error) {
            out.code = error.code();
            return out;
        }
    }
}

void expect_a_refusal_is_final(Harness& harness, MemorySource& source, const Refused& expected, std::uint64_t head,
                               const std::string& what) {
    const StreamReadEnv env = harness.env();
    source.reset_counters();
    StreamReplay replay(env, source, kRun.kind, kRun.subject, head);
    const Refused refused = drain_to_the_refusal(replay);
    EXPECT_EQ(refused.code, expected.code) << what;
    EXPECT_EQ(refused.produced, expected.produced) << what;
    const std::size_t asked = source.requested.size();
    const std::size_t calls = source.calls;
    for (int again = 0; again < 3; ++again) {
        expect_refusal([&] { (void)replay.next(); }, expected.code, what + ", call " + std::to_string(again + 2));
    }
    EXPECT_EQ(source.requested.size(), asked) << what << ": a refused replay asks for nothing more";
    EXPECT_EQ(source.calls, calls) << what;
}

TEST_P(RecordV3StreamReplay, ARefusedReplayRefusesAgainAndNeverContinues) {
    const CodecChoice choice = GetParam();
    constexpr std::uint64_t kHead = 6;
    const auto fresh = [&](const std::function<void(Harness&)>& damage,
                           const std::function<void(const Spec&, std::uint64_t, std::vector<SegmentEntry>&)>& tamper) {
        auto harness = std::make_unique<Harness>(choice);
        harness->tamper_entries = tamper;
        (void)write_run_stream(*harness, kHead);
        if (damage) {
            damage(*harness);
        }
        return harness;
    };
    const auto key_of = [](std::uint64_t sequence) { return SegmentKey{kRun.kind, kRun.subject, sequence}; };

    // A segment whose entry carries an id its text does not give is refused when it is produced: the replay checks the
    // visible entries of each segment before it yields it.
    {
        auto harness = fresh({}, [](const Spec&, std::uint64_t sequence, std::vector<SegmentEntry>& entries) {
            if (sequence == 3) {
                for (SegmentEntry& entry : entries) {
                    if (entry.own_id.has_value()) {
                        (*entry.own_id)[0] = static_cast<char>((*entry.own_id)[0] ^ 0x01);
                    }
                }
            }
        });
        expect_a_refusal_is_final(*harness, harness->damaged, Refused{RecordV3ErrorCode::IdMismatch, 2}, kHead, "a bad own id");
    }
    // An entry of a format the schema does not hold.
    {
        auto harness = fresh({}, [](const Spec&, std::uint64_t sequence, std::vector<SegmentEntry>& entries) {
            if (sequence == 3) {
                entries.front().format_code = 9999;
            }
        });
        expect_a_refusal_is_final(*harness, harness->damaged, Refused{RecordV3ErrorCode::UnknownFormat, 2}, kHead,
                                  "an unknown format");
    }
    // A column that is not a column.
    {
        auto harness = fresh([&](Harness& h) { h.source.held.at(key_of(3)).peers = std::string("\x80", 1); }, {});
        expect_a_refusal_is_final(*harness, harness->source, Refused{RecordV3ErrorCode::BadPeers, 2}, kHead, "a malformed column");
    }
    // A frame chain that does not run 0, 1, 2, ...: the uncompressed construction reads a segment at a time and finds it
    // at the fourth segment; the streamed one reads its whole frame at once and finds it at the first.
    {
        auto harness = fresh(
            [&](Harness& h) {
                SegmentHeader header = decode_segment_header(h.source.held.at(key_of(4)).segment.header);
                header.index_in_frame = 2;
                h.source.held.at(key_of(4)).segment.header = encode_segment_header(header);
            },
            {});
        expect_a_refusal_is_final(*harness, harness->source, Refused{RecordV3ErrorCode::FrameBroken, choice.streamed ? 0u : 3u},
                                  kHead, "a broken frame chain");
    }
    // A segment that is not held.
    {
        auto harness = fresh([&](Harness& h) { h.source.held.erase(key_of(3)); }, {});
        expect_a_refusal_is_final(*harness, harness->source, Refused{RecordV3ErrorCode::FrameBroken, choice.streamed ? 0u : 2u},
                                  kHead, "a missing segment");
    }
}

// A damaged visible entry in any segment of the replay is refused when that segment is produced, before the caller sees it:
// the first and a middle segment of a frame, the last segment of a frame (no later segment of its frame would admit it
// into a scope), the first of the next frame, and the head (no later segment at all). Frames of four, head 6.
TEST_P(RecordV3StreamReplay, AReplayChecksTheVisibleEntriesOfEverySegmentBeforeItYieldsIt) {
    const CodecChoice choice = GetParam();
    constexpr std::uint64_t kHead = 6;
    for (std::uint64_t damaged_at = 1; damaged_at <= kHead; ++damaged_at) {
        SCOPED_TRACE("damaged segment " + std::to_string(damaged_at));
        auto harness = std::make_unique<Harness>(choice);
        harness->tamper_entries = [damaged_at](const Spec&, std::uint64_t sequence, std::vector<SegmentEntry>& entries) {
            if (sequence != damaged_at) return;
            for (SegmentEntry& entry : entries) {
                if (entry.own_id.has_value()) {
                    (*entry.own_id)[0] = static_cast<char>((*entry.own_id)[0] ^ 0x01);
                    return;
                }
            }
            ADD_FAILURE() << "the segment holds no entry with an id";
        };
        (void)write_run_stream(*harness, kHead);
        expect_a_refusal_is_final(*harness, harness->damaged, Refused{RecordV3ErrorCode::IdMismatch, damaged_at - 1},
                                  kHead, "a bad own id in segment " + std::to_string(damaged_at));
    }
}

TEST(RecordV3Stream, AHeadSequenceThatHasNoSuccessorIsRefusedBeforeAnythingIsFetched) {
    Harness harness(CodecChoice{false, 4});
    const StreamReadEnv env = harness.env();
    expect_refusal(
        [&] {
            StreamReplay replay(env, harness.source, kRun.kind, kRun.subject, std::numeric_limits<std::uint64_t>::max());
        },
        RecordV3ErrorCode::FrameBroken);
    expect_refusal(
        [&] {
            (void)build_scope(env, harness.source,
                              SegmentKey{kRun.kind, kRun.subject, std::numeric_limits<std::uint64_t>::max()});
        },
        RecordV3ErrorCode::FrameBroken);
}

// ---------------------------------------------------------------------------------------------------------------------
// What stored data makes inconsistent.
// ---------------------------------------------------------------------------------------------------------------------

class RecordV3StreamStored : public ::testing::TestWithParam<CodecChoice> {};
INSTANTIATE_TEST_SUITE_P(Codecs, RecordV3StreamStored, ::testing::ValuesIn([] {
                             std::vector<CodecChoice> choices;
                             choices.push_back(CodecChoice{false, 4});
#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)
                             choices.push_back(CodecChoice{true, 4});
#endif
                             return choices;
                         }()),
                         [](const ::testing::TestParamInfo<CodecChoice>& info) { return codec_name(info.param); });

TEST_P(RecordV3StreamStored, TheStoredDataThatIsInconsistentIsRefusedWithTheExistingCodes) {
    Harness harness(GetParam());
    (void)write_run_stream(harness, 8);
    const StreamReadEnv env = harness.env();
    const auto build = [&](std::uint64_t sequence) {
        return [&, sequence] { (void)build_scope(env, harness.source, SegmentKey{kRun.kind, kRun.subject, sequence}); };
    };
    const auto header_of = [&](std::uint64_t sequence) -> std::string& {
        return harness.source.held.at(SegmentKey{kRun.kind, kRun.subject, sequence}).segment.header;
    };

    // A segment of the frame is not held; the first segment is not held.
    {
        const StoredSegment saved = harness.source.held.at(SegmentKey{kRun.kind, kRun.subject, 6});
        harness.source.held.erase(SegmentKey{kRun.kind, kRun.subject, 6});
        expect_refusal(build(7), RecordV3ErrorCode::FrameBroken, "a segment of the frame is missing");
        expect_refusal(build(6), RecordV3ErrorCode::MissingReference, "the target is missing");
        harness.source.held[saved.key] = saved;
    }
    {
        const StoredSegment saved = harness.source.held.at(SegmentKey{kRun.kind, kRun.subject, 1});
        harness.source.held.erase(SegmentKey{kRun.kind, kRun.subject, 1});
        expect_refusal(build(7), RecordV3ErrorCode::FrameBroken, "the first segment is missing");
        harness.source.held[saved.key] = saved;
    }
    // The frame chain does not start at position 0: the segment that starts the target's frame claims position 2.
    {
        const std::string saved = header_of(5);
        SegmentHeader     broken = decode_segment_header(saved);
        broken.index_in_frame = 2;
        header_of(5) = encode_segment_header(broken);
        expect_refusal(build(7), RecordV3ErrorCode::FrameBroken, "the frame chain does not start at position 0");
        header_of(5) = saved;
    }
    // A header that places the segment before sequence 1.
    {
        const std::string saved = header_of(3);
        SegmentHeader     broken = decode_segment_header(saved);
        broken.index_in_frame = 3;
        header_of(3) = encode_segment_header(broken);
        expect_refusal(build(3), RecordV3ErrorCode::BadFramePosition, "the frame would start before sequence 1");
        header_of(3) = saved;
    }
    // A profile the table does not hold.
    {
        const std::string saved = header_of(3);
        SegmentHeader     broken = decode_segment_header(saved);
        broken.profile_id = 99;
        header_of(3) = encode_segment_header(broken);
        expect_refusal(build(3), RecordV3ErrorCode::UnknownProfile, "the profile is not in the table");
        header_of(3) = saved;
    }
    // A segment of the frame under another profile than the target.
    {
        const std::string saved = header_of(5);
        SegmentHeader     broken = decode_segment_header(saved);
        broken.profile_id = 99;
        header_of(5) = encode_segment_header(broken);
        expect_refusal(build(6), RecordV3ErrorCode::BadProfile, "a frame has one profile");
        header_of(5) = saved;
    }
    // A source that answers fewer segments than asked, and one that answers another key.
    {
        harness.source.drop_last_answer = true;
        expect_refusal(build(6), RecordV3ErrorCode::BadScope, "the answer is short");
        harness.source.drop_last_answer = false;
        const StoredSegment saved = harness.source.held.at(SegmentKey{kRun.kind, kRun.subject, 6});
        harness.source.held.at(SegmentKey{kRun.kind, kRun.subject, 6}).key = SegmentKey{kRun.kind, kRun.subject, 5};
        expect_refusal(build(6), RecordV3ErrorCode::BadScope, "the answer is for another key");
        harness.source.held.at(SegmentKey{kRun.kind, kRun.subject, 6}) = saved;
    }
    // An index that is not a position of the profile's frame (K = 4) is refused for both constructions, from the target's
    // header alone: nothing else is asked for. Segment 8 is at position 3; the header says 4, and then 7, the largest the
    // sequence allows, which would make a read ask for the whole stream.
    for (const std::uint64_t index : {std::uint64_t{4}, std::uint64_t{7}}) {
        const std::string saved = header_of(8);
        SegmentHeader     broken = decode_segment_header(saved);
        broken.index_in_frame = index;
        header_of(8) = encode_segment_header(broken);
        harness.source.reset_counters();
        expect_refusal(build(8), RecordV3ErrorCode::BadFramePosition, "an index outside the profile's frame");
        EXPECT_EQ(harness.source.requested, (std::vector<SegmentKey>{SegmentKey{kRun.kind, kRun.subject, 8}}));
        EXPECT_EQ(harness.source.calls, 1u);
        harness.source.reset_counters();
        expect_refusal([&] { (void)assemble_point_read(env, harness.source, SegmentKey{kRun.kind, kRun.subject, 8}); },
                       RecordV3ErrorCode::BadFramePosition, "a point read");
        EXPECT_EQ(harness.source.requested.size(), 1u);
        header_of(8) = saved;
    }
    EXPECT_NO_THROW(build(8)());
}

#if defined(NEOGRAPH_STREAM_TESTS_HAVE_ZSTD)

TEST(RecordV3Stream, AStreamedSegmentAtOrAboveItsProfilesRestartFrameSizeIsRefused) {
    Harness harness(CodecChoice{true, 2});
    (void)write_run_stream(harness, 4);
    const StreamReadEnv env = harness.env();
    auto& header = harness.source.held.at(SegmentKey{kRun.kind, kRun.subject, 4}).segment.header;
    SegmentHeader broken = decode_segment_header(header);
    ASSERT_EQ(broken.index_in_frame, 1u);
    broken.index_in_frame = 2;  // K is 2: positions run 0 and 1
    header = encode_segment_header(broken);
    expect_refusal([&] { (void)build_scope(env, harness.source, SegmentKey{kRun.kind, kRun.subject, 4}); },
                   RecordV3ErrorCode::BadFramePosition);
}

TEST(RecordV3Stream, AStreamedFrameReadWithoutADictionarySetIsRefused) {
    Harness harness(CodecChoice{true, 2});
    (void)write_run_stream(harness, 3);
    const StreamReadEnv env(harness.profiles_, harness.rules_);
    expect_refusal([&] { (void)build_scope(env, harness.source, SegmentKey{kRun.kind, kRun.subject, 2}); },
                   RecordV3ErrorCode::UnknownProfile);
}

#endif

// ---------------------------------------------------------------------------------------------------------------------
// A visible entry is checked once: when it is produced from its stored segment.
// ---------------------------------------------------------------------------------------------------------------------

// The entries a cold walk of the segment at `sequence` produces: those of the frame's earlier segments, and those of the
// stream's first segment when the frame does not hold it. Each one is checked once.
std::uint64_t entries_produced(const StreamScope& scope, std::uint64_t sequence, std::uint64_t index_in_frame) {
    const std::uint64_t frame_start = sequence - index_in_frame;
    const bool first_is_outside = sequence != 1 && frame_start != 1;
    return scope.frame_prefix.size() + (first_is_outside ? scope.first_segment.size() : 0);
}

TEST(RecordV3StreamChecks, AColdWalkChecksEachVisibleEntryOnce) {
    for (const std::uint64_t k : {2u, 8u}) {
        for (std::uint64_t written = 1; written <= k + 3; ++written) {
            SCOPED_TRACE("K=" + std::to_string(k) + ", " + std::to_string(written) + " segments written");
            Harness harness(CodecChoice{false, k});
            (void)write_run_stream(harness, written);

            CheckCounter        writer_checks{0};
            const StreamReadEnv writer_env = harness.env().counting_checks(writer_checks);
            const WriteScope    next = harness.write_scope_in(writer_env, kRun);
            EXPECT_EQ(writer_checks.load(), entries_produced(next.scope, next.sequence, next.index_in_frame))
                << "the writer's scope";
            if (written >= 3) {
                EXPECT_GT(writer_checks.load(), 0u) << "the stream holds visible entries";
            }

            // The scope of every stored segment, read cold, is made by one check for each entry it produced.
            for (std::uint64_t target = 1; target <= written; ++target) {
                CheckCounter        checks{0};
                const StreamReadEnv env = harness.env().counting_checks(checks);
                const StreamScope   scope = build_scope(env, harness.source, SegmentKey{kRun.kind, kRun.subject, target});
                EXPECT_EQ(checks.load(), entries_produced(scope, target, (target - 1) % k))
                    << "the scope of segment " << target;
            }
        }
    }
}

TEST(RecordV3StreamChecks, AScopeOfCheckedRunsIsNotCheckedAgainAndAScopeOfEntriesIsAsBefore) {
    Harness harness(CodecChoice{false, 4});
    (void)write_run_stream(harness, 6);
    CheckCounter        walked{0};
    const StreamReadEnv env = harness.env().counting_checks(walked);
    const CheckedWriteScope state = harness.write_state_in(env, kRun);
    const StreamScope       flat = flatten(state.scope);
    const std::uint64_t     entries = flat.first_segment.size() + flat.frame_prefix.size();
    ASSERT_GT(entries, 0u);

    CheckCounter checked{0};
    TransactionEncoder by_runs(kLimits);
    by_runs.count_checks(&checked);
    (void)by_runs.add_segment(state.scope);
    EXPECT_EQ(checked.load(), 0u) << "the encoder checked entries a run had checked";
    expect_same_scope(by_runs.scope(0), flat, "the encoder's scope");
    expect_same_scope(flatten(by_runs.checked_scope(0)), flat, "the encoder's checked scope");

    TransactionEncoder by_entries(kLimits);
    by_entries.count_checks(&checked);
    (void)by_entries.add_segment(flat);
    EXPECT_EQ(checked.load(), entries) << "a scope of entries is checked entry by entry";

    CheckCounter       decoded{0};
    TransactionDecoder decoder(kLimits);
    decoder.count_checks(&decoded);
    (void)decoder.add_segment(state.scope, {}, {});
    EXPECT_EQ(decoded.load(), 0u) << "the decoder checked entries a run had checked";
    TransactionDecoder decoder_of_entries(kLimits);
    decoder_of_entries.count_checks(&decoded);
    (void)decoder_of_entries.add_segment(flat, {}, {});
    EXPECT_EQ(decoded.load(), entries);
}

TEST(RecordV3StreamChecks, AScopeThatIsNotRightIsRefusedWithTheCodesAndInTheOrderItAlwaysWas) {
    Harness harness(CodecChoice{false, 4});
    (void)write_run_stream(harness, 6);
    const StreamScope flat = harness.next_scope(kRun);
    ASSERT_FALSE(flat.frame_prefix.empty());
    ASSERT_FALSE(flat.first_segment.empty());

    const auto add_to_encoder = [](StreamScope scope) { TransactionEncoder e(kLimits); (void)e.add_segment(std::move(scope)); };
    const auto add_to_decoder = [](StreamScope scope) { TransactionDecoder d(kLimits); (void)d.add_segment(std::move(scope), {}, {}); };
    const auto check_run = [](StreamScope scope) { (void)CheckedRun::check(schema_data(), std::move(scope.frame_prefix)); };
    const auto check_scope = [](StreamScope scope) { (void)check_scope_entries(schema_data(), std::move(scope)); };

    StreamScope corrupt = flat;  // an id that its entry's text does not give
    corrupt.frame_prefix.front().own_id[0] = static_cast<char>(corrupt.frame_prefix.front().own_id[0] ^ 0x01);
    expect_refusal([&] { add_to_encoder(corrupt); }, RecordV3ErrorCode::IdMismatch, "encoder");
    expect_refusal([&] { add_to_decoder(corrupt); }, RecordV3ErrorCode::IdMismatch, "decoder");
    expect_refusal([&] { check_run(corrupt); }, RecordV3ErrorCode::IdMismatch, "run");
    expect_refusal([&] { check_scope(corrupt); }, RecordV3ErrorCode::IdMismatch, "scope");

    StreamScope corrupt_first = flat;  // the first segment's entries are checked before the frame's
    corrupt_first.first_segment.front().own_id[0] = static_cast<char>(corrupt_first.first_segment.front().own_id[0] ^ 0x01);
    corrupt_first.frame_prefix.front().text = "not json";
    expect_refusal([&] { add_to_encoder(corrupt_first); }, RecordV3ErrorCode::IdMismatch, "first segment first");

    StreamScope out_of_range = corrupt;  // a sequence that is not below the segment's comes before any entry is checked
    out_of_range.frame_prefix.back().sequence = out_of_range.sequence;
    expect_refusal([&] { add_to_encoder(out_of_range); }, RecordV3ErrorCode::BadScope, "range before entries");
    expect_refusal([&] { add_to_decoder(out_of_range); }, RecordV3ErrorCode::BadScope, "range before entries");
    expect_refusal([&] { check_scope(out_of_range); }, RecordV3ErrorCode::BadScope, "range before entries");

    StreamScope no_sequence = flat;
    no_sequence.sequence = 0;
    expect_refusal([&] { add_to_encoder(no_sequence); }, RecordV3ErrorCode::BadScope, "sequence 0");

    // A scope of checked runs keeps the scope rules that are not per entry.
    CheckedWriteScope state;
    {
        const StreamReadEnv env = harness.env();
        state = harness.write_state_in(env, kRun);
    }
    CheckedScope null_run = state.scope;
    null_run.frame_prefix.push_back(nullptr);
    expect_refusal([&] { TransactionEncoder e(kLimits); (void)e.add_segment(null_run); }, RecordV3ErrorCode::BadScope, "null run");
    CheckedScope too_high = state.scope;
    too_high.frame_prefix.push_back(CheckedRun::check(schema_data(), std::vector<VisibleEntry>{flat.frame_prefix.front()}));
    too_high.sequence = flat.frame_prefix.front().sequence;
    expect_refusal([&] { TransactionEncoder e(kLimits); (void)e.add_segment(too_high); }, RecordV3ErrorCode::BadScope, "run above the sequence");
    expect_refusal([&] { TransactionDecoder d(kLimits); (void)d.add_segment(too_high, {}, {}); }, RecordV3ErrorCode::BadScope, "run above the sequence");
    CheckedScope zero = state.scope;
    zero.sequence = 0;
    expect_refusal([&] { TransactionEncoder e(kLimits); (void)e.add_segment(zero); }, RecordV3ErrorCode::BadScope, "sequence 0");
}

TEST(RecordV3StreamChecks, AReplayChecksEachVisibleEntryAtMostOnce) {
    Harness harness(CodecChoice{false, 8});
    const std::vector<WrittenTxn> written = write_run_stream(harness, kRunSegments);
    std::uint64_t                 with_id = 0;
    for (const WrittenTxn& txn : written) {
        for (const SegmentEntry& entry : txn.entries.front()) {
            with_id += entry.own_id.has_value() ? 1u : 0u;
        }
    }
    CheckCounter        counter{0};
    const StreamReadEnv env = harness.env().counting_checks(counter);
    StreamReplay        replay(env, harness.source, kRun.kind, kRun.subject, kRunSegments);
    std::uint64_t       produced = 0;
    while (replay.next().has_value()) ++produced;
    EXPECT_EQ(produced, kRunSegments);
    EXPECT_GT(counter.load(), 0u);
    EXPECT_LE(counter.load(), with_id) << "an entry was checked more than once";
}

// One stored entry whose id its text does not give, in the first, a middle and the last segment before the one that is read,
// in a frame of four (segments 5 to 8 are a frame). The segment whose scope holds it is refused with the code it always was;
// the next frame's is not.
class RecordV3StreamCorruptEntry : public ::testing::TestWithParam<std::uint64_t> {};
INSTANTIATE_TEST_SUITE_P(Positions, RecordV3StreamCorruptEntry, ::testing::Values(5u, 6u, 7u),
                         [](const ::testing::TestParamInfo<std::uint64_t>& info) { return "Segment" + std::to_string(info.param); });

TEST_P(RecordV3StreamCorruptEntry, AColdWalkRefusesAScopeThatHoldsItWithTheCodeItAlwaysHad) {
    const std::uint64_t damaged_at = GetParam();
    constexpr std::uint64_t k = 4;
    const auto flip_one_id = [damaged_at](const Spec&, std::uint64_t sequence, std::vector<SegmentEntry>& entries) {
        if (sequence != damaged_at) return;
        for (SegmentEntry& entry : entries) {
            if (entry.own_id.has_value()) {
                (*entry.own_id)[0] = static_cast<char>((*entry.own_id)[0] ^ 0x01);
                return;
            }
        }
        ADD_FAILURE() << "the segment holds no entry with an id";
    };
    const auto key_of = [](std::uint64_t sequence) { return SegmentKey{kRun.kind, kRun.subject, sequence}; };

    Harness harness(CodecChoice{false, k});
    harness.tamper_entries = flip_one_id;
    (void)write_run_stream(harness, 9);
    const StreamReadEnv env = harness.env();

    // The segment itself is read in a scope that does not hold its own entries.
    EXPECT_NO_THROW((void)assemble_point_read(env, harness.damaged, key_of(damaged_at)));
    // The segments of the frame after it hold it in their scope.
    for (std::uint64_t target = damaged_at + 1; target <= 8; ++target) {
        expect_refusal([&] { (void)assemble_point_read(env, harness.damaged, key_of(target)); }, RecordV3ErrorCode::IdMismatch,
                       "a point read of segment " + std::to_string(target));
        if (target > damaged_at + 1) {
            expect_refusal([&] { (void)build_scope(env, harness.damaged, key_of(target)); }, RecordV3ErrorCode::IdMismatch,
                           "the scope of segment " + std::to_string(target));
        }
    }
    // The next frame's scope holds the first segment and nothing of this frame.
    EXPECT_NO_THROW((void)assemble_point_read(env, harness.damaged, key_of(9)));
    EXPECT_NO_THROW((void)build_scope(env, harness.damaged, key_of(9)));

    // A writer whose head is the last segment of the frame is refused when it takes the scope of the next segment's frame
    // position, whichever segment of the frame is damaged.
    Harness writer(CodecChoice{false, k});
    writer.tamper_entries = flip_one_id;
    (void)write_run_stream(writer, 7);
    const auto head = writer.head_of(kRun);
    ASSERT_TRUE(head.has_value());
    expect_refusal(
        [&] {
            WriteScope scope = build_write_scope(writer.env(), writer.damaged, kRun.kind, kRun.subject, head, writer.write_profile(), false);
            TransactionEncoder encoder(kLimits);
            (void)encoder.add_segment(std::move(scope.scope));
        },
        RecordV3ErrorCode::IdMismatch, "the writer's scope");
}

struct ShallowStreamSchema {
    std::vector<FormatEntry> formats;
    std::vector<FieldTable>  tables;
    SchemaData               data;

    ShallowStreamSchema()
        : formats(schema_data().formats.begin(), schema_data().formats.end()),
          tables(schema_data().tables.begin(), schema_data().tables.end()),
          data(schema_data()) {
        if (const auto* run_fmt = find_format(schema_data(), "neograph-program-run-record")) {
            if (find_table(schema_data(), run_fmt->code, 8) == nullptr) {
                if (const auto* run_v7 = find_table(schema_data(), run_fmt->code, 7)) {
                    FieldTable v8             = *run_v7;
                    v8.storage_schema_version = 8;
                    v8.rule                   = HashRule::Shallow;
                    v8.domain                 = "program-run-record/v2";
                    tables.push_back(v8);
                }
            }
        }
        if (const auto* rel_fmt = find_format(schema_data(), "neograph-program-child-relation")) {
            if (find_table(schema_data(), rel_fmt->code, 2) == nullptr) {
                if (const auto* rel_v1 = find_table(schema_data(), rel_fmt->code, 1)) {
                    FieldTable v2             = *rel_v1;
                    v2.storage_schema_version = 2;
                    v2.rule                   = HashRule::Shallow;
                    v2.domain                 = "program-child-relation/v2";
                    tables.push_back(v2);
                }
            }
        }
        data.formats = std::span<const FormatEntry>(formats);
        data.tables  = std::span<const FieldTable>(tables);
    }
    ShallowStreamSchema(const ShallowStreamSchema&)            = delete;
    ShallowStreamSchema& operator=(const ShallowStreamSchema&) = delete;
};

struct RecordingKeptFrames final : KeptFrames {
    std::map<SegmentKey, std::pair<SegmentHeader, std::shared_ptr<const CheckedFrame>>> frames;
    bool                                                                                want = true;

    std::shared_ptr<const CheckedFrame> find(const SegmentKey& head, const SegmentHeader& header) const override {
        const auto it = frames.find(head);
        if (it != frames.end() && it->second.first == header) {
            return it->second.second;
        }
        return nullptr;
    }

    bool wants_frame(const SegmentKey&, const SegmentHeader&) const override { return want; }
};

ProgramResult make_stream_terminal_result(const RunInvocation& inv, const ProgramJournalRecord& journal, int tag) {
    ProgramResultData r;
    r.status             = ProgramTerminalStatus::Completed;
    r.run_id             = inv.run_id;
    r.program_version_id = inv.program_version_id;
    r.bundle_id          = journal.bundle_id;
    r.operation_id       = journal.continuation.operation_id;
    r.attempt            = journal.continuation.attempt;
    r.output             = json{{"done", tag}};
    r.remaining_budget   = journal.remaining_budget;
    r.checkpoint         = journal.core_checkpoint;
    return ProgramResult::create(std::move(r));
}

ProgramRunRecord make_shallow_stream_run(const RunInvocation&           inv,
                                         const ProgramJournalRecord&    journal,
                                         std::optional<ProgramResult>   terminal_result) {
    const auto           base = record_v3_cases::run_record(record_v3_cases::first_journal());
    ProgramRunRecordData d;
    d.owner_scope         = inv.owner_scope;
    d.run_id              = inv.run_id;
    d.program_version_id  = inv.program_version_id;
    d.bundle_id           = base.bundle_id();
    d.binding_fingerprint = base.binding_fingerprint();
    d.invocation          = inv;
    d.child_depth         = base.child_depth();
    d.continuation        = journal.continuation;
    d.continuation.fence  = 1;
    d.remaining_budget    = journal.remaining_budget;
    d.journal_head        = journal.id;
    d.event_sequence      = base.event_sequence();
    d.effect_sequence     = base.effect_sequence();
    d.created_at_ms       = base.created_at_ms();
    d.updated_at_ms       = base.updated_at_ms();
    if (terminal_result.has_value()) {
        d.continuation.state = ContinuationState::Completed;
        d.exact_checkpoint   = terminal_result->checkpoint();
    } else {
        d.exact_checkpoint = journal.core_checkpoint;
    }
    d.terminal_result = std::move(terminal_result);
    return ProgramRunRecord::create(std::move(d), IdentityRule::Shallow);
}

TEST(RecordV3StreamShallow, ColdAndWarmPointReadsProveShallowStreamsWithoutStrictParsesAndVerifyPeers) {
    ShallowStreamSchema schema;
    CodecProfileTable   profiles;
    const ContainerRules rules   = container_rules(1u << 24, 300);
    const std::uint64_t  profile = profiles.intern(
        CodecProfile{rules.container_versions.front(), rules.write_field_table_version, 0, std::nullopt,
                     std::nullopt, std::nullopt, 4},
        rules);
    const StreamReadEnv env(profiles, rules, nullptr, &schema.data);

    const RunInvocation          inv1 = record_v3_cases::invocation();
    const ProgramJournalRecord   j1   = record_v3_cases::first_journal();
    const CoreCheckpointIdentity cp2{"main", record_v3_cases::digest('c'),
                                     program_root_core_thread_id(j1.run_id, record_v3_cases::digest('c')),
                                     "checkpoint-2", 1};
    const ProgramJournalRecord   j2 = ProgramJournalRecord::create(
        {j1.id, j1.run_id, j1.program_version_id, j1.bundle_id, 2, {"root", ContinuationState::Completed, 1, 1},
         j1.remaining_budget, {}, cp2, 20});
    const ProgramResult    res1 = make_stream_terminal_result(inv1, j2, 1);
    const ProgramRunRecord run1 = make_shallow_stream_run(inv1, j1, std::nullopt);
    const ProgramRunRecord run2 = make_shallow_stream_run(inv1, j2, res1);

    MemorySource     source;
    RecordingKeptFrames kept;
    constexpr std::uint64_t kPeerSubj = 100;
    constexpr std::uint64_t kRunSubj  = 7;

    // Peer segment 1: holds child result.
    {
        TransactionEncoder enc(kLimits, schema.data);
        const std::size_t  peer_seg = enc.add_segment(StreamScope{StreamKind::Run, 1, {}, {}});
        (void)enc.add_record(peer_seg, res1.serialize_canonical());
        const Segment seg = encode_segment(profile, 0, enc.finish()[peer_seg], profiles, rules);
        source.held.emplace(SegmentKey{StreamKind::Run, kPeerSubj, 1},
                            StoredSegment{SegmentKey{StreamKind::Run, kPeerSubj, 1}, seg, std::nullopt});
    }

    // Run segment 1: holds event, journal_1, inv1, run1.
    SegmentHeader hdr1{};
    {
        TransactionEncoder enc(kLimits, schema.data);
        const std::size_t  seg1 = enc.add_segment(StreamScope{StreamKind::Run, 1, {}, {}});
        (void)enc.add_record(seg1, event_text(1));
        (void)enc.add_record(seg1, j1.serialize_canonical());
        (void)enc.add_record(seg1, inv1.serialize_canonical());
        (void)enc.add_record(seg1, run1.serialize_canonical());
        const Segment seg = encode_segment(profile, 0, enc.finish()[seg1], profiles, rules);
        hdr1              = decode_segment_header(seg.header);
        source.held.emplace(SegmentKey{StreamKind::Run, kRunSubj, 1},
                            StoredSegment{SegmentKey{StreamKind::Run, kRunSubj, 1}, seg, std::nullopt});
    }

    // Run segment 2: holds j2 and run2 (naming inv1 from segment 1 and res1 from peer segment).
    SegmentHeader hdr2{};
    {
        const WriteScope ws =
            build_write_scope(env, source, StreamKind::Run, kRunSubj, StreamHead{1, hdr1}, profile, false);
        const std::vector<TransactionPeer> peers{{StreamKind::Run, kPeerSubj, 1}};
        TransactionEncoder                 enc_with_peer(kLimits, schema.data);
        const std::size_t                  p = enc_with_peer.add_segment(StreamScope{StreamKind::Run, 1, {}, {}});
        (void)enc_with_peer.add_record(p, res1.serialize_canonical());
        const std::size_t r = enc_with_peer.add_segment(ws.scope);
        (void)enc_with_peer.add_record(r, j2.serialize_canonical());
        (void)enc_with_peer.add_record(r, run2.serialize_canonical());
        const Segment seg_with_peer =
            encode_segment(profile, ws.index_in_frame, enc_with_peer.finish()[r], profiles, rules);
        hdr2 = decode_segment_header(seg_with_peer.header);
        source.held.emplace(
            SegmentKey{StreamKind::Run, kRunSubj, 2},
            StoredSegment{SegmentKey{StreamKind::Run, kRunSubj, 2}, seg_with_peer,
                          encode_transaction_peers(peers)});
    }

    // Cold read + verify_entry: the strict parses and canonicalisations are counted exactly (the parse of an earlier record's text for the
    // expansion of a record that names it is a counted parse).
    neograph::program::detail::V3WorkCounts cold_counts{};
    neograph::program::detail::reset_v3_work_counts();
    neograph::program::detail::reset_record_json_parse_count();
    {
        PointRead read = assemble_point_read(env, source, SegmentKey{StreamKind::Run, kRunSubj, 2}, &kept);
        for (std::size_t i = 0; i < read.header.entry_count; ++i) {
            read.decoder.verify_entry(read.target, i);
        }
        cold_counts = neograph::program::detail::v3_work_counts();
        // The expansion of a record that names an earlier one is parsed from the earlier one's text: counted.
        EXPECT_EQ(cold_counts.strict_parses, 2u);
        EXPECT_EQ(cold_counts.canonicalisations, 16u);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);
        ASSERT_NE(read.head_frame, nullptr);
        kept.frames.emplace(SegmentKey{StreamKind::Run, kRunSubj, 2}, std::pair{hdr2, read.head_frame});
    }

    // Warm read using KeptFrames executes no strict parse and fewer canonicalisations than the cold read.
    neograph::program::detail::reset_v3_work_counts();
    neograph::program::detail::reset_record_json_parse_count();
    {
        PointRead warm = assemble_point_read(env, source, SegmentKey{StreamKind::Run, kRunSubj, 2}, &kept);
        for (std::size_t i = 0; i < warm.header.entry_count; ++i) {
            warm.decoder.verify_entry(warm.target, i);
        }
        const auto warm_counts = neograph::program::detail::v3_work_counts();
        EXPECT_EQ(warm_counts.strict_parses, 0u);
        EXPECT_EQ(warm_counts.canonicalisations, 5u);
        EXPECT_LT(warm_counts.canonicalisations, cold_counts.canonicalisations);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);
    }

    // Tampered peer ProgramResult tuple with intact own_id header must fail IdMismatch.
    {
        TransactionEncoder alt_enc(kLimits, schema.data);
        const std::size_t  alt_seg = alt_enc.add_segment(StreamScope{StreamKind::Run, 1, {}, {}});
        (void)alt_enc.add_record(alt_seg, make_stream_terminal_result(inv1, j2, 9).serialize_canonical());
        const auto alt_entries = alt_enc.finish()[alt_seg];

        MemorySource damaged = source;
        auto         decoded_peer =
            decode_segment(damaged.held.at(SegmentKey{StreamKind::Run, kPeerSubj, 1}).segment, profiles, rules);
        decoded_peer.entries[0].tuple = alt_entries[0].tuple;
        damaged.held.at(SegmentKey{StreamKind::Run, kPeerSubj, 1}).segment =
            encode_segment(profile, 0, decoded_peer.entries, profiles, rules);
        expect_refusal(
            [&] {
                PointRead bad = assemble_point_read(env, damaged, SegmentKey{StreamKind::Run, kRunSubj, 2});
                for (std::size_t i = 0; i < bad.header.entry_count; ++i) {
                    bad.decoder.verify_entry(bad.target, i);
                }
            },
            RecordV3ErrorCode::IdMismatch, "tampered peer result tuple in stream point read");
    }

    // Legacy Text stream cold check computes 4 identity hashes (never hashes invocation content_digest).
    {
        MemorySource       text_source;
        const auto         text_run = record_v3_cases::run_record(j1);
        TransactionEncoder enc(kLimits, schema.data);
        const std::size_t  seg1 = enc.add_segment(StreamScope{StreamKind::Run, 1, {}, {}});
        (void)enc.add_record(seg1, event_text(1));
        (void)enc.add_record(seg1, j1.serialize_canonical());
        (void)enc.add_record(seg1, inv1.serialize_canonical());
        (void)enc.add_record(seg1, text_run.serialize_canonical());
        const Segment       seg     = encode_segment(profile, 0, enc.finish()[seg1], profiles, rules);
        const SegmentHeader t_hdr1  = decode_segment_header(seg.header);
        text_source.held.emplace(SegmentKey{StreamKind::Run, 50, 1},
                                 StoredSegment{SegmentKey{StreamKind::Run, 50, 1}, seg, std::nullopt});
        neograph::program::detail::reset_v3_work_counts();
        (void)build_write_state(env, text_source, StreamKind::Run, 50, StreamHead{1, t_hdr1}, profile, false);
        EXPECT_EQ(neograph::program::detail::v3_work_counts().identity_hashes, 4u);
    }
}

TEST(RecordV3StreamShallow, SameAndNextRestartFramesRefuseSameOwnIdInvocationWithAlteredIdempotencyKey) {
    ShallowStreamSchema schema;
    CodecProfileTable   profiles;
    const ContainerRules rules   = container_rules(1u << 24, 300);
    const std::uint64_t  profile = profiles.intern(
        CodecProfile{rules.container_versions.front(), rules.write_field_table_version, 0, std::nullopt,
                     std::nullopt, std::nullopt, 2},
        rules);
    const StreamReadEnv env(profiles, rules, nullptr, &schema.data);

    RunInvocation inv1 = record_v3_cases::invocation();
    inv1.idempotency_key = "idem-1";
    RunInvocation inv2 = inv1;
    inv2.idempotency_key = "idem-2";
    ASSERT_EQ(inv1.id(), inv2.id());

    const ProgramJournalRecord j1 = record_v3_cases::first_journal();
    const ProgramJournalRecord j2 = ProgramJournalRecord::create(
        {j1.id, j1.run_id, j1.program_version_id, j1.bundle_id, 2, {"root", ContinuationState::Running, 1, 1},
         j1.remaining_budget, {}, std::nullopt, 20});
    const ProgramJournalRecord j3 = ProgramJournalRecord::create(
        {j2.id, j1.run_id, j1.program_version_id, j1.bundle_id, 3, {"root", ContinuationState::Running, 1, 1},
         j1.remaining_budget, {}, std::nullopt, 30});

    const ProgramRunRecord run1 = make_shallow_stream_run(inv1, j1, std::nullopt);
    const ProgramRunRecord run2 = make_shallow_stream_run(inv2, j2, std::nullopt);
    const ProgramRunRecord run3 = make_shallow_stream_run(inv2, j3, std::nullopt);

    MemorySource source;
    SegmentHeader hdr1{};
    {
        TransactionEncoder enc(kLimits, schema.data);
        const std::size_t  s1 = enc.add_segment(StreamScope{StreamKind::Run, 1, {}, {}});
        (void)enc.add_record(s1, event_text(1));
        (void)enc.add_record(s1, j1.serialize_canonical());
        (void)enc.add_record(s1, inv1.serialize_canonical());
        (void)enc.add_record(s1, run1.serialize_canonical());
        const Segment seg = encode_segment(profile, 0, enc.finish()[s1], profiles, rules);
        hdr1              = decode_segment_header(seg.header);
        source.held.emplace(SegmentKey{StreamKind::Run, 7, 1},
                            StoredSegment{SegmentKey{StreamKind::Run, 7, 1}, seg, std::nullopt});
    }

    // Same frame (seq 2): encoder refuses altered-idempotency_key RunInvocation.
    {
        const WriteScope ws2 =
            build_write_scope(env, source, StreamKind::Run, 7, StreamHead{1, hdr1}, profile, false);
        TransactionEncoder enc(kLimits, schema.data);
        const std::size_t  s2 = enc.add_segment(ws2.scope);
        const auto         route = [&](StreamKind) -> std::optional<std::size_t> { return s2; };
        expect_refusal([&] { (void)enc.add_record_tree(s2, run2.serialize_canonical(), route); },
                       RecordV3ErrorCode::DuplicateEntry, "same frame tree");
        expect_refusal([&] { (void)enc.add_record(s2, run2.serialize_canonical()); },
                       RecordV3ErrorCode::ReferenceMismatch, "same frame ref");
    }

    // Write valid segment 2 (event 2 + j2) to cross frame boundary K=2 to segment 3 (new restart frame).
    SegmentHeader hdr2{};
    {
        const WriteScope ws2 =
            build_write_scope(env, source, StreamKind::Run, 7, StreamHead{1, hdr1}, profile, false);
        TransactionEncoder enc(kLimits, schema.data);
        const std::size_t  s2 = enc.add_segment(ws2.scope);
        (void)enc.add_record(s2, event_text(2));
        (void)enc.add_record(s2, j2.serialize_canonical());
        const Segment seg = encode_segment(profile, ws2.index_in_frame, enc.finish()[s2], profiles, rules);
        hdr2              = decode_segment_header(seg.header);
        source.held.emplace(SegmentKey{StreamKind::Run, 7, 2},
                            StoredSegment{SegmentKey{StreamKind::Run, 7, 2}, seg, std::nullopt});
    }

    // Next restart frame (seq 3, index_in_frame == 0): encoder still sees inv1 via first_segment and refuses.
    {
        const WriteScope ws3 =
            build_write_scope(env, source, StreamKind::Run, 7, StreamHead{2, hdr2}, profile, false);
        ASSERT_EQ(ws3.index_in_frame, 0u);
        TransactionEncoder enc(kLimits, schema.data);
        const std::size_t  s3 = enc.add_segment(ws3.scope);
        const auto         route = [&](StreamKind) -> std::optional<std::size_t> { return s3; };
        expect_refusal([&] { (void)enc.add_record_tree(s3, run3.serialize_canonical(), route); },
                       RecordV3ErrorCode::DuplicateEntry, "next restart frame tree");
        expect_refusal([&] { (void)enc.add_record(s3, run3.serialize_canonical()); },
                       RecordV3ErrorCode::ReferenceMismatch, "next restart frame ref");
    }

    // Craft stored segment 3 holding inv2's entry alongside run3: read, write-state, and replay refuse DuplicateEntry.
    {
        TransactionEncoder standalone(kLimits, schema.data);
        const std::size_t  seg = standalone.add_segment(StreamScope{StreamKind::Run, 1, {}, {}});
        (void)standalone.add_record(seg, inv2.serialize_canonical());
        (void)standalone.add_record(seg, run3.serialize_canonical());
        const auto crafted_entries = standalone.finish()[seg];

        MemorySource forged = source;
        forged.held.emplace(SegmentKey{StreamKind::Run, 7, 3},
                            StoredSegment{SegmentKey{StreamKind::Run, 7, 3},
                                          encode_segment(profile, 0, crafted_entries, profiles, rules),
                                          std::nullopt});
        expect_refusal([&] { (void)assemble_point_read(env, forged, SegmentKey{StreamKind::Run, 7, 3}); },
                       RecordV3ErrorCode::DuplicateEntry, "point read next restart frame");

        const SegmentHeader hdr3 = decode_segment_header(forged.held.at(SegmentKey{StreamKind::Run, 7, 3}).segment.header);
        expect_refusal(
            [&] { (void)build_write_state(env, forged, StreamKind::Run, 7, StreamHead{3, hdr3}, profile, false); },
            RecordV3ErrorCode::DuplicateEntry, "build_write_state past restart frame");

        StreamReplay replay(env, forged, StreamKind::Run, 7, 3);
        EXPECT_TRUE(replay.next().has_value());
        EXPECT_TRUE(replay.next().has_value());
        expect_refusal([&] { (void)replay.next(); }, RecordV3ErrorCode::DuplicateEntry,
                       "replay next restart frame");
    }
}

TEST(RecordV3StreamShallow, StreamReplayPopulatesAndChecksContentDigestsIdenticallyToBuildScope) {
    ShallowStreamSchema schema;
    const RunInvocation inv1    = record_v3_cases::invocation();
    const std::string   inv1_cd = RunInvocationAccess::content_digest(inv1);
    const ProgramJournalRecord j1 = record_v3_cases::first_journal();
    const CoreCheckpointIdentity cp2{"main", record_v3_cases::digest('c'),
                                     program_root_core_thread_id(j1.run_id, record_v3_cases::digest('c')),
                                     "checkpoint-2", 1};
    const ProgramJournalRecord j2 = ProgramJournalRecord::create(
        {j1.id, j1.run_id, j1.program_version_id, j1.bundle_id, 2, {"root", ContinuationState::Completed, 1, 1},
         j1.remaining_budget, {}, cp2, 20});
    const ProgramResult    res1    = make_stream_terminal_result(inv1, j2, 1);
    const ProgramRunRecord run1    = make_shallow_stream_run(inv1, j1, res1);

    const auto run_two_segment_case = [&](std::uint64_t restart_frame_k, bool check_frame_prefix) {
        CodecProfileTable   profiles;
        const ContainerRules rules   = container_rules(1u << 24, 300);
        const std::uint64_t  profile = profiles.intern(
            CodecProfile{rules.container_versions.front(), rules.write_field_table_version, 0, std::nullopt,
                         std::nullopt, std::nullopt, restart_frame_k},
            rules);
        const StreamReadEnv env(profiles, rules, nullptr, &schema.data);

        MemorySource            source;
        constexpr std::uint64_t kPeerSubj = 100;
        constexpr std::uint64_t kRunSubj  = 7;

        {
            TransactionEncoder enc(kLimits, schema.data);
            const std::size_t  peer_seg = enc.add_segment(StreamScope{StreamKind::Run, 1, {}, {}});
            (void)enc.add_record(peer_seg, res1.serialize_canonical());
            const Segment seg = encode_segment(profile, 0, enc.finish()[peer_seg], profiles, rules);
            source.held.emplace(SegmentKey{StreamKind::Run, kPeerSubj, 1},
                                StoredSegment{SegmentKey{StreamKind::Run, kPeerSubj, 1}, seg, std::nullopt});
        }

        SegmentHeader hdr1{};
        {
            const std::vector<TransactionPeer> peers{{StreamKind::Run, kPeerSubj, 1}};
            TransactionEncoder                 enc(kLimits, schema.data);
            const std::size_t                  p = enc.add_segment(StreamScope{StreamKind::Run, 1, {}, {}});
            (void)enc.add_record(p, res1.serialize_canonical());
            const std::size_t r = enc.add_segment(StreamScope{StreamKind::Run, 1, {}, {}});
            (void)enc.add_record(r, event_text(1));
            (void)enc.add_record(r, j1.serialize_canonical());
            (void)enc.add_record(r, inv1.serialize_canonical());
            (void)enc.add_record(r, run1.serialize_canonical());
            const Segment seg = encode_segment(profile, 0, enc.finish()[r], profiles, rules);
            hdr1              = decode_segment_header(seg.header);
            source.held.emplace(SegmentKey{StreamKind::Run, kRunSubj, 1},
                                StoredSegment{SegmentKey{StreamKind::Run, kRunSubj, 1}, seg,
                                              encode_transaction_peers(peers)});
        }

        {
            const WriteScope ws2 =
                build_write_scope(env, source, StreamKind::Run, kRunSubj, StreamHead{1, hdr1}, profile, false);
            TransactionEncoder enc(kLimits, schema.data);
            const std::size_t  s2 = enc.add_segment(ws2.scope);
            (void)enc.add_record(s2, event_text(2));
            (void)enc.add_record(s2, j2.serialize_canonical());
            const Segment seg = encode_segment(profile, ws2.index_in_frame, enc.finish()[s2], profiles, rules);
            source.held.emplace(SegmentKey{StreamKind::Run, kRunSubj, 2},
                                StoredSegment{SegmentKey{StreamKind::Run, kRunSubj, 2}, seg, std::nullopt});
        }

        StreamReplay                   replay(env, source, StreamKind::Run, kRunSubj, 2);
        const std::optional<ReplayedSegment> seg1 = replay.next();
        const std::optional<ReplayedSegment> seg2 = replay.next();
        ASSERT_TRUE(seg1.has_value());
        ASSERT_TRUE(seg2.has_value());
        EXPECT_FALSE(replay.next().has_value());

        const StreamScope built = build_scope(env, source, SegmentKey{StreamKind::Run, kRunSubj, 2});
        expect_same_scope(seg2->scope, built, "replay vs build_scope");

        const auto* inv_fmt = find_format(schema.data, "neograph-program-run-invocation");
        ASSERT_NE(inv_fmt, nullptr);
        ASSERT_EQ(seg2->scope.first_segment.size(), built.first_segment.size());
        bool saw_inv_first = false;
        for (std::size_t i = 0; i < built.first_segment.size(); ++i) {
            EXPECT_EQ(seg2->scope.first_segment[i].content_digest, built.first_segment[i].content_digest)
                << "first_segment entry " << i;
            if (built.first_segment[i].format_code == inv_fmt->code) {
                saw_inv_first = true;
                EXPECT_EQ(seg2->scope.first_segment[i].content_digest, inv1_cd);
            }
        }
        EXPECT_TRUE(saw_inv_first);

        if (check_frame_prefix) {
            ASSERT_EQ(seg2->scope.frame_prefix.size(), built.frame_prefix.size());
            bool saw_inv_prefix = false;
            for (std::size_t i = 0; i < built.frame_prefix.size(); ++i) {
                EXPECT_EQ(seg2->scope.frame_prefix[i].content_digest, built.frame_prefix[i].content_digest)
                    << "frame_prefix entry " << i;
                if (built.frame_prefix[i].format_code == inv_fmt->code) {
                    saw_inv_prefix = true;
                    EXPECT_EQ(seg2->scope.frame_prefix[i].content_digest, inv1_cd);
                }
            }
            EXPECT_TRUE(saw_inv_prefix);
        }
    };

    run_two_segment_case(1u, false);
    run_two_segment_case(2u, true);
}

TEST(RecordV3StreamSeeded, SeededStreamStartingAboveOneReplaysRestartsAndWalksBackwardCleanly) {
    ShallowStreamSchema schema;
    CodecProfileTable   profiles;
    const ContainerRules rules   = container_rules(1u << 24, 300);
    const std::uint64_t  profile = profiles.intern(
        CodecProfile{rules.container_versions.front(), rules.write_field_table_version, 0, std::nullopt,
                     std::nullopt, std::nullopt, 2},
        rules);
    const StreamReadEnv env(profiles, rules, nullptr, &schema.data);

    struct SeededSource final : SegmentSource {
        std::map<SegmentKey, StoredSegment> held;
        std::vector<SegmentKey>             requested;
        std::uint64_t                       first_seq = 5;

        std::vector<std::optional<StoredSegment>> fetch(std::span<const SegmentKey> keys) override {
            std::vector<std::optional<StoredSegment>> out;
            out.reserve(keys.size());
            for (const SegmentKey& key : keys) {
                requested.push_back(key);
                const auto it = held.find(key);
                out.push_back(it == held.end() ? std::nullopt : std::optional<StoredSegment>(it->second));
            }
            return out;
        }

        std::uint64_t stream_first_sequence(StreamKind, std::uint64_t) const override { return first_seq; }
    };

    SeededSource                  source;
    std::optional<StreamHead>     head;
    std::vector<SegmentHeader>    headers;
    constexpr std::uint64_t       kSubject = 42;
    const std::vector<std::uint64_t> expected_idx{0u, 1u, 0u, 1u};
    for (std::uint64_t i = 0; i < 4; ++i) {
        const std::uint64_t seq = 5u + i;
        const WriteScope ws =
            build_write_scope(env, source, StreamKind::Run, kSubject, head, profile, false, 5u);
        ASSERT_EQ(ws.sequence, seq);
        ASSERT_EQ(ws.index_in_frame, expected_idx[i]);
        TransactionEncoder enc(kLimits, schema.data);
        const std::size_t  seg_idx = enc.add_segment(ws.scope);
        (void)enc.add_record(seg_idx, event_text(seq));
        const Segment       seg = encode_segment(profile, ws.index_in_frame, enc.finish()[seg_idx], profiles, rules);
        const SegmentHeader hdr = decode_segment_header(seg.header);
        headers.push_back(hdr);
        source.held.emplace(SegmentKey{StreamKind::Run, kSubject, seq},
                            StoredSegment{SegmentKey{StreamKind::Run, kSubject, seq}, seg, std::nullopt});
        head = StreamHead{seq, hdr};
    }

    // build_write_state tracks frame_start=7 and first_sequence=5 at seq=8 (following seq=7, index_in_frame=0).
    {
        const CheckedWriteScope state =
            build_write_state(env, source, StreamKind::Run, kSubject, StreamHead{7u, headers[2]}, profile, false, nullptr, 5u);
        EXPECT_EQ(state.sequence, 8u);
        EXPECT_EQ(state.index_in_frame, 1u);
        EXPECT_EQ(state.frame.first_sequence, 5u);
        EXPECT_EQ(state.frame.frame_start, 7u);
    }

    // StreamReplay from 5..8 yields every seeded segment without ever asking source for seq < 5.
    {
        source.requested.clear();
        StreamReplay               replay(env, source, StreamKind::Run, kSubject, 8u, 5u);
        std::vector<std::uint64_t> seen;
        while (std::optional<CheckedReplayedSegment> next = replay.next_checked()) {
            seen.push_back(next->sequence);
        }
        EXPECT_EQ(seen, (std::vector<std::uint64_t>{5u, 6u, 7u, 8u}));
        for (const SegmentKey& req : source.requested) {
            EXPECT_GE(req.sequence, 5u);
        }
    }

    // StreamFrameReader backward walk 8 -> 7 -> 6 -> 5 succeeds with zero fetches < 5.
    {
        source.requested.clear();
        StreamFrameReader reader(env, source, StreamKind::Run, kSubject, false, 5u);
        for (const std::uint64_t seq : {8u, 7u, 6u, 5u}) {
            const CheckedReplayedSegment seg = reader.read(seq);
            EXPECT_EQ(seg.sequence, seq);
            EXPECT_FALSE(reader.last_target_absent());
        }
        for (const SegmentKey& req : source.requested) {
            EXPECT_GE(req.sequence, 5u);
        }
    }

    // Corrupted first_sequence header (index_in_frame != 0) fails closed.
    {
        SeededSource  tampered = source;
        StoredSegment seg5     = tampered.held.at(SegmentKey{StreamKind::Run, kSubject, 5u});
        SegmentHeader bad_hdr  = headers[0];
        bad_hdr.index_in_frame = 1;
        seg5.segment.header    = encode_segment_header(bad_hdr);
        tampered.held.insert_or_assign(SegmentKey{StreamKind::Run, kSubject, 5u}, std::move(seg5));

        expect_refusal(
            [&] {
                StreamReplay replay(env, tampered, StreamKind::Run, kSubject, 8u, 5u);
                (void)replay.next();
            },
            RecordV3ErrorCode::BadFramePosition, "replay tampered seeded first segment");
        expect_refusal(
            [&] {
                StreamFrameReader reader(env, tampered, StreamKind::Run, kSubject, false, 5u);
                (void)reader.read(6u);
            },
            RecordV3ErrorCode::FrameBroken, "backward reader tampered seeded first segment");
        expect_refusal(
            [&] { (void)build_write_scope(env, tampered, StreamKind::Run, kSubject, StreamHead{5u, bad_hdr}, profile, false, 5u); },
            RecordV3ErrorCode::BadFramePosition, "build_write_scope tampered seeded first segment");
    }

    // Missing first_sequence segment fails closed.
    {
        SeededSource missing = source;
        missing.held.erase(SegmentKey{StreamKind::Run, kSubject, 5u});
        expect_refusal(
            [&] {
                StreamFrameReader reader(env, missing, StreamKind::Run, kSubject, false, 5u);
                (void)reader.read(6u);
            },
            RecordV3ErrorCode::FrameBroken, "backward reader missing seeded first segment");
    }
}

}  // namespace
}  // namespace neograph::program::detail::record_v3

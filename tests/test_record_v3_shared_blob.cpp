#include "fixtures/memory_v3_reads_fixtures.h"
#include "memory_transition_store_shadow.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_cbor.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "record_v3_stream.h"
#include "record_v3_tuple.h"
#include "record_v3_typed.h"

#include "../src/core/canonical_json.h"
#include "../src/core/json_tree.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::detail::record_v3 {
namespace {

constexpr RecordLimits kLimits{300};

class ScopedNextConfigurationHook {
public:
    template <typename Fn>
    explicit ScopedNextConfigurationHook(Fn&& fn) {
        InMemoryStoreShadowAccess::set_next_configuration_hook(std::forward<Fn>(fn));
    }
    ~ScopedNextConfigurationHook() { InMemoryStoreShadowAccess::clear_next_configuration_hook(); }

    ScopedNextConfigurationHook(const ScopedNextConfigurationHook&)            = delete;
    ScopedNextConfigurationHook& operator=(const ScopedNextConfigurationHook&) = delete;
};

json make_large_object(std::string_view tag, std::size_t payload_bytes = 5000, char fill = 'x') {
    json nested         = json::object();
    nested["tag"]       = std::string(tag);
    nested["blob_text"] = std::string(payload_bytes, fill);
    json root           = json::object();
    root["kind"]        = "shared_context";
    root["inner"]       = std::move(nested);
    return root;
}

json make_flat_large_object(std::string_view tag, std::size_t piece_bytes = 400, char fill = 'x') {
    json root    = json::object();
    root["tag"]  = std::string(tag);
    root["k1"]   = std::string(piece_bytes, fill);
    root["k2"]   = std::string(piece_bytes, fill);
    root["k3"]   = std::string(piece_bytes, fill);
    root["k4"]   = std::string(piece_bytes, fill);
    return root;
}

std::string hex_digest_with_index(char prefix, std::size_t idx) {
    char suffix[9]{};
    std::snprintf(suffix, sizeof(suffix), "%08zx", idx);
    return "sha256:" + std::string(56, prefix) + std::string(suffix);
}

bool cbor_tree_contains_major2(CborReader& reader) {
    const CborHead head = reader.peek_head();
    switch (head.major) {
        case 0:
            (void)reader.read_uint();
            return false;
        case 1:
            (void)reader.read_int();
            return false;
        case 2:
            (void)reader.read_bytes();
            return true;
        case 3:
            (void)reader.read_text();
            return false;
        case 4: {
            const std::uint64_t count = reader.read_array();
            for (std::uint64_t i = 0; i < count; ++i) {
                if (cbor_tree_contains_major2(reader)) return true;
            }
            return false;
        }
        case 5: {
            const std::uint64_t count = reader.read_map();
            for (std::uint64_t i = 0; i < count; ++i) {
                if (cbor_tree_contains_major2(reader)) return true;
                if (cbor_tree_contains_major2(reader)) return true;
            }
            return false;
        }
        case 7:
            if (head.info == 20 || head.info == 21) {
                (void)reader.read_bool();
                return false;
            }
            if (head.info == 22) {
                reader.read_null();
                return false;
            }
            (void)reader.read_float64();
            return false;
        default:
            return false;
    }
}

class MapSharedBlobResolver final : public SharedBlobResolver {
public:
    void insert_raw(std::string digest, std::uint64_t codec, std::uint64_t raw_len, std::uint64_t rel_depth,
                    std::string body, std::size_t max_depth = 300) {
        raw_.emplace(std::move(digest), RawRow{codec, raw_len, rel_depth, std::move(body), max_depth});
    }

    std::optional<ResolvedSharedBlob> resolve(std::string_view digest_32, bool record_slot,
                                              bool bypass_cache) override {
        (void)bypass_cache;
        if (const auto raw_it = raw_.find(std::string(digest_32)); raw_it != raw_.end()) {
            return verify_and_decode_shared_blob(digest_32, raw_it->second.codec, raw_it->second.raw_len,
                                                 raw_it->second.rel_depth, raw_it->second.body,
                                                 raw_it->second.max_depth, record_slot);
        }
        return std::nullopt;
    }

private:
    struct RawRow {
        std::uint64_t codec     = 0;
        std::uint64_t raw_len   = 0;
        std::uint64_t rel_depth = 0;
        std::string   body;
        std::size_t   max_depth = 300;
    };

    std::map<std::string, RawRow> raw_;
};

template <typename Fn>
RecordV3ErrorCode expect_record_v3_error(Fn&& fn) {
    try {
        fn();
        ADD_FAILURE() << "expected RecordV3Error";
    } catch (const RecordV3Error& err) {
        return err.code();
    }
    return RecordV3ErrorCode::CorruptBody;
}

TEST(RecordV3SharedBlob, CodecThresholdOneHopAndVersionGates) {
    const json large_flat = make_flat_large_object("large", 400);
    const json small      = json::parse(R"({"small":"value","n":42})");

    // threshold == 0 disables blob extraction even under container_version = 2.
    {
        SharedBlobStager         disabled(0, nullptr);
        std::string              cbor;
        std::vector<std::string> digests;
        encode_json_value(cbor, large_flat, kLimits.max_depth, 2, &disabled, &digests);
        EXPECT_TRUE(digests.empty());
        EXPECT_TRUE(disabled.take_all_staged_blobs().empty());
        CborReader check_inline(cbor);
        EXPECT_FALSE(cbor_tree_contains_major2(check_inline));
    }

    // Small values (< threshold) stay inline; large flat container (>= threshold) becomes top-level major 2 leaf blob.
    SharedBlobStager         stager(1024, nullptr);
    std::string              small_cbor;
    std::vector<std::string> small_digests;
    encode_json_value(small_cbor, small, kLimits.max_depth, 2, &stager, &small_digests);
    EXPECT_TRUE(small_digests.empty());

    std::string              large_cbor;
    std::vector<std::string> large_digests;
    encode_json_value(large_cbor, large_flat, kLimits.max_depth, 2, &stager, &large_digests);
    ASSERT_EQ(large_digests.size(), 1U);
    ASSERT_EQ(large_digests[0].size(), kOwnIdBytes);

    CborReader top_reader(large_cbor);
    ASSERT_EQ(top_reader.peek_head().major, 2U);
    EXPECT_EQ(top_reader.read_bytes(), large_digests[0]);
    EXPECT_TRUE(top_reader.at_end());

    const auto staged = stager.take_all_staged_blobs();
    ASSERT_EQ(staged.size(), 1U);
    EXPECT_EQ(staged[0].digest, large_digests[0]);
    EXPECT_EQ(staged[0].digest, compute_shared_blob_digest(*staged[0].body));
    EXPECT_EQ(staged[0].codec, 0U);
    EXPECT_EQ(staged[0].raw_bytes_len, staged[0].body->size());
    EXPECT_EQ(staged[0].max_rel_depth, 1U);

    // 1-hop flat invariant: body itself contains zero major 2 tokens.
    CborReader body_reader(*staged[0].body);
    EXPECT_FALSE(cbor_tree_contains_major2(body_reader));

    // Nested container with extracted child stays inline (major 5 map) referencing the leaf blob (1-hop only).
    {
        SharedBlobStager         nested_stager(1024, nullptr);
        std::string              nested_cbor;
        std::vector<std::string> nested_digests;
        json                     outer = json::object();
        outer["kind"]                  = "outer";
        outer["inner"]                 = make_flat_large_object("inner", 400, 'n');
        encode_json_value(nested_cbor, outer, kLimits.max_depth, 2, &nested_stager, &nested_digests);
        ASSERT_EQ(nested_digests.size(), 1U);
        CborReader outer_r(nested_cbor);
        EXPECT_EQ(outer_r.peek_head().major, 5U);
        EXPECT_TRUE(cbor_tree_contains_major2(outer_r));
        const auto nested_blobs = nested_stager.take_all_staged_blobs();
        ASSERT_EQ(nested_blobs.size(), 1U);
        CborReader inner_body_r(*nested_blobs[0].body);
        EXPECT_FALSE(cbor_tree_contains_major2(inner_body_r));
    }

    // container_version = 1 rejects major 2 leaf references.
    CborReader v1_reject(large_cbor);
    EXPECT_EQ(expect_record_v3_error([&] { (void)decode_json_value(v1_reject, kLimits.max_depth); }),
              RecordV3ErrorCode::TypeMismatch);

    // container_version = 2 rejects byte strings != 32 bytes.
    std::string bad_len_cbor;
    cbor_append_bytes(bad_len_cbor, std::string(31, '\xaa'));
    MapSharedBlobResolver resolver;
    CborReader            bad_len_reader(bad_len_cbor);
    EXPECT_EQ(expect_record_v3_error([&] {
                  (void)decode_json_value(bad_len_reader, kLimits.max_depth,
                                          JsonBlobDecodeContext{2, &resolver, false, nullptr});
              }),
              RecordV3ErrorCode::TypeMismatch);

    // Round-trip decode with resolver restores exact value.
    resolver.insert_raw(staged[0].digest, 0, staged[0].raw_bytes_len, staged[0].max_rel_depth, *staged[0].body);
    CborReader v2_reader(large_cbor);
    const json decoded = decode_json_value(v2_reader, kLimits.max_depth,
                                           JsonBlobDecodeContext{2, &resolver, false, nullptr});
    EXPECT_TRUE(v2_reader.at_end());
    EXPECT_EQ(neograph::detail::canonical_json_bytes(decoded), neograph::detail::canonical_json_bytes(large_flat));
}

TEST(RecordV3SharedBlob, EmptyContainersDepthParityInlineVsOutOfLine) {
    // Threshold 1 forces even empty array [] and empty object {} (encoded size 1 byte) into shared blobs.
    for (const char* empty_text : {"[]", "{}"}) {
        const json empty_val = json::parse(empty_text);
        json       wrapped   = json::array();
        wrapped.push_back(empty_val);  // depth 2 total (outer array + empty container)

        SharedBlobStager         stager(1, nullptr);
        std::string              cbor;
        std::vector<std::string> digests;
        encode_json_value(cbor, empty_val, 1, 2, &stager, &digests);
        ASSERT_EQ(digests.size(), 1U);
        const auto staged = stager.take_all_staged_blobs();
        ASSERT_EQ(staged.size(), 1U);
        // Empty container itself must report max_rel_depth == 1, matching json_container_depth.
        EXPECT_EQ(staged[0].max_rel_depth, 1U);

        MapSharedBlobResolver resolver;
        resolver.insert_raw(staged[0].digest, 0, staged[0].raw_bytes_len, staged[0].max_rel_depth, *staged[0].body,
                            300);

        // At max_depth == 1, top-level empty container succeeds...
        CborReader ok_top(cbor);
        const json got_top = decode_json_value(ok_top, 1, JsonBlobDecodeContext{2, &resolver, false, nullptr});
        EXPECT_EQ(neograph::detail::canonical_json_bytes(got_top), empty_text);

        // ...while wrapped inside an outer array [[]] / [{}] (depth 2 > max_depth 1) fails identically with DepthExceeded.
        std::string wrapped_inline;
        encode_json_value(wrapped_inline, wrapped, 10, 1, nullptr, nullptr);
        CborReader inline_r(wrapped_inline);
        EXPECT_EQ(expect_record_v3_error([&] { (void)decode_json_value(inline_r, 1); }),
                  RecordV3ErrorCode::DepthExceeded);

        std::string wrapped_v2;
        cbor_append_array_head(wrapped_v2, 1);
        cbor_append_bytes(wrapped_v2, staged[0].digest);
        CborReader v2_r(wrapped_v2);
        EXPECT_EQ(expect_record_v3_error([&] {
                      (void)decode_json_value(v2_r, 1, JsonBlobDecodeContext{2, &resolver, false, nullptr});
                  }),
                  RecordV3ErrorCode::DepthExceeded);
    }
}

TEST(RecordV3SharedBlob, VerifyAndDecodeRefusalsForTamperingAndMalformedBodies) {
    const json               large = make_large_object("verify", 4500);
    SharedBlobStager         stager(1024, nullptr);
    std::string              cbor;
    std::vector<std::string> digests;
    encode_json_value(cbor, large, kLimits.max_depth, 2, &stager, &digests);
    const auto staged = stager.take_all_staged_blobs();
    ASSERT_EQ(staged.size(), 1U);
    const auto& blob = staged[0];

    // 1. Corrupt body (flipped while raw_bytes_len stays the same -> digest mismatch).
    std::string flipped = *blob.body;
    flipped.back() ^= 0x01;
    EXPECT_EQ(expect_record_v3_error([&] {
                  (void)verify_and_decode_shared_blob(blob.digest, blob.codec, blob.raw_bytes_len, blob.max_rel_depth,
                                                      flipped, kLimits.max_depth, true);
              }),
              RecordV3ErrorCode::CorruptBody);

    // 2. Body length mismatch.
    EXPECT_EQ(expect_record_v3_error([&] {
                  (void)verify_and_decode_shared_blob(blob.digest, blob.codec, blob.raw_bytes_len + 1,
                                                      blob.max_rel_depth, *blob.body, kLimits.max_depth, true);
              }),
              RecordV3ErrorCode::BodyLengthMismatch);

    // 3. Unknown codec != 0.
    EXPECT_EQ(expect_record_v3_error([&] {
                  (void)verify_and_decode_shared_blob(blob.digest, 1, blob.raw_bytes_len, blob.max_rel_depth,
                                                      *blob.body, kLimits.max_depth, true);
              }),
              RecordV3ErrorCode::UnknownCodec);

    // 4. max_rel_depth mismatch.
    EXPECT_EQ(expect_record_v3_error([&] {
                  (void)verify_and_decode_shared_blob(blob.digest, blob.codec, blob.raw_bytes_len,
                                                      blob.max_rel_depth + 1, *blob.body, kLimits.max_depth, true);
              }),
              RecordV3ErrorCode::CorruptBody);

    // 5. Nested major 2 inside blob body (violates flat container_version=1 body rule).
    std::string nested_blob;
    cbor_append_map_head(nested_blob, 1);
    cbor_append_text(nested_blob, "nested");
    cbor_append_bytes(nested_blob, blob.digest);
    const std::string nested_digest = compute_shared_blob_digest(nested_blob);
    EXPECT_EQ(expect_record_v3_error([&] {
                  (void)verify_and_decode_shared_blob(nested_digest, 0, nested_blob.size(), 1, nested_blob,
                                                      kLimits.max_depth, true);
              }),
              RecordV3ErrorCode::TypeMismatch);

    // 6. Non-minimal CBOR uint (0x18 0x05 instead of 0x05).
    std::string non_canon;
    cbor_append_array_head(non_canon, 1);
    non_canon.push_back(static_cast<char>(0x18));
    non_canon.push_back(static_cast<char>(0x05));
    const std::string non_canon_digest = compute_shared_blob_digest(non_canon);
    EXPECT_EQ(expect_record_v3_error([&] {
                  (void)verify_and_decode_shared_blob(non_canon_digest, 0, non_canon.size(), 1, non_canon,
                                                      kLimits.max_depth, false);
              }),
              RecordV3ErrorCode::NonMinimalHead);
}

TEST(RecordV3SharedBlob, EncoderRollbackPrunesRolledBackStagedBlobs) {
    const SchemaData&  data = schema_data();
    SharedBlobStager   stager(1024, nullptr);
    TransactionEncoder encoder(kLimits, data);
    encoder.set_shared_blob_stager(2, &stager);
    const std::size_t seg = encoder.add_segment(StreamScope{StreamKind::Run, 1, {}, {}});

    const auto        pub1    = memory_v3::first_pub("rollback-run", memory_v3::solo_budget(), 10);
    const std::string j1_text = pub1.journal_record.serialize_canonical();
    EXPECT_EQ(encoder.add_record(seg, j1_text).index, 0U);

    ProgramRunRecordData large_run_data = memory_v3::copy_run_record_data(pub1.run_record);
    large_run_data.invocation.input     = make_large_object("surviving", 4500);
    const ProgramRunRecord large_run    = ProgramRunRecord::create(large_run_data);
    EXPECT_GE(encoder.add_record(seg, large_run.serialize_canonical()).index, 1U);

    // Construct a record with a distinct run_id whose JSON fields encode and stage a blob BEFORE require_content_gives
    // detects an id mismatch and rolls back the segment state cleanly.
    auto                 bad_pub      = memory_v3::first_pub("rollback-run-bad", memory_v3::solo_budget(), 20);
    ProgramRunRecordData bad_run_data = memory_v3::copy_run_record_data(bad_pub.run_record);
    bad_run_data.invocation.input     = make_large_object("rolled-back", 4600);
    const ProgramRunRecord bad_run    = ProgramRunRecord::create(bad_run_data);

    std::string              bad_cbor;
    SharedBlobStager         probe_stager(1024, nullptr);
    std::vector<std::string> bad_digests;
    encode_json_value(bad_cbor, bad_run_data.invocation.input, kLimits.max_depth, 2, &probe_stager, &bad_digests);
    ASSERT_EQ(bad_digests.size(), 1U);

    std::string              bad_text    = bad_run.serialize_canonical();
    const std::string        orig_id_kv  = "\"id\":\"" + bad_run.id() + "\"";
    const std::string        wrong_id_kv = "\"id\":\"sha256:" + std::string(64, '0') + "\"";
    const std::size_t        id_pos      = bad_text.find(orig_id_kv);
    ASSERT_NE(id_pos, std::string::npos);
    bad_text.replace(id_pos, orig_id_kv.size(), wrong_id_kv);

    EXPECT_EQ(expect_record_v3_error([&] { (void)encoder.add_record(seg, bad_text); }),
              RecordV3ErrorCode::IdMismatch);

    const auto surviving = encoder.take_segment_blob_digests();
    ASSERT_EQ(surviving.size(), 1U);
    ASSERT_EQ(surviving[0].size(), 1U);
    EXPECT_NE(surviving[0][0], bad_digests[0]);

    const auto blobs = stager.take_staged_blobs(surviving);
    ASSERT_EQ(blobs.size(), 1U);
    EXPECT_EQ(blobs[0].digest, surviving[0][0]);
}

TEST(RecordV3SharedBlob, WriteMemoHitAndImmutableMutationCopyOnWriteSafety) {
    json doc1 = make_flat_large_object("memo-v1", 400);
    neograph::detail::JsonTree::freeze_immutable(doc1);
    const auto id1 = neograph::detail::JsonTree::root(doc1).immutable_identity();
    ASSERT_TRUE(static_cast<bool>(id1));
    EXPECT_NE(id1.imm_id, 0U);
    EXPECT_NE(id1.node_ptr, nullptr);

    SharedBlobWriteMemo      memo(4u * 1024u * 1024u);
    SharedBlobStager         stager1(1024, &memo);
    std::string              cbor1;
    std::vector<std::string> d1;
    encode_json_value(cbor1, doc1, kLimits.max_depth, 2, &stager1, &d1);
    ASSERT_EQ(d1.size(), 1U);
    const auto staged1 = stager1.take_all_staged_blobs();
    ASSERT_EQ(staged1.size(), 1U);

    // Second encode of the same frozen immutable doc hits memo and reuses the exact body shared_ptr.
    SharedBlobStager         stager2(1024, &memo);
    std::string              cbor2;
    std::vector<std::string> d2;
    encode_json_value(cbor2, doc1, kLimits.max_depth, 2, &stager2, &d2);
    ASSERT_EQ(d2, d1);
    const auto staged2 = stager2.take_all_staged_blobs();
    ASSERT_EQ(staged2.size(), 1U);
    EXPECT_EQ(staged2[0].body.get(), staged1[0].body.get());

    // Mutate a copy of doc1 -> copy-on-write must detach & produce a new digest without touching staged1.
    json doc2         = doc1;
    doc2["extra_tag"] = "mutated-copy";
    SharedBlobStager         stager3(1024, &memo);
    std::string              cbor3;
    std::vector<std::string> d3;
    encode_json_value(cbor3, doc2, kLimits.max_depth, 2, &stager3, &d3);
    ASSERT_EQ(d3.size(), 1U);
    EXPECT_NE(d3[0], d1[0]);
    const auto staged3 = stager3.take_all_staged_blobs();
    ASSERT_EQ(staged3.size(), 1U);
    EXPECT_NE(staged3[0].body.get(), staged1[0].body.get());

    EXPECT_EQ(cbor1, cbor2);
}

TEST(RecordV3SharedBlob, SharedBlobCacheRealSlotUpgradeAndEvictionOutsideMutex) {
    // Non-canonical slot float (1.0 encoded as float64) inside a container >= threshold:
    // Allowed under record_slot=false, refused with NotCanonical under record_slot=true without marking verified_slot.
    std::string body;
    cbor_append_map_head(body, 2);
    cbor_append_text(body, "num");
    cbor_append_float64(body, 1.0);
    cbor_append_text(body, "pad");
    cbor_append_text(body, std::string(1500, 'p'));
    const std::string digest = compute_shared_blob_digest(body);

    memory_v3::MemoryV3Layout layout(memory_v3::LayoutOptions{4});
    memory_v3::Stage          stage = layout.begin_stage();
    const std::uint64_t       owner = stage.owner_ordinal("owner-a");
    stage.upsert_shared_blob(
        memory_v3::SharedBlobRow{owner, digest, 0, body.size(), 1, std::make_shared<const std::string>(body)});
    ASSERT_TRUE(stage.check().ok());
    ASSERT_TRUE(stage.commit());

    // Valid float (1.5) blob of identical byte length.
    std::string good_body;
    cbor_append_map_head(good_body, 2);
    cbor_append_text(good_body, "num");
    cbor_append_float64(good_body, 1.5);
    cbor_append_text(good_body, "pad");
    cbor_append_text(good_body, std::string(1500, 'q'));
    const std::string good_digest = compute_shared_blob_digest(good_body);
    {
        memory_v3::Stage s2 = layout.begin_stage();
        s2.upsert_shared_blob(memory_v3::SharedBlobRow{owner, good_digest, 0, good_body.size(), 1,
                                                       std::make_shared<const std::string>(good_body)});
        ASSERT_TRUE(s2.check().ok());
        ASSERT_TRUE(s2.commit());
    }

    memory_v3::SharedBlobCache cache(1024u * 1024u);
    auto resolved = verify_and_decode_shared_blob(digest, 0, body.size(), 1, body, kLimits.max_depth, false);
    ASSERT_TRUE(resolved.frozen_json.has_value());
    EXPECT_FALSE(resolved.verified_slot);
    cache.put(layout.serial(), owner, digest, resolved);

    // Cache hit + slot upgrade check outside mutex: 1.0 fails without flipping verified_slot.
    auto hit = cache.find(layout.serial(), owner, digest);
    ASSERT_TRUE(hit.has_value());
    EXPECT_FALSE(hit->verified_slot);
    EXPECT_EQ(expect_record_v3_error([&] { verify_frozen_json_slot_reals(*hit->frozen_json); }),
              RecordV3ErrorCode::NotCanonical);
    auto hit_again = cache.find(layout.serial(), owner, digest);
    ASSERT_TRUE(hit_again.has_value());
    EXPECT_FALSE(hit_again->verified_slot);

    // Valid float entry upgrades cleanly and caches verified_slot=true.
    auto good_res =
        verify_and_decode_shared_blob(good_digest, 0, good_body.size(), 1, good_body, kLimits.max_depth, false);
    cache.put(layout.serial(), owner, good_digest, good_res);
    auto good_hit = cache.find(layout.serial(), owner, good_digest);
    ASSERT_TRUE(good_hit.has_value());
    verify_frozen_json_slot_reals(*good_hit->frozen_json);
    cache.upgrade_verified_slot(layout.serial(), owner, good_digest);
    auto good_upgraded = cache.find(layout.serial(), owner, good_digest);
    ASSERT_TRUE(good_upgraded.has_value());
    EXPECT_TRUE(good_upgraded->verified_slot);

    // Measure single entry size, then build a tight-budget cache holding strictly one entry -> second put evicts LRU.
    const std::size_t one_entry_bytes = cache.current_bytes() - [&] {
        memory_v3::SharedBlobCache half_probe(1024u * 1024u);
        half_probe.put(layout.serial(), owner, digest, resolved);
        return half_probe.current_bytes();
    }();
    ASSERT_GT(one_entry_bytes, 0U);
    memory_v3::SharedBlobCache tight_cache(one_entry_bytes + 8u);
    tight_cache.put(layout.serial(), owner, good_digest, good_res);
    ASSERT_EQ(tight_cache.entry_count(), 1U);
    tight_cache.put(layout.serial(), owner, digest, resolved);
    EXPECT_EQ(tight_cache.entry_count(), 1U);
    EXPECT_FALSE(tight_cache.find(layout.serial(), owner, good_digest).has_value());
    EXPECT_TRUE(tight_cache.find(layout.serial(), owner, digest).has_value());

    // Zero-budget cache drops puts cleanly.
    memory_v3::SharedBlobCache zero_cache(0);
    zero_cache.put(layout.serial(), owner, good_digest, good_res);
    EXPECT_EQ(zero_cache.entry_count(), 0U);
    EXPECT_FALSE(zero_cache.find(layout.serial(), owner, good_digest).has_value());
}

}  // namespace
}  // namespace neograph::program::detail::record_v3

namespace neograph::program::detail::memory_v3 {
namespace {

using namespace record_v3;

TEST(MemoryV3SharedBlob, MultiSegmentAppendRestartFrameChecksVisibleBlobs) {
    ScopedNextConfigurationHook hook([](Configuration& cfg) {
        cfg.restart_frame_k             = 3;
        cfg.shared_blob_threshold_bytes = 512;
    });
    InMemoryProgramTransitionStore store =
        InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{
            .write_binary_record_layout = true, .write_format = 3});

    const std::string run_id = "multi-seg-blob";
    auto              pub1   = first_pub(run_id, solo_budget(), 10);
    auto              r1     = copy_run_record_data(pub1.run_record);
    r1.invocation.input      = make_large_object("step-1", 2048, 'a');
    pub1.run_record          = ProgramRunRecord::create(std::move(r1));
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, pub1), ProgramTransitionPublishResult::Published);

    // Append steps 2..5 (crosses restart_frame_k = 3 boundary!) triggering check_segment_visible_run over seq 1..4.
    ProgramTransitionPublication prev = pub1;
    for (int step = 2; step <= 5; ++step) {
        auto nxt                 = next_pub(prev, 10 * step);
        auto nxt_data            = copy_run_record_data(nxt.run_record);
        nxt_data.event_sequence  = static_cast<std::uint64_t>(step);
        nxt.run_record           = ProgramRunRecord::create(std::move(nxt_data));
        json ev_val              = make_large_object("step-" + std::to_string(step), 2048,
                                                     static_cast<char>('a' + step));
        ev_val["step"]           = step;
        nxt.events               = {make_event(run_id, static_cast<std::uint64_t>(step), ProgramEventKind::Emit,
                                               ProgramEmitEvent{"root", std::move(ev_val)}, 10 * step)};
        ASSERT_EQ(store.compare_publish_sync(kOwner, prev.journal_record.id, 1, nxt),
                  ProgramTransitionPublishResult::Published);
        prev = std::move(nxt);
    }

    const MemoryV3Layout& layout    = InMemoryStoreShadowAccess::storage(store).layout();
    const std::uint64_t   owner_ord = *layout.find_owner(kOwner);
    EXPECT_EQ(layout.shared_blobs_for_testing(owner_ord).size(), 5U);
    EXPECT_EQ(layout.segment_blob_edges_for_testing(owner_ord).size(), 5U);

    // Cold read back after dropping caches reconstructs the full large payloads across segments.
    InMemoryStoreShadowAccess::drop_caches(store);
    const auto got_run = store.load_sync(kOwner, run_id);
    ASSERT_TRUE(got_run.has_value());
    EXPECT_EQ(got_run->invocation().input["inner"]["tag"].get<std::string>(), "step-1");
    const auto got_events = store.load_events_sync(kOwner, run_id, 0);
    ASSERT_EQ(got_events.size(), 5U);
    const auto* last_emit = std::get_if<ProgramEmitEvent>(&got_events.back().payload);
    ASSERT_NE(last_emit, nullptr);
    EXPECT_EQ(last_emit->value["step"].get<int>(), 5);
}

TEST(MemoryV3SharedBlob, StageForeignKeyMissingBlobReturnsRetryableConflict) {
    MemoryV3Layout      layout(LayoutOptions{4});
    Stage               stage = layout.begin_stage();
    const std::uint64_t owner = stage.owner_ordinal("owner-a");
    const std::uint64_t run   = stage.run_ordinal(owner, "r1");
    Segment             seg;
    seg.body   = "body";
    seg.header = encode_segment_header(SegmentHeader{0, 0, 1, seg.body.size()});
    stage.append_segment(SegmentKey{StreamKind::Run, run, 1}, std::move(seg), SegmentColumns{});
    RunRef run_ref;
    run_ref.sequence = 1;
    run_ref.fence    = 1;
    run_ref.head_id  = digest('1');
    stage.move_run_ref(run, std::nullopt, run_ref);
    stage.add_segment_blob_edge(SegmentBlobEdge{owner, StreamKind::Run, run, 1, std::string(32, '\x42')});
    const StageVerdict verdict = stage.check();
    EXPECT_FALSE(verdict.ok());
    EXPECT_EQ(verdict.kind, VerdictKind::RetryableConflict);
}

TEST(MemoryV3SharedBlob, CrossOwnerIsolationAndGarbageCollection) {
    ScopedNextConfigurationHook hook([](Configuration& cfg) { cfg.shared_blob_threshold_bytes = 512; });
    InMemoryProgramTransitionStore store =
        InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{
            .write_binary_record_layout = true, .write_format = 3});

    const json shared_payload = make_large_object("shared", 3000, 's');
    const json unique_payload = make_large_object("unique", 3000, 'u');

    auto write_run = [&](std::string_view owner_name, const std::string& run_id, const json& input_json,
                         bool complete) {
        auto pub                    = first_pub(run_id, solo_budget(), 10);
        auto data                   = copy_run_record_data(pub.run_record);
        data.owner_scope            = std::string(owner_name);
        data.invocation.owner_scope = std::string(owner_name);
        data.invocation.input       = input_json;
        pub.run_record              = ProgramRunRecord::create(std::move(data));
        ASSERT_EQ(store.compare_publish_sync(owner_name, "", 1, pub), ProgramTransitionPublishResult::Published);
        if (complete) {
            auto end                  = terminal_pub(pub, 20);
            auto ed                   = copy_run_record_data(end.run_record);
            ed.owner_scope            = std::string(owner_name);
            ed.invocation.owner_scope = std::string(owner_name);
            ed.invocation.input       = input_json;
            end.run_record            = ProgramRunRecord::create(std::move(ed));
            ASSERT_EQ(store.compare_publish_sync(owner_name, pub.journal_record.id, 1, end),
                      ProgramTransitionPublishResult::Published);
        }
    };

    // owner-a has run-drop (unique_payload, completed -> eligible for retire) and run-keep (shared_payload, active).
    write_run("owner-a", "run-drop", unique_payload, true);
    write_run("owner-a", "run-keep", shared_payload, false);
    // owner-b has the exact same unique_payload -> isolated rows and lifetimes.
    write_run("owner-b", "run-b", unique_payload, false);

    const MemoryV3Layout& pre_layout = InMemoryStoreShadowAccess::storage(store).layout();
    const std::uint64_t   ord_a      = *pre_layout.find_owner("owner-a");
    const std::uint64_t   ord_b      = *pre_layout.find_owner("owner-b");
    ASSERT_EQ(pre_layout.shared_blobs_for_testing(ord_a).size(), 2U);
    ASSERT_EQ(pre_layout.shared_blobs_for_testing(ord_b).size(), 1U);

    // Reclaim run-drop under owner-a.
    const auto gc_res =
        store.collect_garbage_sync("owner-a", {.retire_run_ids = {"run-drop"}, .backfill_missing_edges = true});
    EXPECT_EQ(gc_res.status, ProgramTransitionGcStatus::Collected);
    EXPECT_GT(gc_res.deleted_run_segments, 0U);

    // unique_payload is gone from owner-a (only shared_payload remains), while owner-b's identical digest row survives.
    const MemoryV3Layout& post_layout = InMemoryStoreShadowAccess::storage(store).layout();
    const auto            blobs_a     = post_layout.shared_blobs_for_testing(ord_a);
    const auto            blobs_b     = post_layout.shared_blobs_for_testing(ord_b);
    ASSERT_EQ(blobs_a.size(), 1U);
    ASSERT_EQ(blobs_b.size(), 1U);
    EXPECT_NE(blobs_a[0].digest, blobs_b[0].digest);
    EXPECT_EQ(post_layout.segment_blob_edges_for_testing(ord_a).size(), 1U);
    EXPECT_EQ(post_layout.segment_blob_edges_for_testing(ord_b).size(), 1U);
}

TEST(MemoryV3SharedBlob, VerifyStoredHistorySyncBypassesAllCachesAcrossStreams) {
    // 1. Run and Relation streams through InMemoryProgramTransitionStore (default threshold 4096 B).
    {
        InMemoryProgramTransitionStore store =
            InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{
                .write_binary_record_layout = true, .write_format = 3});

        auto publish_run_with_payload = [&](const std::string& run_id, const json& input_json,
                                            const RunBudget& budget) {
            auto pub              = first_pub(run_id, budget, 10);
            auto data             = copy_run_record_data(pub.run_record);
            data.invocation.input = input_json;
            pub.run_record        = ProgramRunRecord::create(std::move(data));
            return store.compare_publish_sync(kOwner, "", 1, pub);
        };

        const json run_body_json   = make_large_object("run-body", 8192);
        const json run_edge_json   = make_large_object("run-edge", 8192);
        const json rel_edge_json   = make_large_object("rel-edge", 8192);
        const json rel_tamper_json = make_large_object("rel-tamper", 8192);
        const json small_json      = json::parse(R"({"parent":"small"})");

        ASSERT_EQ(publish_run_with_payload("verify-run-body", run_body_json, solo_budget()),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(publish_run_with_payload("verify-run-edge", run_edge_json, solo_budget()),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(publish_run_with_payload("verify-rel-edge", small_json, parent_budget()),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(publish_run_with_payload("verify-rel-tamper", small_json, parent_budget()),
                  ProgramTransitionPublishResult::Published);

        auto make_large_child = [&](const std::string& parent_id, const std::string& child_id,
                                    const json& input_json) {
            ProgramChildRecord child;
            child.child_run_id = child_id;
            child.link_id      = digest('7');
            child.link_receipt = "link-" + child_id;
            child.invocation   = ProgramPersistedInvocation{input_json, child_grant(), "trace-" + child_id, parent_id, 1};
            child.state        = ProgramChildState::Publishing;
            return child;
        };

        ASSERT_EQ(store.insert_child_relation_sync(kOwner, "verify-rel-edge", 1,
                                                   make_large_child("verify-rel-edge", "child-edge", rel_edge_json))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(
            store
                .insert_child_relation_sync(kOwner, "verify-rel-tamper", 1,
                                            make_large_child("verify-rel-tamper", "child-tamper", rel_tamper_json))
                .status,
            ProgramChildRelationStatus::Applied);

        // Warm all public caches (SharedBlobCache, KeptTable, CommandEntryMemo).
        ASSERT_TRUE(store.load_sync(kOwner, "verify-run-body").has_value());
        ASSERT_TRUE(store.latest_sync(kOwner, "verify-run-body").has_value());
        ASSERT_TRUE(store.load_sync(kOwner, "verify-run-edge").has_value());
        ASSERT_TRUE(store.latest_sync(kOwner, "verify-run-edge").has_value());
        ASSERT_FALSE(store.load_child_relations_sync(kOwner, "verify-rel-edge", false).empty());
        ASSERT_TRUE(store.load_child_relation_sync(kOwner, "verify-rel-edge", "child-edge").has_value());
        ASSERT_FALSE(store.load_child_relations_sync(kOwner, "verify-rel-tamper", false).empty());
        ASSERT_TRUE(store.load_child_relation_sync(kOwner, "verify-rel-tamper", "child-tamper").has_value());

        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "verify-run-body"));
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "verify-run-edge"));
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "verify-rel-edge"));
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "verify-rel-tamper"));

        MemoryV3Layout& layout    = InMemoryStoreShadowAccess::mutable_storage(store).layout();
        const auto      owner_ord = *layout.find_owner(kOwner);
        const auto      edges     = layout.segment_blob_edges_for_testing(owner_ord);
        ASSERT_EQ(edges.size(), 4U);

        auto find_edge = [&](StreamKind kind, std::uint64_t subject_ord) -> std::optional<SegmentBlobEdge> {
            for (const auto& e : edges) {
                if (e.src_stream_kind == kind && e.src_subject_ordinal == subject_ord) {
                    return e;
                }
            }
            return std::nullopt;
        };

        // Run stream: missing edge -> StoredSegmentCorrupt(NoTableRow).
        const auto run_edge = find_edge(StreamKind::Run, *layout.find_run(owner_ord, "verify-run-edge"));
        ASSERT_TRUE(run_edge.has_value());
        layout.erase_segment_blob_edge_for_testing(*run_edge);
        try {
            store.verify_stored_history_sync(kOwner, "verify-run-edge");
            FAIL() << "expected StoredSegmentCorrupt when Run segment_blob_edge is missing";
        } catch (const StoredSegmentCorrupt& err) {
            EXPECT_EQ(err.reason(), CorruptReason::NoTableRow);
        }

        // Relation stream: missing edge -> StoredSegmentCorrupt(NoTableRow).
        const auto rel_edge = find_edge(StreamKind::Relation, *layout.find_run(owner_ord, "verify-rel-edge"));
        ASSERT_TRUE(rel_edge.has_value());
        layout.erase_segment_blob_edge_for_testing(*rel_edge);
        try {
            store.verify_stored_history_sync(kOwner, "verify-rel-edge");
            FAIL() << "expected StoredSegmentCorrupt when Relation segment_blob_edge is missing";
        } catch (const StoredSegmentCorrupt& err) {
            EXPECT_EQ(err.reason(), CorruptReason::NoTableRow);
        }

        // Run stream: body tamper with warm caches -> RecordV3Error.
        const auto run_body_edge = find_edge(StreamKind::Run, *layout.find_run(owner_ord, "verify-run-body"));
        ASSERT_TRUE(run_body_edge.has_value());
        for (const auto& blob : layout.shared_blobs_for_testing(owner_ord)) {
            if (blob.digest == run_body_edge->blob_digest) {
                std::string tampered = *blob.body;
                tampered.back() ^= 0x55;
                layout.tamper_shared_blob_body_for_testing(owner_ord, blob.digest, std::move(tampered));
                break;
            }
        }
        EXPECT_THROW(store.verify_stored_history_sync(kOwner, "verify-run-body"), RecordV3Error);

        // Relation stream: body tamper with warm caches -> RecordV3Error.
        const auto rel_tamper_edge = find_edge(StreamKind::Relation, *layout.find_run(owner_ord, "verify-rel-tamper"));
        ASSERT_TRUE(rel_tamper_edge.has_value());
        for (const auto& blob : layout.shared_blobs_for_testing(owner_ord)) {
            if (blob.digest == rel_tamper_edge->blob_digest) {
                std::string tampered = *blob.body;
                tampered.back() ^= 0x33;
                layout.tamper_shared_blob_body_for_testing(owner_ord, blob.digest, std::move(tampered));
                break;
            }
        }
        EXPECT_THROW(store.verify_stored_history_sync(kOwner, "verify-rel-tamper"), RecordV3Error);
    }

    // 2. Lineage stream: ProgramRunGeneration.runtime_state_transfer_receipt >= 4096 B JSON slot.
    {
        Both b(schema_data().configuration.restart_frame_k);
        auto make_lineage_successor_with_large_receipt = [&](const std::string& gen1_run, const std::string& gen2_run,
                                                             char tag_hex) {
            auto first = first_pub(gen1_run, solo_budget(), 10);
            attach_initial_lineage(first);
            v3_write_unchecked(b, first);
            const std::string lineage_id = first.run_lineage->lineage_id();

            auto successor = first_pub(gen2_run, solo_budget(), 30);
            const auto& previous = *first.run_lineage;
            const auto& run      = successor.run_record;

            std::vector<ProgramRuntimeStateTransferHookReference> hooks;
            hooks.reserve(48);
            for (std::size_t i = 0; i < 48; ++i) {
                hooks.push_back(ProgramRuntimeStateTransferHookReference{
                    hex_digest_with_index(tag_hex, i * 3 + 1),
                    hex_digest_with_index(tag_hex, i * 3 + 2),
                    hex_digest_with_index(tag_hex, i * 3 + 3),
                });
            }
            ProgramRuntimeStateTransferReceipt transfer(ProgramRuntimeStateTransferReceiptData{
                kOwner, lineage_id, previous.active_generation_id(), previous.id(), gen1_run,
                previous.active_run_record_id(), previous.active_journal_head(), 2, gen2_run, run.id(),
                successor.journal_record.id, {digest('d')}, digest('f'), std::move(hooks)});

            ProgramReplacementReceiptData replacement;
            replacement.owner_scope                  = kOwner;
            replacement.lineage_id                   = lineage_id;
            replacement.source_generation            = previous.active_generation();
            replacement.source_generation_id         = previous.active_generation_id();
            replacement.source_lineage_head_id       = previous.id();
            replacement.source_run_id                = gen1_run;
            replacement.source_run_record_id         = previous.active_run_record_id();
            replacement.source_journal_head          = previous.active_journal_head();
            replacement.source_program_version_id    = digest('1');
            replacement.source_bundle_id             = digest('2');
            replacement.checkpoint_coordinate_id     = digest('8');
            replacement.checkpoint_entry_id          = digest('9');
            replacement.handoff_value_identity       = digest('a');
            replacement.target_generation            = 2;
            replacement.target_run_id                = gen2_run;
            replacement.target_program_version_id    = digest('1');
            replacement.target_bundle_id             = digest('2');
            replacement.target_input_identity        = digest('d');
            replacement.target_invocation_id         = digest('e');
            replacement.target_binding_fingerprint   = digest('f');
            replacement.target_initial_run_record_id = run.id();
            replacement.target_initial_journal_head  = successor.journal_record.id;

            auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
                kOwner, lineage_id, 2, gen2_run, digest('1'), digest('2'), run.id(), successor.journal_record.id,
                previous.active_generation_id(), run.created_at_ms(), 0,
                ProgramReplacementReceipt(std::move(replacement)), std::nullopt, std::move(transfer)});
            successor.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
                kOwner, lineage_id, previous.root_run_id(), 2, generation.id(), run.id(), successor.journal_record.id,
                successor.journal_record.remaining_budget, successor.journal_record.inflight_reservation, previous.id(),
                previous.created_at_ms(), run.updated_at_ms()});
            successor.run_generation = std::move(generation);
            v3_write_unchecked(b, successor);
            return std::pair<std::string, ProgramTransitionPublication>{lineage_id, std::move(successor)};
        };

        auto [lin_a, succ_a] = make_lineage_successor_with_large_receipt("lin-a1", "lin-a2", 'a');
        auto [lin_b, succ_b] = make_lineage_successor_with_large_receipt("lin-b1", "lin-b2", 'b');

        // Warm MemoryV3Reader caches on both generation records.
        MemoryV3Reader reader(b.v3);
        ASSERT_TRUE(reader.generation(kOwner, lin_a, 2).has_value());
        ASSERT_TRUE(reader.generation(kOwner, lin_b, 2).has_value());

        EXPECT_NO_THROW(verify_v3_run_shared_blobs(b.v3.codec(), b.v3.layout(), kOwner, "lin-a2", &succ_a.run_record));
        EXPECT_NO_THROW(verify_v3_run_shared_blobs(b.v3.codec(), b.v3.layout(), kOwner, "lin-b2", &succ_b.run_record));

        MemoryV3Layout& layout    = b.v3.layout();
        const auto      owner_ord = *layout.find_owner(kOwner);
        const auto      edges     = layout.segment_blob_edges_for_testing(owner_ord);

        auto find_lineage_edge = [&](const std::string& lineage_id) -> std::optional<SegmentBlobEdge> {
            const auto lin_ord = *layout.find_lineage(owner_ord, lineage_id);
            for (const auto& e : edges) {
                if (e.src_stream_kind == StreamKind::Lineage && e.src_subject_ordinal == lin_ord) {
                    return e;
                }
            }
            return std::nullopt;
        };

        // Erase Lineage stream edge -> StoredSegmentCorrupt(NoTableRow).
        const auto edge_a = find_lineage_edge(lin_a);
        ASSERT_TRUE(edge_a.has_value());
        layout.erase_segment_blob_edge_for_testing(*edge_a);
        try {
            verify_v3_run_shared_blobs(b.v3.codec(), b.v3.layout(), kOwner, "lin-a2", &succ_a.run_record);
            FAIL() << "expected StoredSegmentCorrupt when Lineage segment_blob_edge is missing";
        } catch (const StoredSegmentCorrupt& err) {
            EXPECT_EQ(err.reason(), CorruptReason::NoTableRow);
        }

        // Tamper Lineage blob body with warm SharedBlobCache/KeptTable -> RecordV3Error.
        const auto edge_b = find_lineage_edge(lin_b);
        ASSERT_TRUE(edge_b.has_value());
        for (const auto& blob : layout.shared_blobs_for_testing(owner_ord)) {
            if (blob.digest == edge_b->blob_digest) {
                std::string tampered = *blob.body;
                tampered.back() ^= 0x77;
                layout.tamper_shared_blob_body_for_testing(owner_ord, blob.digest, std::move(tampered));
                break;
            }
        }
        EXPECT_THROW(verify_v3_run_shared_blobs(b.v3.codec(), b.v3.layout(), kOwner, "lin-b2", &succ_b.run_record),
                     RecordV3Error);
    }
}

}  // namespace
}  // namespace neograph::program::detail::memory_v3

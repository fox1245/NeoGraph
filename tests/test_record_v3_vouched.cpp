// Work counts on the text path, FR-1 minting, FR-4 publication binding, and FR-2/FR-3 single-record vouched encoding.

#include "fixtures/memory_v3_reads_fixtures.h"
#include "fixtures/unique_temp_dir.h"

#include "canonical_json.h"
#include "v3_layer_work_counts.h"
#include "memory_transition_store_shadow.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "record_v3_stream.h"
#include "record_v3_tuple.h"
#include "runtime_clock.h"
#include "transition_validator.h"
#include "vouched_text.h"

#if defined(NEOGRAPH_TEST_HAS_SQLITE)
#include "sqlite_v3_store_shadow.h"
#include <neograph/program/sqlite_transition_store.h>
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace neograph::program::detail::memory_v3 {
namespace {

struct PlannedPublication {
    std::string                  bytes;
    transition::TransitionPlan   plan;
    std::optional<ProgramChildRelationHead> parent_before;
    std::optional<ProgramChildRelationHead> own_before;
};

PlannedPublication validate_publication_for_v3(const MemoryV3Storage&              v3,
                                             const ProgramTransitionPublication& pub,
                                             std::string_view                    expected_head) {
    const std::uint64_t fence = pub.run_record.continuation().fence;
    const auto          bytes =
        transition::prepare_transition(kOwner, expected_head, fence, pub, nullptr, nullptr, nullptr, nullptr);
    if (!bytes.has_value()) {
        throw std::runtime_error("prepare_transition rejected publication");
    }

    MemoryV3Reader reader(v3);
    const auto     current = reader.current_run(kOwner, pub.run_record.run_id(), pub.journal_record.id, true);
    std::optional<transition::CurrentHead> head;
    if (current.has_value()) {
        head.emplace(current->head());
    }

    MemoryV3Reads                 reads(v3, kOwner);
    transition::TransitionRequest request{
        kOwner, expected_head, fence, pub, *bytes, nullptr, nullptr, nullptr, nullptr, true};
    transition::TransitionPlan plan;
    const auto                   verdict = transition::validate_transition(
        request, head ? &*head : nullptr, current && current->lease ? &*current->lease : nullptr, reads, plan);
    if (verdict != transition::TransitionVerdict::Proceed) {
        throw std::runtime_error("validate_transition did not proceed");
    }

    std::optional<ProgramChildRelationHead> parent_before;
    std::optional<ProgramChildRelationHead> own_before;
    if (plan.relation_head) {
        parent_before = reads.relation_head(plan.relation_head->data().parent_run_id,
                                            transition::TransitionReads::Lock::None);
    }
    if (plan.closed_relation_head) {
        own_before = reads.relation_head(plan.closed_relation_head->data().parent_run_id,
                                         transition::TransitionReads::Lock::None);
    }
    return PlannedPublication{std::move(*bytes), std::move(plan), std::move(parent_before), std::move(own_before)};
}

V3WorkCounts plan_and_commit_publication(MemoryV3Storage&                    v3,
                                         const ProgramTransitionPublication& pub,
                                         std::string_view                    expected_head) {
    const PlannedPublication            prepared = validate_publication_for_v3(v3, pub, expected_head);
    const transition::TransitionRequest request{
        kOwner,
        expected_head,
        pub.run_record.continuation().fence,
        pub,
        prepared.bytes,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        true};
    const PublicationWrite write{request, prepared.plan, prepared.parent_before, prepared.own_before};
    Stage                  stage = v3.layout().begin_stage();
    reset_v3_work_counts();
    const WritePlan    write_plan = v3.codec().plan_publication(stage, v3.layout(), write);
    const V3WorkCounts counts     = v3_work_counts();
    v3.codec().apply_write_plan(stage, write_plan);
    commit_stage(stage);
    return counts;
}

void insert_or_update_relation(MemoryV3Storage&                  v3,
                               const transition::RelationPlan& planned,
                               const MemoryV3Reads&            reads,
                               const std::string&              parent) {
    if (planned.status != ProgramChildRelationStatus::Applied || !planned.row || !planned.head) {
        throw std::runtime_error("relation plan was not applied");
    }
    MemoryV3Reads&     mutable_reads = const_cast<MemoryV3Reads&>(reads);
    const auto         before = mutable_reads.relation_head(parent, transition::TransitionReads::Lock::None);
    const RelationWrite write{kOwner, *planned.row, *planned.head, before};
    Stage               stage = v3.codec().write_relation(v3.layout(), write);
    commit_stage(stage);
}

TEST(RecordV3Vouched, TextPathFirstPublicationCountsEveryParseCanonicalisationAndIdentityHash) {
    MemoryV3Storage v3(config_with_k(8), LayoutOptions{3}, kFixtureKeptScopes);
    const auto      first = first_pub("run-1", solo_budget(), 10);

    // Serialising first_pub hashes and canonicalises the journal record and one Started event; run_record is cached.
    reset_v3_work_counts();
    const auto prepared_bytes =
        transition::prepare_transition(kOwner, "", first.run_record.continuation().fence, first, nullptr, nullptr,
                                       nullptr, nullptr);
    ASSERT_TRUE(prepared_bytes.has_value());
    const V3WorkCounts prepare_counts = v3_work_counts();
    EXPECT_EQ(prepare_counts, (V3WorkCounts{0, 2, 2}));
    EXPECT_EQ(v3_strict_parse_count(), prepare_counts.strict_parses);
    EXPECT_EQ(v3_canonicalisation_count(), prepare_counts.canonicalisations);
    EXPECT_EQ(v3_identity_hash_count(), prepare_counts.identity_hashes);

    // On an empty run stream, plan_publication parses, canonicalises and hashes the publication and all four embedded
    // own-id records (event, journal record, run record, invocation).
    const PlannedPublication            planned = validate_publication_for_v3(v3, first, "");
    const transition::TransitionRequest request{
        kOwner, "", first.run_record.continuation().fence, first, planned.bytes, nullptr, nullptr, nullptr, nullptr,
        true};
    const PublicationWrite write{request, planned.plan, planned.parent_before, planned.own_before};
    Stage                  stage = v3.layout().begin_stage();
    reset_v3_work_counts();
    const WritePlan    write_plan = v3.codec().plan_publication(stage, v3.layout(), write);
    const V3WorkCounts plan_counts = v3_work_counts();
    v3.codec().apply_write_plan(stage, write_plan);
    commit_stage(stage);

    EXPECT_EQ(plan_counts, (V3WorkCounts{10, 32, 4}));
    EXPECT_EQ(v3_strict_parse_count(), plan_counts.strict_parses);
    EXPECT_EQ(v3_canonicalisation_count(), plan_counts.canonicalisations);
    EXPECT_EQ(v3_identity_hash_count(), plan_counts.identity_hashes);
}

TEST(RecordV3Vouched, TextPathSteadyStateIncrementCountsHeldInvocationAndColdCheck) {
    MemoryV3Storage kept_v3(config_with_k(8), LayoutOptions{3}, kFixtureKeptScopes);
    MemoryV3Storage cold_v3(config_with_k(8), LayoutOptions{3}, KeptScopeOptions{0});

    const auto first = first_pub("run-1", solo_budget(), 10);
    (void)plan_and_commit_publication(kept_v3, first, "");
    (void)plan_and_commit_publication(cold_v3, first, "");

    const auto second = next_pub(first, 20);

    reset_v3_work_counts();
    const auto second_bytes = transition::prepare_transition(
        kOwner, first.journal_record.id, second.run_record.continuation().fence, second, nullptr, nullptr, nullptr,
        nullptr);
    ASSERT_TRUE(second_bytes.has_value());
    EXPECT_EQ(v3_work_counts(), (V3WorkCounts{0, 1, 1}));

    // With a kept scope and a held invocation, plan_publication skips hashing the held invocation while still parsing
    // and canonicalising it once during subtree traversal.
    const V3WorkCounts kept_counts = plan_and_commit_publication(kept_v3, second, first.journal_record.id);
    EXPECT_EQ(kept_counts, (V3WorkCounts{7, 22, 2}));

    // Without a kept scope, building the write state from stored segment 1 checks its 4 own-id visible entries.
    const V3WorkCounts cold_counts = plan_and_commit_publication(cold_v3, second, first.journal_record.id);
    EXPECT_GT(cold_counts.strict_parses, kept_counts.strict_parses);
    EXPECT_GT(cold_counts.canonicalisations, kept_counts.canonicalisations);
    EXPECT_EQ(cold_counts.identity_hashes, kept_counts.identity_hashes + 4);
}

class ScopedVouchedPlanningDefault {
public:
    explicit ScopedVouchedPlanningDefault(bool enabled) noexcept
        : prev_(MemoryV3Codec::default_vouched_planning_for_testing()) {
        MemoryV3Codec::set_default_vouched_planning_for_testing(enabled);
    }
    ~ScopedVouchedPlanningDefault() { MemoryV3Codec::set_default_vouched_planning_for_testing(prev_); }
    ScopedVouchedPlanningDefault(const ScopedVouchedPlanningDefault&)            = delete;
    ScopedVouchedPlanningDefault& operator=(const ScopedVouchedPlanningDefault&) = delete;

private:
    bool prev_;
};

MemoryV3Storage make_storage(KeptScopeOptions scopes, bool vouched_planning) {
    const ScopedVouchedPlanningDefault mode(vouched_planning);
    return MemoryV3Storage(config_with_k(8), LayoutOptions{3}, scopes);
}

TEST(RecordV3Vouched, TextPathTakeoverAndRestatedRelationCountEveryV3LayerCall) {
    MemoryV3Storage v3     = make_storage(kFixtureKeptScopes, false);
    const auto      parent = first_pub("par-1", parent_budget(), 10);
    (void)plan_and_commit_publication(v3, parent, "");

    const auto takeover_decision =
        decide_takeover(V3Source{MemoryV3Reader(v3)}, kOwner, "par-1", parent.journal_record.id, 1, nullptr);
    ASSERT_FALSE(takeover_decision.stale);
    ASSERT_TRUE(takeover_decision.takeover.has_value());

    const TakeoverWrite takeover_write{kOwner, parent.journal_record.id, 1, *takeover_decision.takeover, nullptr};
    Stage               takeover_stage = v3.layout().begin_stage();
    reset_v3_work_counts();
    const WritePlan    takeover_plan   = v3.codec().plan_takeover(takeover_stage, v3.layout(), takeover_write);
    const V3WorkCounts takeover_counts = v3_work_counts();
    v3.codec().apply_write_plan(takeover_stage, takeover_plan);
    commit_stage(takeover_stage);

    // Takeover plans the run_record tree (holding invocation in first_segment) plus journal_record::serialize_canonical
    // and add_record.
    EXPECT_EQ(takeover_counts, (V3WorkCounts{4, 13, 3}));

    const auto x1 = child_record("x1", leaf_grant(), "par-1", 1, ProgramChildState::Publishing);
    {
        MemoryV3Reads reads(v3, kOwner);
        insert_or_update_relation(v3, transition::plan_relation_insert(reads, kOwner, "par-1", 2, x1, false), reads,
                                  "par-1");
    }
    auto dispatched  = x1;
    dispatched.state = ProgramChildState::Dispatched;
    {
        MemoryV3Reads reads(v3, kOwner);
        insert_or_update_relation(
            v3, transition::plan_relation_update(reads, kOwner, "par-1", 2, std::nullopt, dispatched, nullptr), reads,
            "par-1");
    }

    auto cancelled            = dispatched;
    cancelled.state           = ProgramChildState::Cancelled;
    cancelled.terminal_result = record_v3_cases::relation_child_result("x1", ProgramTerminalStatus::Cancelled);

    MemoryV3Reads cancel_reads(v3, kOwner);
    const auto    cancel_plan =
        transition::plan_relation_update(cancel_reads, kOwner, "par-1", 2, std::nullopt, cancelled, nullptr);
    ASSERT_EQ(cancel_plan.status, ProgramChildRelationStatus::Applied);
    ASSERT_TRUE(cancel_plan.row.has_value());
    ASSERT_TRUE(cancel_plan.head.has_value());

    const auto          cancel_before = cancel_reads.relation_head("par-1", transition::TransitionReads::Lock::None);
    const RelationWrite cancel_write{kOwner, *cancel_plan.row, *cancel_plan.head, cancel_before};
    Stage               cancel_stage = v3.layout().begin_stage();
    reset_v3_work_counts();
    const WritePlan    rel_write_plan = v3.codec().plan_relation(cancel_stage, v3.layout(), cancel_write);
    const V3WorkCounts rel_counts     = v3_work_counts();
    v3.codec().apply_write_plan(cancel_stage, rel_write_plan);
    commit_stage(cancel_stage);

    // Updating the relation row restates its reference-only terminal_result alongside adding row and head.
    EXPECT_EQ(rel_counts, (V3WorkCounts{3, 10, 3}));
}

TEST(RecordV3Vouched, TypedMintFunctionsProduceCanonicalTextsAndRevalidateMutableRecords) {
    auto pub = first_pub("run-1", solo_budget(), 10);
    attach_initial_lineage(pub);
    const auto  lease    = lease_for(pub, digest('6'));
    const auto& capsule  = record_v3_cases::graph_migration_capsule();
    const auto  rel_row  = record_v3_cases::relation_open();
    const auto  rel_head = record_v3_cases::head_open();

    const record_v3::VouchedText vouched_pub = record_v3::vouch_publication(pub);
    EXPECT_EQ(vouched_pub.text(), pub.serialize_canonical());
    EXPECT_EQ(vouched_pub.publication_journal_record_id(), std::optional<std::string_view>(pub.journal_record.id));

    const record_v3::VouchedText vouched_run = record_v3::vouch_run_record(pub.run_record);
    EXPECT_EQ(vouched_run.text(), pub.run_record.serialize_canonical());
    EXPECT_FALSE(vouched_run.publication_journal_record_id().has_value());

    const record_v3::VouchedText vouched_journal = record_v3::vouch_journal_record(pub.journal_record);
    EXPECT_EQ(vouched_journal.text(), pub.journal_record.serialize_canonical());
    EXPECT_FALSE(vouched_journal.publication_journal_record_id().has_value());

    ASSERT_TRUE(pub.run_generation.has_value());
    const record_v3::VouchedText vouched_gen = record_v3::vouch_run_generation(*pub.run_generation);
    EXPECT_EQ(vouched_gen.text(), pub.run_generation->serialize_canonical());
    EXPECT_FALSE(vouched_gen.publication_journal_record_id().has_value());

    ASSERT_TRUE(pub.run_lineage.has_value());
    const record_v3::VouchedText vouched_lineage = record_v3::vouch_run_lineage(*pub.run_lineage);
    EXPECT_EQ(vouched_lineage.text(), pub.run_lineage->serialize_canonical());
    EXPECT_FALSE(vouched_lineage.publication_journal_record_id().has_value());

    const record_v3::VouchedText vouched_lease = record_v3::vouch_execution_lease(lease);
    EXPECT_EQ(vouched_lease.text(), lease.serialize_canonical());
    EXPECT_FALSE(vouched_lease.publication_journal_record_id().has_value());

    const record_v3::VouchedText vouched_capsule = record_v3::vouch_safe_point_capsule(capsule);
    EXPECT_EQ(vouched_capsule.text(), capsule.serialize_canonical());
    EXPECT_FALSE(vouched_capsule.publication_journal_record_id().has_value());

    const record_v3::VouchedText vouched_rel = record_v3::vouch_child_relation(rel_row);
    EXPECT_EQ(vouched_rel.text(), rel_row.serialize_canonical());
    EXPECT_FALSE(vouched_rel.publication_journal_record_id().has_value());

    const record_v3::VouchedText vouched_rel_head = record_v3::vouch_child_relation_head(rel_head);
    EXPECT_EQ(vouched_rel_head.text(), rel_head.serialize_canonical());
    EXPECT_FALSE(vouched_rel_head.publication_journal_record_id().has_value());

    auto mutated_pub = pub;
    mutated_pub.journal_record.timestamp_ms += 1;
    EXPECT_THROW((void)record_v3::vouch_journal_record(mutated_pub.journal_record), std::invalid_argument);
    EXPECT_THROW((void)record_v3::vouch_publication(mutated_pub), std::invalid_argument);

    MemoryV3Storage v3(config_with_k(8), LayoutOptions{3}, kFixtureKeptScopes);
    (void)plan_and_commit_publication(v3, pub, "");
    const MemoryV3Reader reader(v3);
    const auto           stored_run = reader.run(kOwner, "run-1");
    ASSERT_TRUE(stored_run.has_value());
    const record_v3::VouchedText vouched_stored_run = record_v3::vouch_run_record(*stored_run);
    EXPECT_EQ(vouched_stored_run.text(), pub.run_record.serialize_canonical());
    EXPECT_FALSE(vouched_stored_run.publication_journal_record_id().has_value());
}

TEST(RecordV3Vouched, PublicationPlanRefusesVouchedTextBoundToAnotherJournalRecordWithoutStaging) {
    const auto pub_a = first_pub("run-1", solo_budget(), 10);
    const auto pub_b = first_pub("run-1", solo_budget(), 20);
    ASSERT_NE(pub_a.journal_record.id, pub_b.journal_record.id);

    reset_v3_work_counts();
    const std::string  expected_bytes_a        = pub_a.serialize_canonical();
    const V3WorkCounts expected_prepare_counts = v3_work_counts();

    reset_v3_work_counts();
    const auto vouched_a = transition::prepare_vouched_transition(
        kOwner, "", pub_a.run_record.continuation().fence, pub_a, nullptr, nullptr, nullptr, nullptr);
    const V3WorkCounts prepare_vouched_counts = v3_work_counts();
    ASSERT_TRUE(vouched_a.has_value());
    EXPECT_EQ(prepare_vouched_counts, expected_prepare_counts);
    EXPECT_EQ(vouched_a->text(), expected_bytes_a);

    EXPECT_FALSE(
        transition::prepare_vouched_transition(kOwner, "", 0, pub_a, nullptr, nullptr, nullptr, nullptr).has_value());
    EXPECT_FALSE(transition::prepare_vouched_transition(
                     "other-owner", "", pub_a.run_record.continuation().fence, pub_a, nullptr, nullptr, nullptr, nullptr)
                     .has_value());

    MemoryV3Storage   v3(config_with_k(8), LayoutOptions{3}, kFixtureKeptScopes);
    const std::string before = v3.layout().describe();

    {
        const transition::TransitionRequest request{kOwner,
                                                    "",
                                                    pub_b.run_record.continuation().fence,
                                                    pub_b,
                                                    vouched_a->text(),
                                                    nullptr,
                                                    nullptr,
                                                    nullptr,
                                                    nullptr,
                                                    true,
                                                    &*vouched_a};
        transition::TransitionPlan          plan;
        plan.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
        const PublicationWrite write{request, plan, std::nullopt, std::nullopt};
        Stage                  stage = v3.layout().begin_stage();
        reset_v3_work_counts();
        try {
            (void)v3.codec().plan_publication(stage, v3.layout(), write);
            FAIL() << "expected WriteRefused";
        } catch (const WriteRefused& err) {
            EXPECT_EQ(err.reason(), RefusalReason::PublicationJournalMismatch);
        }
        EXPECT_EQ(v3_work_counts(), (V3WorkCounts{0, 0, 0}));
        EXPECT_TRUE(stage.check().ok());
        EXPECT_TRUE(stage.commit());
        EXPECT_EQ(v3.layout().describe(), before);
    }

    {
        const record_v3::VouchedText        journal_vouched = record_v3::vouch_journal_record(pub_b.journal_record);
        const transition::TransitionRequest request{kOwner,
                                                    "",
                                                    pub_b.run_record.continuation().fence,
                                                    pub_b,
                                                    {},
                                                    nullptr,
                                                    nullptr,
                                                    nullptr,
                                                    nullptr,
                                                    true,
                                                    &journal_vouched};
        transition::TransitionPlan          plan;
        plan.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
        const PublicationWrite write{request, plan, std::nullopt, std::nullopt};
        Stage                  stage = v3.layout().begin_stage();
        try {
            (void)v3.codec().plan_publication(stage, v3.layout(), write);
            FAIL() << "expected WriteRefused";
        } catch (const WriteRefused& err) {
            EXPECT_EQ(err.reason(), RefusalReason::PublicationJournalMismatch);
        }
        EXPECT_TRUE(stage.check().ok());
        EXPECT_TRUE(stage.commit());
        EXPECT_EQ(v3.layout().describe(), before);
    }

    {
        const transition::TransitionRequest request{kOwner,
                                                    "",
                                                    pub_b.run_record.continuation().fence,
                                                    pub_b,
                                                    vouched_a->text(),
                                                    nullptr,
                                                    nullptr,
                                                    nullptr,
                                                    nullptr,
                                                    true};
        transition::TransitionPlan          plan;
        plan.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
        const PublicationWrite write{request, plan, std::nullopt, std::nullopt};
        Stage                  stage      = v3.layout().begin_stage();
        const WritePlan        write_plan = v3.codec().plan_publication(stage, v3.layout(), write);
        ASSERT_EQ(write_plan.run_moves.size(), 1U);
        EXPECT_EQ(write_plan.run_moves.at(0).next.head_id, pub_b.journal_record.id);
    }

    {
        const PlannedPublication            planned = validate_publication_for_v3(v3, pub_a, "");
        const transition::TransitionRequest request{kOwner,
                                                    "",
                                                    pub_a.run_record.continuation().fence,
                                                    pub_a,
                                                    {},
                                                    nullptr,
                                                    nullptr,
                                                    nullptr,
                                                    nullptr,
                                                    true,
                                                    &*vouched_a};
        const PublicationWrite write{request, planned.plan, planned.parent_before, planned.own_before};
        Stage                  stage      = v3.layout().begin_stage();
        const WritePlan        write_plan = v3.codec().plan_publication(stage, v3.layout(), write);
        v3.codec().apply_write_plan(stage, write_plan);
        commit_stage(stage);

        const MemoryV3Reader reader(v3);
        const auto           latest = reader.latest(kOwner, "run-1");
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->id, pub_a.journal_record.id);
    }
}

struct OwnedSchemaSet {
    record_v3::SchemaData               data;
    std::vector<record_v3::FormatEntry> formats;
    std::vector<record_v3::FieldDecl>   fields;
    std::vector<record_v3::FieldTable>  tables;

    OwnedSchemaSet()
        : data(record_v3::schema_data()),
          formats(data.formats.begin(), data.formats.end()),
          fields(data.fields.begin(), data.fields.end()),
          tables(data.tables.begin(), data.tables.end()) {
        data.formats = formats;
        data.fields  = fields;
        data.tables  = tables;
    }

    OwnedSchemaSet(const OwnedSchemaSet&)            = delete;
    OwnedSchemaSet& operator=(const OwnedSchemaSet&) = delete;

    record_v3::FormatEntry& format_named(std::string_view name) {
        for (auto& fmt : formats) {
            if (fmt.format == name) return fmt;
        }
        throw std::runtime_error("missing format in OwnedSchemaSet");
    }

    template <typename Fn>
    void mutate_fields(std::string_view format_name, std::string_view field_name, Fn&& fn) {
        const std::uint32_t code = format_named(format_name).code;
        bool                hit  = false;
        for (const auto& table : tables) {
            if (table.format_code != code) continue;
            for (std::uint16_t i = 0; i < table.fields_count; ++i) {
                auto& f = fields[static_cast<std::size_t>(table.fields_begin) + i];
                if (f.name == field_name) {
                    fn(f);
                    hit = true;
                }
            }
        }
        if (!hit) throw std::runtime_error("missing field in OwnedSchemaSet");
    }

    [[nodiscard]] static std::uint16_t donor_type(std::string_view format_name,
                                                  std::uint32_t    version,
                                                  std::string_view field_name) {
        const auto* fmt = record_v3::find_format(record_v3::schema_data(), format_name);
        if (fmt == nullptr) throw std::runtime_error("missing donor format");
        const auto* table = record_v3::find_table(record_v3::schema_data(), fmt->code, version);
        if (table == nullptr) throw std::runtime_error("missing donor table");
        for (const auto& f : record_v3::fields_of(record_v3::schema_data(), *table)) {
            if (f.name == field_name) return f.type;
        }
        throw std::runtime_error("missing donor field");
    }
};

struct EncoderSnapshot {
    std::vector<std::vector<record_v3::SegmentEntry>> entries;
    std::vector<std::vector<std::size_t>>             peers;
    std::vector<std::vector<record_v3::VisibleEntry>> visible;
};

bool same_visible_entries(const std::vector<record_v3::VisibleEntry>& a,
                          const std::vector<record_v3::VisibleEntry>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].sequence != b[i].sequence || a[i].format_code != b[i].format_code ||
            a[i].storage_schema_version != b[i].storage_schema_version || a[i].own_id != b[i].own_id ||
            a[i].text != b[i].text) {
            return false;
        }
    }
    return true;
}

EncoderSnapshot snapshot_encoder(const record_v3::TransactionEncoder& enc) {
    EncoderSnapshot snap;
    snap.entries = enc.finish();
    snap.peers.reserve(enc.segment_count());
    snap.visible.reserve(enc.segment_count());
    for (std::size_t s = 0; s < enc.segment_count(); ++s) {
        snap.peers.push_back(enc.peers(s));
        snap.visible.push_back(enc.visible_run(s)->entries());
    }
    return snap;
}

void expect_same_encoder_snapshot(const EncoderSnapshot& a, const EncoderSnapshot& b) {
    ASSERT_EQ(a.entries.size(), b.entries.size());
    EXPECT_EQ(a.entries, b.entries);
    EXPECT_EQ(a.peers, b.peers);
    ASSERT_EQ(a.visible.size(), b.visible.size());
    for (std::size_t s = 0; s < a.visible.size(); ++s) {
        EXPECT_TRUE(same_visible_entries(a.visible[s], b.visible[s])) << "segment " << s;
    }
}

template <typename SetupFn>
void expect_both_refuse(SetupFn&&                    setup,
                        const record_v3::VouchedText& vouched,
                        record_v3::RecordV3ErrorCode expected_code,
                        std::size_t                  target_seg) {
    record_v3::TransactionEncoder text_enc    = setup();
    record_v3::TransactionEncoder vouched_enc = setup();
    const EncoderSnapshot         text_before = snapshot_encoder(text_enc);
    const EncoderSnapshot         vouch_before = snapshot_encoder(vouched_enc);

    std::optional<record_v3::RecordV3ErrorCode> text_code;
    try {
        (void)text_enc.add_record(target_seg, vouched.text());
        ADD_FAILURE() << "expected text add_record refusal";
    } catch (const record_v3::RecordV3Error& err) {
        text_code = err.code();
    }

    std::optional<record_v3::RecordV3ErrorCode> vouch_code;
    try {
        (void)vouched_enc.add_record(target_seg, vouched);
        ADD_FAILURE() << "expected vouched add_record refusal";
    } catch (const record_v3::RecordV3Error& err) {
        vouch_code = err.code();
    }

    EXPECT_EQ(text_code, std::optional<record_v3::RecordV3ErrorCode>(expected_code));
    EXPECT_EQ(vouch_code, std::optional<record_v3::RecordV3ErrorCode>(expected_code));
    expect_same_encoder_snapshot(snapshot_encoder(text_enc), text_before);
    expect_same_encoder_snapshot(snapshot_encoder(vouched_enc), vouch_before);
}

std::string kept_snapshot_text(const MemoryV3Storage& v3) {
    const MemoryV3Codec&  codec  = v3.codec();
    const MemoryV3Layout& layout = v3.layout();
    std::ostringstream    out;
    for (const KeptStream& kept : codec.kept_streams()) {
        EXPECT_EQ(kept.layout_serial, layout.serial());
        out << static_cast<int>(kept.stream.kind) << ":" << kept.stream.subject << ":" << kept.head_sequence << ":"
            << kept.head_id << ":" << kept.profile_id << ":" << kept.index_in_frame << "|";
        if (kept.frame) {
            out << "frame_start=" << kept.frame->frame_start << ";first=";
            if (kept.frame->first) {
                for (const auto& ve : kept.frame->first->entries()) {
                    out << "(" << ve.sequence << "," << ve.format_code << "," << ve.storage_schema_version << ","
                        << ve.own_id << "," << ve.text << ")";
                }
            }
            out << ";runs=" << kept.frame->runs.size() << ":";
            for (const auto& r : kept.frame->runs) {
                out << "[";
                if (r) {
                    for (const auto& ve : r->entries()) {
                        out << "(" << ve.sequence << "," << ve.format_code << "," << ve.storage_schema_version << ","
                            << ve.own_id << "," << ve.text << ")";
                    }
                }
                out << "]";
            }
        }
        if (const auto scope = codec.kept_scope(kept)) {
            out << "|scope=" << static_cast<int>(scope->kind) << "," << scope->sequence << ","
                << scope->first_segment.size() << "," << scope->frame_prefix.size();
            for (const auto& ve : scope->first_segment) {
                out << ";f(" << ve.sequence << "," << ve.format_code << "," << ve.text << ")";
            }
            for (const auto& ve : scope->frame_prefix) {
                out << ";p(" << ve.sequence << "," << ve.format_code << "," << ve.text << ")";
            }
        }
        out << "\n";
    }
    return out.str();
}

TEST(RecordV3Vouched, VouchedAddRecordRefusesSameIdOtherTextInvocationInOwnScopeAndPeerSegment) {
    RunInvocation inv1;
    inv1.owner_scope        = kOwner;
    inv1.agent_id           = "agent-a";
    inv1.program_version_id = digest('1');
    inv1.run_id             = "run-inv";
    inv1.budget             = solo_budget();
    inv1.input              = json{{"input", 1}};
    inv1.message_sequence   = 1;
    inv1.idempotency_key    = "idem-1";
    inv1.correlation_id     = "trace-run-inv";

    RunInvocation inv2     = inv1;
    inv2.idempotency_key   = "idem-2";
    ASSERT_EQ(inv1.id(), inv2.id());
    ASSERT_NE(inv1.serialize_canonical(), inv2.serialize_canonical());

    const auto journal = ProgramJournalRecord::create(
        {{}, "run-inv", digest('1'), digest('2'), 1, {"root", ContinuationState::Running, 1}, solo_budget(), {}, std::nullopt, 10});

    auto make_run_for_invocation = [&](const RunInvocation& inv) {
        ProgramRunRecordData data;
        data.owner_scope         = kOwner;
        data.run_id              = "run-inv";
        data.program_version_id  = digest('1');
        data.bundle_id           = digest('2');
        data.binding_fingerprint = digest('3');
        data.invocation          = inv;
        data.continuation        = journal.continuation;
        data.remaining_budget    = solo_budget();
        data.journal_head        = journal.id;
        data.event_sequence      = 1;
        data.created_at_ms       = 10;
        data.updated_at_ms       = 10;
        return ProgramRunRecord::create(std::move(data));
    };

    const ProgramRunRecord       run1         = make_run_for_invocation(inv1);
    const ProgramRunRecord       run2         = make_run_for_invocation(inv2);
    const record_v3::VouchedText vouched_run1 = record_v3::vouch_run_record(run1);
    const record_v3::VouchedText vouched_run2 = record_v3::vouch_run_record(run2);

    const std::string inv1_text   = inv1.serialize_canonical();
    const std::string inv1_own_id = record_v3::own_id_bytes(inv1.id());
    const auto*       inv_fmt     = record_v3::find_format("neograph-program-run-invocation");
    ASSERT_NE(inv_fmt, nullptr);
    const record_v3::VisibleEntry held_inv{
        1, inv_fmt->code, RunInvocation::STORAGE_SCHEMA_VERSION, inv1_own_id, inv1_text};
    const record_v3::RecordLimits limits{record_v3::container_rules(4 * 1024 * 1024, 64).max_depth};

    auto setup_own_entries = [&]() {
        record_v3::TransactionEncoder enc(limits);
        const std::size_t             seg = enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
        (void)enc.add_record(seg, inv1_text);
        return enc;
    };
    expect_both_refuse(setup_own_entries, vouched_run2, record_v3::RecordV3ErrorCode::ReferenceMismatch, 0);

    auto setup_frame_prefix = [&]() {
        record_v3::TransactionEncoder enc(limits);
        (void)enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 2, {}, {held_inv}});
        return enc;
    };
    expect_both_refuse(setup_frame_prefix, vouched_run2, record_v3::RecordV3ErrorCode::ReferenceMismatch, 0);

    auto setup_first_segment = [&]() {
        record_v3::TransactionEncoder enc(limits);
        (void)enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 2, {held_inv}, {}});
        return enc;
    };
    expect_both_refuse(setup_first_segment, vouched_run2, record_v3::RecordV3ErrorCode::ReferenceMismatch, 0);

    auto setup_peer_segment = [&]() {
        record_v3::TransactionEncoder enc(limits);
        const std::size_t peer_seg = enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
        (void)enc.add_record(peer_seg, inv1_text);
        (void)enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 2, {}, {}});
        return enc;
    };
    expect_both_refuse(setup_peer_segment, vouched_run2, record_v3::RecordV3ErrorCode::ReferenceMismatch, 1);

    // Positive controls: the same id with the same text is reused in own scope and across a peer segment.
    for (const auto& setup : {std::function<record_v3::TransactionEncoder()>(setup_own_entries),
                              std::function<record_v3::TransactionEncoder()>(setup_frame_prefix),
                              std::function<record_v3::TransactionEncoder()>(setup_first_segment)}) {
        auto              text_enc    = setup();
        auto              vouched_enc = setup();
        const auto        tref        = text_enc.add_record(0, vouched_run1.text());
        const auto        vref        = vouched_enc.add_record(0, vouched_run1);
        EXPECT_EQ(tref.segment, vref.segment);
        EXPECT_EQ(tref.index, vref.index);
        EXPECT_EQ(text_enc.finish(), vouched_enc.finish());
        EXPECT_EQ(text_enc.peers(0), vouched_enc.peers(0));
        EXPECT_TRUE(same_visible_entries(text_enc.visible_run(0)->entries(), vouched_enc.visible_run(0)->entries()));
    }
    {
        auto       text_enc    = setup_peer_segment();
        auto       vouched_enc = setup_peer_segment();
        const auto tref        = text_enc.add_record(1, vouched_run1.text());
        const auto vref        = vouched_enc.add_record(1, vouched_run1);
        EXPECT_EQ(tref.segment, vref.segment);
        EXPECT_EQ(tref.index, vref.index);
        EXPECT_EQ(text_enc.finish(), vouched_enc.finish());
        EXPECT_EQ(text_enc.peers(1), vouched_enc.peers(1));
        EXPECT_EQ(vouched_enc.peers(1), (std::vector<std::size_t>{0}));
        EXPECT_TRUE(vouched_enc.visible_run(1)->entries().empty());
        EXPECT_TRUE(same_visible_entries(text_enc.visible_run(1)->entries(), vouched_enc.visible_run(1)->entries()));
    }
}

// The publication writer refuses a publication whose whole text is over the depth limit with the typed limit, before
// any record layout sees the text: vouch_publication and the stores' preparation both raise it.
void expect_writer_refuses_depth(const ProgramTransitionPublication& pub) {
    const auto expect_depth = [](auto&& fn, const char* what) {
        try {
            fn();
            ADD_FAILURE() << what << ": expected the typed depth limit";
        } catch (const neograph::detail::JsonLimitExceeded& limit) {
            EXPECT_EQ(limit.limit(), neograph::detail::JsonLimit::Depth) << what;
        } catch (const std::exception& error) {
            ADD_FAILURE() << what << ": expected the typed depth limit, caught: " << error.what();
        }
    };
    expect_depth([&] { (void)record_v3::vouch_publication(pub); }, "vouch_publication");
    expect_depth(
        [&] {
            (void)transition::prepare_vouched_transition(kOwner, pub.journal_record.previous_id,
                                                         pub.run_record.continuation().fence, pub, nullptr, nullptr,
                                                         nullptr, nullptr);
        },
        "prepare_vouched_transition");
    expect_depth(
        [&] {
            (void)transition::prepare_transition(kOwner, pub.journal_record.previous_id,
                                                 pub.run_record.continuation().fence, pub, nullptr, nullptr, nullptr,
                                                 nullptr);
        },
        "prepare_transition");
}

// The text a publication over the depth limit has, assembled from its parts' canonical texts as a writer that did not
// check the whole text would assemble it: the shallow publication's text with its one event's text replaced by the deep
// event's own (valid) canonical text. The writer refuses to produce it, so a test that hands such a text to the record
// layout directly, to pin the layout's own refusal, builds it here.
std::string assembled_text_with_event(const ProgramTransitionPublication& shallow, const ProgramEvent& shallow_event,
                                      const ProgramEvent& deep_event) {
    std::string       text = shallow.serialize_canonical();
    const std::string from = shallow_event.serialize_canonical();
    const auto        at   = text.find(from);
    if (at == std::string::npos || text.find(from, at + 1) != std::string::npos)
        throw std::logic_error("the shallow event's text is not in the publication text exactly once");
    text.replace(at, from.size(), deep_event.serialize_canonical());
    return text;
}

json nested_null(int levels) {
    json value(nullptr);
    for (int i = 0; i < levels; ++i) {
        json arr = json::array();
        arr.push_back(std::move(value));
        value = std::move(arr);
    }
    return value;
}

TEST(RecordV3Vouched, VouchedAddRecordPreservesRefusalCodesRestatementsReachAndOneParseWorkCounts) {
    const record_v3::RecordLimits limits{record_v3::container_rules(4 * 1024 * 1024, 64).max_depth};
    const auto                    pub             = first_pub("run-1", solo_budget(), 10);
    const record_v3::VouchedText  vouched_journal = record_v3::vouch_journal_record(pub.journal_record);
    const record_v3::VouchedText  vouched_pub     = record_v3::vouch_publication(pub);
    const record_v3::VouchedText  vouched_rel     = record_v3::vouch_child_relation(record_v3_cases::relation_open());

    const record_v3::VisibleEntry held_journal = [&]() {
        record_v3::TransactionEncoder tmp(limits);
        (void)tmp.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
        (void)tmp.add_record(0, vouched_journal.text());
        return tmp.visible_run(0)->entries().at(0);
    }();

    expect_both_refuse(
        [&]() {
            record_v3::TransactionEncoder enc(limits);
            (void)enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
            return enc;
        },
        vouched_journal, record_v3::RecordV3ErrorCode::BadScope, 1);

    expect_both_refuse(
        [&]() {
            record_v3::TransactionEncoder enc(limits);
            (void)enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
            return enc;
        },
        vouched_rel, record_v3::RecordV3ErrorCode::WrongStream, 0);

    expect_both_refuse(
        [&]() {
            record_v3::TransactionEncoder enc(limits);
            const std::size_t             seg = enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
            (void)enc.add_record(seg, vouched_journal.text());
            return enc;
        },
        vouched_journal, record_v3::RecordV3ErrorCode::DuplicateEntry, 0);

    expect_both_refuse(
        [&]() {
            record_v3::TransactionEncoder enc(limits);
            (void)enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 2, {}, {held_journal}});
            return enc;
        },
        vouched_journal, record_v3::RecordV3ErrorCode::DuplicateEntry, 0);

    expect_both_refuse(
        [&]() {
            record_v3::TransactionEncoder enc(limits);
            (void)enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 2, {held_journal}, {}});
            return enc;
        },
        vouched_journal, record_v3::RecordV3ErrorCode::DuplicateEntry, 0);

    expect_both_refuse(
        [&]() {
            record_v3::TransactionEncoder enc(limits);
            (void)enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
            return enc;
        },
        vouched_pub, record_v3::RecordV3ErrorCode::MissingReference, 0);

    {
        auto                         pub_lin = first_pub("run-ambig", solo_budget(), 10);
        attach_initial_lineage(pub_lin);
        const record_v3::VouchedText vouched_pub_lin = record_v3::vouch_publication(pub_lin);
        expect_both_refuse(
            [&]() {
                record_v3::TransactionEncoder enc(limits);
                const std::size_t lin1 = enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Lineage, 1, {}, {}});
                const std::size_t lin2 = enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Lineage, 1, {}, {}});
                const std::size_t run  = enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
                (void)enc.add_record(lin1, pub_lin.run_generation->serialize_canonical());
                (void)enc.add_record(lin1, pub_lin.run_lineage->serialize_canonical());
                (void)enc.add_record(lin2, pub_lin.run_lineage->serialize_canonical());
                (void)enc.add_record(run, pub_lin.run_record.serialize_canonical());
                (void)enc.add_record(run, pub_lin.journal_record.serialize_canonical());
                (void)enc.add_record(run, pub_lin.events.at(0).serialize_canonical());
                return enc;
            },
            vouched_pub_lin, record_v3::RecordV3ErrorCode::AmbiguousReference, 2);
    }

    expect_both_refuse(
        [&]() {
            record_v3::TransactionEncoder enc(record_v3::RecordLimits{1});
            (void)enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
            return enc;
        },
        vouched_journal, record_v3::RecordV3ErrorCode::DepthExceeded, 0);

    // An event nested at the deepest levels its own text takes, in a publication: the publication writer refuses the
    // publication's text with the typed depth limit; the record layout's own refusal of that text (BadRecordText on the
    // text and the vouched path) stays pinned by handing it the assembled text directly.
    for (const int n : {252, 253}) {
        SCOPED_TRACE("nesting n=" + std::to_string(n));
        const auto deep_event =
            make_event("run-deep", 1, ProgramEventKind::Emit, ProgramEmitEvent{"emit-op", nested_null(n)}, 10, 1);
        ASSERT_NO_THROW((void)ProgramEvent::parse(deep_event.serialize_canonical())) << "nesting n=" << n;
        auto deep_pub   = first_pub("run-deep", solo_budget(), 10);
        deep_pub.events = {deep_event};
        expect_writer_refuses_depth(deep_pub);
        const auto shallow_event =
            make_event("run-deep", 1, ProgramEventKind::Emit, ProgramEmitEvent{"emit-op", json(nullptr)}, 10, 1);
        auto shallow_pub   = first_pub("run-deep", solo_budget(), 10);
        shallow_pub.events = {shallow_event};
        const record_v3::VouchedText vouched_deep = record_v3::VouchedTextTestAccess::mint(
            assembled_text_with_event(shallow_pub, shallow_event, deep_event), deep_pub.journal_record.id);
        expect_both_refuse(
            [&]() {
                record_v3::TransactionEncoder enc(record_v3::RecordLimits{300});
                (void)enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
                return enc;
            },
            vouched_deep, record_v3::RecordV3ErrorCode::BadRecordText, 0);
    }

    // Schema-table structural refusals tested through custom SchemaData over real minted VouchedTexts.
    const auto expect_custom_schema_refuses = [&](OwnedSchemaSet&               schema,
                                                  const record_v3::VouchedText& vouched,
                                                  record_v3::RecordV3ErrorCode  expected) {
        expect_both_refuse(
            [&]() {
                record_v3::TransactionEncoder enc(limits, schema.data);
                (void)enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
                return enc;
            },
            vouched, expected, 0);
    };

    {
        OwnedSchemaSet schema;
        schema.format_named("neograph-program-journal-record").format = "neograph-unknown-test";
        expect_custom_schema_refuses(schema, vouched_journal, record_v3::RecordV3ErrorCode::UnknownFormat);
    }
    {
        OwnedSchemaSet      schema;
        const std::uint32_t jcode = schema.format_named("neograph-program-journal-record").code;
        for (auto& t : schema.tables) {
            if (t.format_code == jcode) t.storage_schema_version = 99;
        }
        expect_custom_schema_refuses(schema, vouched_journal, record_v3::RecordV3ErrorCode::UnknownTable);
    }
    {
        OwnedSchemaSet schema;
        schema.mutate_fields("neograph-program-journal-record", "id", [&](record_v3::FieldDecl& f) {
            f.type = OwnedSchemaSet::donor_type("neograph-program-journal-record", 1, "run_id");
        });
        expect_custom_schema_refuses(schema, vouched_journal, record_v3::RecordV3ErrorCode::BadOwnId);
    }
    {
        OwnedSchemaSet schema;
        schema.mutate_fields("neograph-program-journal-record", "run_id",
                             [](record_v3::FieldDecl& f) { f.name = "renamed_run_id"; });
        expect_custom_schema_refuses(schema, vouched_journal, record_v3::RecordV3ErrorCode::UndeclaredMember);
    }
    {
        OwnedSchemaSet schema;
        schema.mutate_fields("neograph-program-journal-record", "core_checkpoint",
                             [](record_v3::FieldDecl& f) { f.presence = record_v3::Presence::AbsentUnlessSet; });
        expect_custom_schema_refuses(schema, vouched_journal, record_v3::RecordV3ErrorCode::PresenceMismatch);
    }
    {
        OwnedSchemaSet schema;
        schema.mutate_fields("neograph-program-journal-record", "sequence", [&](record_v3::FieldDecl& f) {
            f.type = OwnedSchemaSet::donor_type("neograph-program-child-relation-head", 1, "closed");
        });
        expect_custom_schema_refuses(schema, vouched_journal, record_v3::RecordV3ErrorCode::TypeMismatch);
    }
    {
        OwnedSchemaSet schema;
        schema.mutate_fields("neograph-program-journal-record", "previous_id", [&](record_v3::FieldDecl& f) {
            f.type     = OwnedSchemaSet::donor_type("neograph-program-journal-record", 1, "run_id");
            f.presence = record_v3::Presence::Required;
        });
        expect_custom_schema_refuses(schema, vouched_journal, record_v3::RecordV3ErrorCode::BadToken);
    }
    {
        OwnedSchemaSet schema;
        schema.mutate_fields("neograph-program-journal-record", "run_id", [&](record_v3::FieldDecl& f) {
            f.type = OwnedSchemaSet::donor_type("neograph-program-journal-record", 1, "bundle_id");
        });
        expect_custom_schema_refuses(schema, vouched_journal, record_v3::RecordV3ErrorCode::BadDigest);
    }
    {
        OwnedSchemaSet schema;
        const auto     big_ts_pub = first_pub("run-big-ts", solo_budget(), 5000000000LL);
        schema.mutate_fields("neograph-program-journal-record", "timestamp_ms", [&](record_v3::FieldDecl& f) {
            f.type = OwnedSchemaSet::donor_type("neograph-program-run-record", 7, "child_depth");
        });
        expect_custom_schema_refuses(
            schema, record_v3::vouch_journal_record(big_ts_pub.journal_record), record_v3::RecordV3ErrorCode::IntegerOutOfRange);
    }
    {
        OwnedSchemaSet schema;
        schema.mutate_fields("neograph-program-transition-publication", "run_record", [&](record_v3::FieldDecl& f) {
            f.type = OwnedSchemaSet::donor_type("neograph-program-transition-publication", 8, "journal_record");
        });
        expect_custom_schema_refuses(schema, vouched_pub, record_v3::RecordV3ErrorCode::WrongTargetFormat);
    }

    // Flat record work counts and exact byte/visible parity.
    {
        record_v3::TransactionEncoder text_enc(limits);
        record_v3::TransactionEncoder vouched_enc(limits);
        (void)text_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
        (void)vouched_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});

        reset_v3_work_counts();
        (void)text_enc.add_record(0, vouched_journal.text());
        const V3WorkCounts text_counts = v3_work_counts();

        reset_v3_work_counts();
        (void)vouched_enc.add_record(0, vouched_journal);
        const V3WorkCounts vouch_counts = v3_work_counts();

        EXPECT_EQ(vouch_counts, (V3WorkCounts{1, 0, 0}));
        EXPECT_EQ(text_counts, (V3WorkCounts{1, 3, 1}));
        EXPECT_LT(vouch_counts.canonicalisations, text_counts.canonicalisations);
        EXPECT_LT(vouch_counts.identity_hashes, text_counts.identity_hashes);
        EXPECT_EQ(text_enc.finish(), vouched_enc.finish());
        EXPECT_TRUE(same_visible_entries(text_enc.visible_run(0)->entries(), vouched_enc.visible_run(0)->entries()));
    }

    // Restated reference-only record: one parse, zero hashes, identical entries and visible texts.
    {
        const auto                   completed_rel = record_v3_cases::relation_completed(2);
        const record_v3::VouchedText vouched_comp  = record_v3::vouch_child_relation(completed_rel);

        record_v3::TransactionEncoder text_enc(limits);
        record_v3::TransactionEncoder vouched_enc(limits);
        (void)text_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Relation, 1, {}, {}});
        (void)vouched_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Relation, 1, {}, {}});

        reset_v3_work_counts();
        const auto tref = text_enc.add_record(0, vouched_comp.text());
        const V3WorkCounts text_counts = v3_work_counts();

        reset_v3_work_counts();
        const auto vref = vouched_enc.add_record(0, vouched_comp);
        const V3WorkCounts vouch_counts = v3_work_counts();

        EXPECT_EQ(tref.index, 1u);
        EXPECT_EQ(vref.index, 1u);
        EXPECT_EQ(vouch_counts.strict_parses, 1u);
        EXPECT_EQ(vouch_counts.identity_hashes, 0u);
        EXPECT_LT(vouch_counts.strict_parses, text_counts.strict_parses);
        EXPECT_LT(vouch_counts.canonicalisations, text_counts.canonicalisations);
        EXPECT_LT(vouch_counts.identity_hashes, text_counts.identity_hashes);
        ASSERT_EQ(vouched_enc.finish()[0].size(), 2u);
        EXPECT_EQ(text_enc.finish(), vouched_enc.finish());
        EXPECT_EQ(vouched_enc.visible_run(0)->entries().size(), 2u);
        EXPECT_TRUE(same_visible_entries(text_enc.visible_run(0)->entries(), vouched_enc.visible_run(0)->entries()));
    }

    // Reach propagation: a restated reference-only record that carries a tagged reference makes its enclosing record unreachable without peers.
    {
        auto pub_lin = first_pub("run-reach", solo_budget(), 10);
        attach_initial_lineage(pub_lin);
        const std::string gen_text = pub_lin.run_generation->serialize_canonical();

        RunInvocation inv;
        inv.owner_scope        = kOwner;
        inv.agent_id           = "agent-a";
        inv.program_version_id = digest('1');
        inv.run_id             = "run-reach";
        inv.budget             = solo_budget();
        inv.input              = json::parse(gen_text);
        inv.message_sequence   = 1;
        inv.idempotency_key    = "idem-reach";
        inv.correlation_id     = "trace-reach";

        ProgramRunRecordData run_data = copy_run_record_data(pub_lin.run_record);
        run_data.invocation           = std::move(inv);
        const ProgramRunRecord       run_rec     = ProgramRunRecord::create(std::move(run_data));
        const record_v3::VouchedText vouched_run = record_v3::vouch_run_record(run_rec);
        const record_v3::VouchedText vouched_gen = record_v3::vouch_run_generation(*pub_lin.run_generation);

        OwnedSchemaSet schema;
        schema.mutate_fields("neograph-program-run-invocation", "input", [&](record_v3::FieldDecl& f) {
            f.type = OwnedSchemaSet::donor_type("neograph-program-transition-publication", 8, "run_generation");
        });

        record_v3::TransactionEncoder text_enc(limits, schema.data);
        record_v3::TransactionEncoder vouched_enc(limits, schema.data);
        const std::size_t             tlin = text_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Lineage, 1, {}, {}});
        const std::size_t             trun = text_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
        const std::size_t             vlin = vouched_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Lineage, 1, {}, {}});
        const std::size_t             vrun = vouched_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
        ASSERT_EQ(tlin, vlin);
        ASSERT_EQ(trun, vrun);

        (void)text_enc.add_record(tlin, vouched_gen.text());
        (void)text_enc.add_record(trun, vouched_run.text());
        (void)vouched_enc.add_record(vlin, vouched_gen);
        (void)vouched_enc.add_record(vrun, vouched_run);

        EXPECT_EQ(text_enc.finish(), vouched_enc.finish());
        EXPECT_EQ(vouched_enc.peers(vrun), (std::vector<std::size_t>{vlin}));
        EXPECT_EQ(text_enc.peers(trun), vouched_enc.peers(vrun));
        EXPECT_TRUE(vouched_enc.visible_run(vrun)->entries().empty());
        EXPECT_TRUE(text_enc.visible_run(trun)->entries().empty());
    }
}

std::size_t count_embedded_occurrences_in_record(const record_v3::SchemaData& data, const neograph::json& obj);

std::size_t count_embedded_occurrences_in_value(const record_v3::SchemaData& data,
                                                const neograph::json&        value,
                                                const record_v3::TypeNode&   type) {
    switch (type.kind) {
        case record_v3::FieldKind::Struct: {
            if (!value.is_object()) return 0;
            std::size_t       total = 0;
            const auto&       st    = record_v3::struct_of(data, type);
            for (const auto& f : record_v3::fields_of(data, st)) {
                const std::string key(f.name);
                if (!value.contains(key) || value[key].is_null()) continue;
                const auto val = value[key];
                if (f.presence == record_v3::Presence::EmptyMeansNone && val.is_string() &&
                    val.get<std::string_view>().empty()) {
                    continue;
                }
                total += count_embedded_occurrences_in_value(data, val, record_v3::type_of(data, f));
            }
            return total;
        }
        case record_v3::FieldKind::List: {
            if (!value.is_array()) return 0;
            std::size_t             total = 0;
            const auto&             elem  = record_v3::element_of(data, type);
            for (const auto& item : value) {
                total += count_embedded_occurrences_in_value(data, item, elem);
            }
            return total;
        }
        case record_v3::FieldKind::Embedded: {
            if (!value.is_object()) return 0;
            return 1 + count_embedded_occurrences_in_record(data, value);
        }
        default:
            return 0;
    }
}

std::size_t count_embedded_occurrences_in_record(const record_v3::SchemaData& data, const neograph::json& obj) {
    if (!obj.is_object()) return 0;
    const std::string fmt_key(data.format_member);
    if (!obj.contains(fmt_key) || !obj[fmt_key].is_string()) return 0;
    const auto* fmt = record_v3::find_format(data, obj[fmt_key].get<std::string_view>());
    if (fmt == nullptr) return 0;
    const std::string ver_key(fmt->version_member);
    if (!obj.contains(ver_key) || !obj[ver_key].is_number_integer()) return 0;
    const auto* table = record_v3::find_table(data, fmt->code, static_cast<std::uint32_t>(obj[ver_key].get<std::int64_t>()));
    if (table == nullptr) return 0;

    std::size_t total = 0;
    for (const auto& f : record_v3::fields_of(data, *table)) {
        const auto& t = record_v3::type_of(data, f);
        if (t.kind == record_v3::FieldKind::Format || t.kind == record_v3::FieldKind::Version ||
            t.kind == record_v3::FieldKind::SelfId) {
            continue;
        }
        const std::string key(f.name);
        if (!obj.contains(key) || obj[key].is_null()) continue;
        const auto val = obj[key];
        if (f.presence == record_v3::Presence::EmptyMeansNone && val.is_string() &&
            val.get<std::string_view>().empty()) {
            continue;
        }
        total += count_embedded_occurrences_in_value(data, val, t);
    }
    return total;
}

std::string reads_snapshot_text(const Both& both) {
    MemoryV3Reader reader(both.v3);
    MemoryV3Reads  reads(both.v3, both.owner);

    std::set<std::string> run_ids = both.runs;
    for (const auto& [parent, children] : both.children) {
        run_ids.insert(parent);
        run_ids.insert(children.begin(), children.end());
    }
    const std::array<const char*, 19> kKnownRuns = {
        "run-1",    "run-3",      "run-4",   "run-l",   "run-r",   "run-s",       "run-t",
        "run-a",    "run-9",      "lin-1",   "lin-2",   "fork-1",  "replay-1",    "retained-1",
        "par-1",    "child-c",    "child-g", "run-k",   "capsule-run"};
    for (const char* id : kKnownRuns) run_ids.insert(id);
    run_ids.insert(record_v3_cases::child_synthesis_publication(false).run_record.run_id());
    run_ids.insert(record_v3_cases::publication_v7(true).run_record.run_id());

    std::set<std::string> lineage_ids = both.lineages;
    for (const char* run : {"lin-1", "fork-1", "replay-1", "capsule-run"}) {
        lineage_ids.insert(program_run_lineage_id(both.owner, run));
    }

    const auto snap = [](auto&& fn) -> std::string {
        try {
            return test_support::text(fn());
        } catch (const HistoryCorrupt& e) {
            return std::string("HistoryCorrupt:") + e.what();
        }
    };

    std::ostringstream out;
    for (const std::string& rid : run_ids) {
        out << "R:" << rid << "|" << snap([&] { return reader.run(both.owner, rid); }) << "|"
            << snap([&] { return reader.latest(both.owner, rid); }) << "|"
            << snap([&] { return reader.events(both.owner, rid, 0); }) << "|"
            << snap([&] { return reader.effects(both.owner, rid, 0); }) << "|"
            << snap([&] { return reader.javascript_commands(both.owner, rid, 0); }) << "|"
            << snap([&] { return reader.execution_lease(both.owner, rid); }) << "|"
            << snap([&] { return reader.child_relation_head(both.owner, rid); }) << "|"
            << snap([&] { return reader.child_relations(both.owner, rid, false); }) << "|"
            << snap([&] { return reader.child_syntheses(both.owner, rid); }) << "|"
            << snap([&] { return reader.context_publications(both.owner, rid, 0); }) << "|"
            << snap([&] { return reader.hook_outbox_entries(both.owner, rid); }) << "|"
            << snap([&] { return reader.migration_plan(both.owner, rid); }) << "|"
            << snap([&] { return reader.run_lineage(both.owner, rid); }) << "|"
            << snap([&] { return reads.run_record(rid, transition::TransitionReads::Lock::None); }) << "|"
            << snap([&] { return reads.relation_head(rid, transition::TransitionReads::Lock::None); }) << "\n";
    }
    for (const std::string& lid : lineage_ids) {
        out << "L:" << lid << "|" << snap([&] { return reader.lineage(both.owner, lid); }) << "|"
            << snap([&] { return reader.generation(both.owner, lid, 1); }) << "|"
            << snap([&] { return reader.generation(both.owner, lid, 2); }) << "|"
            << snap([&] { return reader.generation_initial_publication(both.owner, lid, 1); }) << "|"
            << snap([&] { return reader.generation_initial_publication(both.owner, lid, 2); }) << "|"
            << snap([&] { return reads.lineage_head(lid, transition::TransitionReads::Lock::None); }) << "\n";
    }
    return out.str();
}

json make_deep_json(int levels) {
    json cur = 1;
    for (int i = 0; i < levels; ++i) {
        json arr = json::array();
        arr.push_back(std::move(cur));
        cur = std::move(arr);
    }
    return cur;
}

TEST(RecordV3Vouched, VouchedAndTextCodecsProduceIdenticalStateAcrossAllDifferentialScripts) {
    struct ScriptTrace {
        std::vector<std::string> labels;
        std::vector<std::string> layouts;
        std::vector<std::string> kept_snapshots;
        std::vector<std::string> reads_snapshots;
        std::vector<ScopeStats>  scope_stats;
        V3WorkCounts             counts;
    };

    const auto selected = differential_scripts();
    ASSERT_GE(selected.size(), 10u);

    const auto run_one = [](const DifferentialScript& script, std::uint64_t k, bool vouched_planning) {
        std::optional<ScopedSimulatedClock> clock;
        if (script.needs_simulated_clock) clock.emplace();
        const ScopedVouchedPlanningDefault planning_mode(vouched_planning);
        struct HooksGuard {
            ~HooksGuard() { both_hooks() = BothHooks{}; }
        } hooks_guard;

        ScriptTrace  trace;
        V3WorkCounts read_overhead{};
        both_hooks().on_step = [&](Both& both, const std::string& label) {
            trace.labels.push_back(label);
            trace.layouts.push_back(both.v3.layout().describe());
            trace.kept_snapshots.push_back(kept_snapshot_text(both.v3));
            trace.scope_stats.push_back(both.v3.codec().scope_stats());
            const V3WorkCounts before_reads = v3_work_counts();
            trace.reads_snapshots.push_back(reads_snapshot_text(both));
            const V3WorkCounts after_reads = v3_work_counts();
            read_overhead.strict_parses += after_reads.strict_parses - before_reads.strict_parses;
            read_overhead.canonicalisations += after_reads.canonicalisations - before_reads.canonicalisations;
            read_overhead.identity_hashes += after_reads.identity_hashes - before_reads.identity_hashes;
        };
        reset_v3_work_counts();
        script.run(k);
        const V3WorkCounts total = v3_work_counts();
        trace.counts.strict_parses     = total.strict_parses - read_overhead.strict_parses;
        trace.counts.canonicalisations = total.canonicalisations - read_overhead.canonicalisations;
        trace.counts.identity_hashes   = total.identity_hashes - read_overhead.identity_hashes;
        return trace;
    };

    for (const std::uint64_t k : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{8}}) {
        for (const auto& script : selected) {
            SCOPED_TRACE(std::string(script.name) + " K=" + std::to_string(k));
            const ScriptTrace text_trace    = run_one(script, k, false);
            const ScriptTrace vouched_trace = run_one(script, k, true);

            ASSERT_FALSE(vouched_trace.labels.empty());
            ASSERT_EQ(vouched_trace.labels, text_trace.labels);
            for (std::size_t i = 0; i < vouched_trace.labels.size(); ++i) {
                EXPECT_EQ(vouched_trace.layouts[i], text_trace.layouts[i]) << "step " << i << ": " << vouched_trace.labels[i];
                EXPECT_EQ(vouched_trace.kept_snapshots[i], text_trace.kept_snapshots[i])
                    << "step " << i << ": " << vouched_trace.labels[i];
                EXPECT_EQ(vouched_trace.reads_snapshots[i], text_trace.reads_snapshots[i])
                    << "step " << i << ": " << vouched_trace.labels[i];
                EXPECT_EQ(vouched_trace.scope_stats[i].checks, text_trace.scope_stats[i].checks);
                EXPECT_EQ(vouched_trace.scope_stats[i].kept, text_trace.scope_stats[i].kept);
                EXPECT_EQ(vouched_trace.scope_stats[i].cold, text_trace.scope_stats[i].cold);
            }

            EXPECT_LT(vouched_trace.counts.strict_parses, text_trace.counts.strict_parses);
            EXPECT_LT(vouched_trace.counts.canonicalisations, text_trace.counts.canonicalisations);
            EXPECT_LT(vouched_trace.counts.identity_hashes, text_trace.counts.identity_hashes);
        }
    }
}

TEST(RecordV3Vouched, VouchedPlanWorkCountsMatchSingleParseAndTypedSerialisersOnly) {
    const auto& schema = record_v3::schema_data();

    // Steady-state publication increments (1-event and 2-event) with kept scopes enabled.
    {
        MemoryV3Storage vouched_v3 = make_storage(kFixtureKeptScopes, true);
        MemoryV3Storage text_v3    = make_storage(kFixtureKeptScopes, false);

        const auto first = first_pub("run-cnt", solo_budget(), 10);
        {
            const auto prepared = validate_publication_for_v3(vouched_v3, first, "");
            const auto vouched  = transition::prepare_vouched_transition(
                kOwner, "", 1, first, nullptr, nullptr, nullptr, nullptr);
            ASSERT_TRUE(vouched.has_value());
            const transition::TransitionRequest req{
                kOwner, "", 1, first, vouched->text(), nullptr, nullptr, nullptr, nullptr, true, &*vouched};
            const PublicationWrite write{req, prepared.plan, prepared.parent_before, prepared.own_before};
            Stage                  stage = vouched_v3.layout().begin_stage();
            const WritePlan        plan  = vouched_v3.codec().plan_publication(stage, vouched_v3.layout(), write);
            EXPECT_TRUE(plan.vouched);
            vouched_v3.codec().apply_write_plan(stage, plan);
            commit_stage(stage);
        }
        (void)plan_and_commit_publication(text_v3, first, "");

        auto third = with_run_data(next_pub(next_pub(first, 20), 30),
                                   [](ProgramRunRecordData& d) { d.event_sequence = 3; });
        third.events = {
            make_event("run-cnt", 2, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 25, 1),
            make_event("run-cnt", 3, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 30, 1),
        };
        const auto second = next_pub(first, 20);

        std::string expected_head = first.journal_record.id;
        for (const ProgramTransitionPublication& inc : {second, third}) {
            reset_v3_work_counts();
            const std::string  sample            = inc.serialize_canonical();
            const V3WorkCounts serialiser_counts = v3_work_counts();
            const std::size_t  embedded_occurrences =
                count_embedded_occurrences_in_record(schema, json::parse(sample));
            ASSERT_GT(embedded_occurrences, 0u);

            const auto pre_vouched = validate_publication_for_v3(vouched_v3, inc, expected_head);
            const auto pre_text    = validate_publication_for_v3(text_v3, inc, expected_head);

            WritePlan vouched_plan;
            V3WorkCounts vouched_counts{};
            {
                Stage stage = vouched_v3.layout().begin_stage();
                reset_v3_work_counts();
                const auto vouched = transition::prepare_vouched_transition(
                    kOwner, expected_head, inc.run_record.continuation().fence, inc, nullptr, nullptr, nullptr,
                    nullptr);
                ASSERT_TRUE(vouched.has_value());
                const transition::TransitionRequest req{kOwner,
                                                        expected_head,
                                                        inc.run_record.continuation().fence,
                                                        inc,
                                                        vouched->text(),
                                                        nullptr,
                                                        nullptr,
                                                        nullptr,
                                                        nullptr,
                                                        true,
                                                        &*vouched};
                const PublicationWrite write{req, pre_vouched.plan, pre_vouched.parent_before, pre_vouched.own_before};
                vouched_plan   = vouched_v3.codec().plan_publication(stage, vouched_v3.layout(), write);
                vouched_counts = v3_work_counts();
                vouched_v3.codec().apply_write_plan(stage, vouched_plan);
                commit_stage(stage);
            }

            WritePlan    text_plan;
            V3WorkCounts text_counts{};
            {
                Stage stage = text_v3.layout().begin_stage();
                reset_v3_work_counts();
                const auto bytes = transition::prepare_transition(
                    kOwner, expected_head, inc.run_record.continuation().fence, inc, nullptr, nullptr, nullptr,
                    nullptr);
                ASSERT_TRUE(bytes.has_value());
                const transition::TransitionRequest req{kOwner,
                                                        expected_head,
                                                        inc.run_record.continuation().fence,
                                                        inc,
                                                        *bytes,
                                                        nullptr,
                                                        nullptr,
                                                        nullptr,
                                                        nullptr,
                                                        true};
                const PublicationWrite write{req, pre_text.plan, pre_text.parent_before, pre_text.own_before};
                text_plan   = text_v3.codec().plan_publication(stage, text_v3.layout(), write);
                text_counts = v3_work_counts();
                text_v3.codec().apply_write_plan(stage, text_plan);
                commit_stage(stage);
            }

            EXPECT_TRUE(vouched_plan.vouched);
            EXPECT_FALSE(text_plan.vouched);
            EXPECT_EQ(vouched_counts.strict_parses, 1u);
            EXPECT_EQ(vouched_counts.identity_hashes, serialiser_counts.identity_hashes);
            EXPECT_EQ(vouched_counts.canonicalisations, serialiser_counts.canonicalisations);
            EXPECT_GT(text_counts.strict_parses, vouched_counts.strict_parses);
            EXPECT_GT(text_counts.canonicalisations, vouched_counts.canonicalisations);
            EXPECT_GT(text_counts.identity_hashes, vouched_counts.identity_hashes);

            expected_head = inc.journal_record.id;
        }
    }

    // plan_v3_relation with a relation row that carries a restated terminal_result.
    {
        MemoryV3Storage vouched_v3 = make_storage(kFixtureKeptScopes, true);
        MemoryV3Storage text_v3    = make_storage(kFixtureKeptScopes, false);

        const auto parent = first_pub("par-rel-cnt", parent_budget(), 10);
        const auto x1     = child_record("x1", leaf_grant(), "par-rel-cnt", 1, ProgramChildState::Publishing);
        auto       disp   = x1;
        disp.state        = ProgramChildState::Dispatched;
        auto cancel       = disp;
        cancel.state      = ProgramChildState::Cancelled;
        cancel.terminal_result = record_v3_cases::relation_child_result("x1", ProgramTerminalStatus::Cancelled);

        for (MemoryV3Storage* storage : {&vouched_v3, &text_v3}) {
            (void)plan_and_commit_publication(*storage, parent, "");
            {
                MemoryV3Reads reads(*storage, kOwner);
                insert_or_update_relation(*storage,
                                          transition::plan_relation_insert(reads, kOwner, "par-rel-cnt", 1, x1, false),
                                          reads, "par-rel-cnt");
            }
            {
                MemoryV3Reads reads(*storage, kOwner);
                insert_or_update_relation(
                    *storage, transition::plan_relation_update(reads, kOwner, "par-rel-cnt", 1, std::nullopt, disp, nullptr),
                    reads, "par-rel-cnt");
            }
        }

        MemoryV3Reads v_reads(vouched_v3, kOwner);
        const auto    v_plan =
            transition::plan_relation_update(v_reads, kOwner, "par-rel-cnt", 1, std::nullopt, cancel, nullptr);
        ASSERT_EQ(v_plan.status, ProgramChildRelationStatus::Applied);
        const auto          v_before = v_reads.relation_head("par-rel-cnt", transition::TransitionReads::Lock::None);
        const RelationWrite v_write{kOwner, *v_plan.row, *v_plan.head, v_before};

        MemoryV3Reads t_reads(text_v3, kOwner);
        const auto    t_plan =
            transition::plan_relation_update(t_reads, kOwner, "par-rel-cnt", 1, std::nullopt, cancel, nullptr);
        ASSERT_EQ(t_plan.status, ProgramChildRelationStatus::Applied);
        const auto          t_before = t_reads.relation_head("par-rel-cnt", transition::TransitionReads::Lock::None);
        const RelationWrite t_write{kOwner, *t_plan.row, *t_plan.head, t_before};

        reset_v3_work_counts();
        (void)v_plan.row->serialize_canonical();
        (void)v_plan.head->serialize_canonical();
        const V3WorkCounts rel_serialiser_counts = v3_work_counts();

        Stage v_stage = vouched_v3.layout().begin_stage();
        reset_v3_work_counts();
        const WritePlan    v_rel_plan   = vouched_v3.codec().plan_relation(v_stage, vouched_v3.layout(), v_write);
        const V3WorkCounts v_rel_counts = v3_work_counts();

        Stage t_stage = text_v3.layout().begin_stage();
        reset_v3_work_counts();
        const WritePlan    t_rel_plan   = text_v3.codec().plan_relation(t_stage, text_v3.layout(), t_write);
        const V3WorkCounts t_rel_counts = v3_work_counts();

        EXPECT_TRUE(v_rel_plan.vouched);
        EXPECT_FALSE(t_rel_plan.vouched);
        ASSERT_EQ(v_rel_plan.segments.size(), 1u);
        EXPECT_EQ(v_rel_plan.segments[0].entries.size(), 3u);
        EXPECT_EQ(v_rel_counts.strict_parses, 2u);
        EXPECT_EQ(v_rel_counts.identity_hashes, rel_serialiser_counts.identity_hashes);
        EXPECT_GT(t_rel_counts.strict_parses, v_rel_counts.strict_parses);
        EXPECT_GT(t_rel_counts.canonicalisations, v_rel_counts.canonicalisations);
        EXPECT_GT(t_rel_counts.identity_hashes, v_rel_counts.identity_hashes);
    }
}

TEST(RecordV3Vouched, VouchedAddRecordTreeAndPlanPublicationRefuseSameIdOtherTextInvocation) {
    const auto                    pub1 = first_pub("run-dup-tree", solo_budget(), 10);
    RunInvocation                 inv2 = pub1.run_record.invocation();
    inv2.idempotency_key               = "idem-other";
    ASSERT_EQ(inv2.id(), pub1.run_record.invocation().id());
    ASSERT_NE(inv2.serialize_canonical(), pub1.run_record.invocation().serialize_canonical());

    const auto pub2_next = with_run_data(next_pub(pub1, 20), [&](ProgramRunRecordData& d) { d.invocation = inv2; });
    const record_v3::VouchedText  vouched_pub1 = record_v3::vouch_publication(pub1);
    const record_v3::VouchedText  vouched_pub2 = record_v3::vouch_publication(pub2_next);
    const record_v3::RecordLimits limits{record_v3::container_rules(4 * 1024 * 1024, 64).max_depth};

    const auto run_router = [](std::size_t seg) -> record_v3::SegmentRouter {
        return [seg](record_v3::StreamKind kind) -> std::optional<std::size_t> {
            return kind == record_v3::StreamKind::Run ? std::optional<std::size_t>(seg) : std::nullopt;
        };
    };

    // Build visible entries of pub1 (for frame_prefix and first_segment subcases).
    record_v3::TransactionEncoder seed_enc(limits);
    const std::size_t             seed_seg = seed_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
    (void)seed_enc.add_record_tree(seed_seg, vouched_pub1, run_router(seed_seg));
    const std::vector<record_v3::VisibleEntry> held_pub1 = seed_enc.visible_run(seed_seg)->entries();

    // Subcase A: TransactionEncoder::add_record_tree when inv1 is held in entries, frame_prefix, and first_segment.
    for (int mode = 0; mode < 3; ++mode) {
        auto make_enc = [&]() {
            record_v3::TransactionEncoder enc(limits);
            if (mode == 0) {
                const std::size_t s = enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
                (void)enc.add_record_tree(s, vouched_pub1, run_router(s));
            } else if (mode == 1) {
                (void)enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 2, {}, held_pub1});
            } else {
                (void)enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 2, held_pub1, {}});
            }
            return enc;
        };

        auto                  text_enc    = make_enc();
        auto                  vouched_enc = make_enc();
        const EncoderSnapshot text_before = snapshot_encoder(text_enc);
        const EncoderSnapshot vouch_before = snapshot_encoder(vouched_enc);

        std::optional<record_v3::RecordV3ErrorCode> text_code;
        try {
            (void)text_enc.add_record_tree(0, vouched_pub2.text(), run_router(0));
            ADD_FAILURE() << "expected text add_record_tree refusal, mode " << mode;
        } catch (const record_v3::RecordV3Error& err) {
            text_code = err.code();
        }

        std::optional<record_v3::RecordV3ErrorCode> vouched_code;
        reset_v3_work_counts();
        try {
            (void)vouched_enc.add_record_tree(0, vouched_pub2, run_router(0));
            ADD_FAILURE() << "expected vouched add_record_tree refusal, mode " << mode;
        } catch (const record_v3::RecordV3Error& err) {
            vouched_code = err.code();
        }
        const V3WorkCounts vouched_counts = v3_work_counts();

        EXPECT_EQ(text_code, std::optional<record_v3::RecordV3ErrorCode>(record_v3::RecordV3ErrorCode::DuplicateEntry));
        EXPECT_EQ(vouched_code, std::optional<record_v3::RecordV3ErrorCode>(record_v3::RecordV3ErrorCode::DuplicateEntry));
        EXPECT_EQ(vouched_counts.strict_parses, 1u);
        expect_same_encoder_snapshot(snapshot_encoder(text_enc), text_before);
        expect_same_encoder_snapshot(snapshot_encoder(vouched_enc), vouch_before);
    }

    // Subcase B: plan_v3_publication against both kept-scope and cold-scope MemoryV3Storage layouts holding pub1.
    for (const KeptScopeOptions scopes : {kFixtureKeptScopes, KeptScopeOptions{0}}) {
        MemoryV3Storage vouched_v3 = make_storage(scopes, true);
        MemoryV3Storage text_v3    = make_storage(scopes, false);

        (void)plan_and_commit_publication(vouched_v3, pub1, "");
        (void)plan_and_commit_publication(text_v3, pub1, "");

        const std::string v_layout_before = vouched_v3.layout().describe();
        const std::string v_kept_before   = kept_snapshot_text(vouched_v3);
        const std::string t_layout_before = text_v3.layout().describe();
        const std::string t_kept_before   = kept_snapshot_text(text_v3);

        const auto valid_next = next_pub(pub1, 20);
        const auto v_prep     = validate_publication_for_v3(vouched_v3, valid_next, pub1.journal_record.id);
        const auto t_prep     = validate_publication_for_v3(text_v3, valid_next, pub1.journal_record.id);
        const auto prepared_vouched = transition::prepare_vouched_transition(
            kOwner, pub1.journal_record.id, pub2_next.run_record.continuation().fence, pub2_next, nullptr, nullptr,
            nullptr, nullptr);
        ASSERT_TRUE(prepared_vouched.has_value());
        const auto prepared_text = transition::prepare_transition(
            kOwner, pub1.journal_record.id, pub2_next.run_record.continuation().fence, pub2_next, nullptr, nullptr,
            nullptr, nullptr);
        ASSERT_TRUE(prepared_text.has_value());

        const transition::TransitionRequest v_req{kOwner,
                                                  pub1.journal_record.id,
                                                  pub2_next.run_record.continuation().fence,
                                                  pub2_next,
                                                  prepared_vouched->text(),
                                                  nullptr,
                                                  nullptr,
                                                  nullptr,
                                                  nullptr,
                                                  true,
                                                  &*prepared_vouched};
        const PublicationWrite v_write{v_req, v_prep.plan, v_prep.parent_before, v_prep.own_before};

        const transition::TransitionRequest t_req{kOwner,
                                                  pub1.journal_record.id,
                                                  pub2_next.run_record.continuation().fence,
                                                  pub2_next,
                                                  *prepared_text,
                                                  nullptr,
                                                  nullptr,
                                                  nullptr,
                                                  nullptr,
                                                  true};
        const PublicationWrite t_write{t_req, t_prep.plan, t_prep.parent_before, t_prep.own_before};

        std::optional<record_v3::RecordV3ErrorCode> t_code;
        {
            Stage stage = text_v3.layout().begin_stage();
            try {
                (void)text_v3.codec().plan_publication(stage, text_v3.layout(), t_write);
                ADD_FAILURE() << "expected text plan_publication refusal";
            } catch (const record_v3::RecordV3Error& err) {
                t_code = err.code();
            }
        }

        std::optional<record_v3::RecordV3ErrorCode> v_code;
        V3WorkCounts                               v_counts{};
        {
            Stage stage = vouched_v3.layout().begin_stage();
            reset_v3_work_counts();
            try {
                (void)vouched_v3.codec().plan_publication(stage, vouched_v3.layout(), v_write);
                ADD_FAILURE() << "expected vouched plan_publication refusal";
            } catch (const record_v3::RecordV3Error& err) {
                v_code = err.code();
            }
            v_counts = v3_work_counts();
        }

        EXPECT_EQ(t_code, std::optional<record_v3::RecordV3ErrorCode>(record_v3::RecordV3ErrorCode::DuplicateEntry));
        EXPECT_EQ(v_code, std::optional<record_v3::RecordV3ErrorCode>(record_v3::RecordV3ErrorCode::DuplicateEntry));
        if (scopes.budget_bytes > 0) {
            EXPECT_EQ(v_counts.strict_parses, 1u);
        }
        EXPECT_EQ(vouched_v3.layout().describe(), v_layout_before);
        EXPECT_EQ(kept_snapshot_text(vouched_v3), v_kept_before);
        EXPECT_EQ(text_v3.layout().describe(), t_layout_before);
        EXPECT_EQ(kept_snapshot_text(text_v3), t_kept_before);
    }
}

TEST(RecordV3Vouched, RefusedVouchedAddRecordTreeAtThirdEmbeddedRecordLeavesNoTrace) {
    const record_v3::RecordLimits limits{10};

    // Subcase A: Product schema, failure at exact 3rd embedded record (invocation + terminal_result succeed,
    // run_record exceeds limits.max_depth on settled_branches).
    {
        const auto pub_seed   = first_pub("run-seed", solo_budget(), 5);
        const auto valid_next = next_pub(pub_seed, 15);
        const auto bad_base   = first_pub("run-third", solo_budget(), 10);
        const auto bad_term   = with_run_data(interrupted_effect_pub(bad_base, 20), [&](ProgramRunRecordData& d) {
            d.settled_branches = json{{"branch", make_deep_json(16)}};
        });

        const auto run_router = [](std::size_t seg) -> record_v3::SegmentRouter {
            return [seg](record_v3::StreamKind kind) -> std::optional<std::size_t> {
                return kind == record_v3::StreamKind::Run ? std::optional<std::size_t>(seg) : std::nullopt;
            };
        };

        record_v3::TransactionEncoder enc(limits);
        record_v3::TransactionEncoder fresh_enc(limits);
        const std::size_t             seg       = enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
        const std::size_t             fresh_seg = fresh_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});

        reset_v3_work_counts();
        (void)enc.add_record_tree(seg, record_v3::vouch_publication(pub_seed), run_router(seg));
        const V3WorkCounts seed_counts = v3_work_counts();
        EXPECT_TRUE(enc.all_vouched());
        EXPECT_EQ(seed_counts.strict_parses, 1u);

        (void)fresh_enc.add_record_tree(fresh_seg, record_v3::vouch_publication(pub_seed), run_router(fresh_seg));

        const EncoderSnapshot before = snapshot_encoder(enc);
        std::optional<record_v3::RecordV3ErrorCode> code;
        try {
            (void)enc.add_record_tree(seg, record_v3::vouch_publication(bad_term), run_router(seg));
            ADD_FAILURE() << "expected DepthExceeded at 3rd embedded record";
        } catch (const record_v3::RecordV3Error& err) {
            code = err.code();
        }
        EXPECT_EQ(code, std::optional<record_v3::RecordV3ErrorCode>(record_v3::RecordV3ErrorCode::DepthExceeded));
        expect_same_encoder_snapshot(snapshot_encoder(enc), before);

        (void)enc.add_record_tree(seg, record_v3::vouch_publication(valid_next), run_router(seg));
        (void)fresh_enc.add_record_tree(fresh_seg, record_v3::vouch_publication(valid_next), run_router(fresh_seg));
        expect_same_encoder_snapshot(snapshot_encoder(enc), snapshot_encoder(fresh_enc));
    }

    // Subcase B: Peer + reaches_tag rollback at the 3rd embedded record.
    {
        auto pub_lin = first_pub("run-lin-seed", solo_budget(), 10);
        attach_initial_lineage(pub_lin);
        const std::string            gen_text    = pub_lin.run_generation->serialize_canonical();
        const record_v3::VouchedText vouched_gen = record_v3::vouch_run_generation(*pub_lin.run_generation);
        const record_v3::VouchedText vouched_jrn = record_v3::vouch_journal_record(pub_lin.journal_record);

        OwnedSchemaSet schema;
        schema.mutate_fields("neograph-program-run-invocation", "input", [&](record_v3::FieldDecl& f) {
            f.type = OwnedSchemaSet::donor_type("neograph-program-transition-publication", 8, "run_generation");
        });

        auto with_tagged_invocation = [&](ProgramTransitionPublication pub) {
            RunInvocation inv = pub.run_record.invocation();
            inv.input         = json::parse(gen_text);
            return with_run_data(std::move(pub), [&](ProgramRunRecordData& d) { d.invocation = std::move(inv); });
        };

        const auto bad_base = first_pub("run-third-peer", solo_budget(), 10);
        const auto bad_tagged =
            with_run_data(with_tagged_invocation(interrupted_effect_pub(bad_base, 20)), [&](ProgramRunRecordData& d) {
                d.settled_branches = json{{"branch", make_deep_json(16)}};
            });
        const auto good_base   = first_pub("run-good-peer", solo_budget(), 30);
        const auto good_tagged = with_tagged_invocation(good_base);

        const auto router = [](record_v3::StreamKind kind) -> std::optional<std::size_t> {
            if (kind == record_v3::StreamKind::Lineage) return 0u;
            if (kind == record_v3::StreamKind::Run) return 1u;
            return std::nullopt;
        };

        record_v3::TransactionEncoder enc(limits, schema.data);
        record_v3::TransactionEncoder fresh_enc(limits, schema.data);
        const std::size_t lin_seg       = enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Lineage, 1, {}, {}});
        const std::size_t run_seg       = enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
        const std::size_t fresh_lin_seg = fresh_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Lineage, 1, {}, {}});
        const std::size_t fresh_run_seg = fresh_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});

        (void)enc.add_record(lin_seg, vouched_gen);
        (void)enc.add_record(run_seg, vouched_jrn);
        (void)fresh_enc.add_record(fresh_lin_seg, vouched_gen);
        (void)fresh_enc.add_record(fresh_run_seg, vouched_jrn);

        const EncoderSnapshot before = snapshot_encoder(enc);
        ASSERT_TRUE(before.peers[run_seg].empty());

        std::optional<record_v3::RecordV3ErrorCode> code;
        try {
            (void)enc.add_record_tree(run_seg, record_v3::vouch_publication(bad_tagged), router);
            ADD_FAILURE() << "expected DepthExceeded with peer and reach rollback";
        } catch (const record_v3::RecordV3Error& err) {
            code = err.code();
        }
        EXPECT_EQ(code, std::optional<record_v3::RecordV3ErrorCode>(record_v3::RecordV3ErrorCode::DepthExceeded));
        expect_same_encoder_snapshot(snapshot_encoder(enc), before);
        EXPECT_TRUE(enc.peers(run_seg).empty());

        (void)enc.add_record_tree(run_seg, record_v3::vouch_publication(good_tagged), router);
        (void)fresh_enc.add_record_tree(fresh_run_seg, record_v3::vouch_publication(good_tagged), router);
        expect_same_encoder_snapshot(snapshot_encoder(enc), snapshot_encoder(fresh_enc));
    }
}

TEST(RecordV3Vouched, InMemoryAndSqliteStoresAlwaysPlanFromVouchedTexts) {
    const auto parent = first_pub("par-store", parent_budget(), 10);
    const auto inc    = next_pub(parent, 20);
    const auto x1     = child_record("x1", leaf_grant(), "par-store", 1, ProgramChildState::Publishing);
    auto       disp   = x1;
    disp.state        = ProgramChildState::Dispatched;

    // In-memory store: publication (first & increment), takeover, relation insert, relation update.
    {
        auto mem_store = InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{true});
        std::vector<bool>              mem_vouched;
        struct MemHookGuard {
            InMemoryProgramTransitionStore& s;
            ~MemHookGuard() { InMemoryStoreShadowAccess::set_plan_hook(s, {}); }
        } guard{mem_store};
        InMemoryStoreShadowAccess::set_plan_hook(mem_store, [&](WritePlan& plan) { mem_vouched.push_back(plan.vouched); });

        ASSERT_EQ(mem_store.compare_publish_sync(kOwner, "", 1, parent), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(mem_store.compare_publish_sync(kOwner, parent.journal_record.id, 1, inc),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(mem_store.compare_publish_takeover_sync(kOwner, "par-store", inc.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(mem_store.insert_child_relation_sync(kOwner, "par-store", 2, x1).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(mem_store.update_child_relation_sync(kOwner, "par-store", 2, std::nullopt, disp).status,
                  ProgramChildRelationStatus::Applied);

        EXPECT_EQ(mem_vouched, (std::vector<bool>(5, true)));
    }

#if defined(NEOGRAPH_TEST_HAS_SQLITE)
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-vouched-sqlite-");
        const std::string                          db_path = dir.file("store.db");
        struct SqlGuard {
            std::string path;
            ~SqlGuard() {
                SqliteStoreShadowAccess::clear_open_hooks(path);
            }
        } sql_guard{db_path};

        SQLiteProgramTransitionStore::Options opts;
        opts.write_format = 3;
        SQLiteProgramTransitionStore sql_store(db_path, opts);
        std::vector<bool>            sql_vouched;
        const auto                   arm_hook = [&] {
            SqliteStoreShadowAccess::set_next_write_plan_hook(
                sql_store, [&](WritePlan& plan) { sql_vouched.push_back(plan.vouched); });
        };

        arm_hook();
        ASSERT_EQ(sql_store.compare_publish_sync(kOwner, "", 1, parent), ProgramTransitionPublishResult::Published);
        arm_hook();
        ASSERT_EQ(sql_store.compare_publish_sync(kOwner, parent.journal_record.id, 1, inc),
                  ProgramTransitionPublishResult::Published);
        arm_hook();
        ASSERT_EQ(sql_store.compare_publish_takeover_sync(kOwner, "par-store", inc.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
        arm_hook();
        ASSERT_EQ(sql_store.insert_child_relation_sync(kOwner, "par-store", 2, x1).status,
                  ProgramChildRelationStatus::Applied);
        arm_hook();
        ASSERT_EQ(sql_store.update_child_relation_sync(kOwner, "par-store", 2, std::nullopt, disp).status,
                  ProgramChildRelationStatus::Applied);

        EXPECT_EQ(sql_vouched, (std::vector<bool>(5, true)));
    }
#endif

    // Negative control: a hand-built TransitionRequest without vouched_publication is planned via the text path.
    {
        MemoryV3Storage    v3(config_with_k(8), LayoutOptions{3}, kFixtureKeptScopes);
        const auto         prep = validate_publication_for_v3(v3, parent, "");
        const transition::TransitionRequest unvouched_req{
            kOwner, "", 1, parent, prep.bytes, nullptr, nullptr, nullptr, nullptr, true};
        const PublicationWrite write{unvouched_req, prep.plan, prep.parent_before, prep.own_before};
        Stage                  stage          = v3.layout().begin_stage();
        const WritePlan        unvouched_plan = v3.codec().plan_publication(stage, v3.layout(), write);
        EXPECT_FALSE(unvouched_plan.vouched);
    }
}

TEST(RecordV3Vouched, V3LayerWorkScopeCountsDirectMemberLookupAndJsonDeepCopy) {
    reset_v3_work_counts();
    json sample = json{{"alpha", 7}, {"beta", "x"}};

    // Outside V3LayerWorkScope, lookups and deep copies do not increment the v3-layer counters.
    {
        json outside_copy(sample);
        EXPECT_TRUE(outside_copy.contains("alpha"));
        EXPECT_EQ(outside_copy["alpha"].get<int>(), 7);
        EXPECT_EQ(v3_encoder_work_counts(), (V3EncoderWorkCounts{0, 0, 0}));
        EXPECT_EQ(v3_json_deep_copy_count(), 0u);
        EXPECT_EQ(v3_member_lookup_count(), 0u);
    }

    // Inside V3LayerWorkScope, each member lookup by key and JSON deep copy increments its counter.
    {
        neograph::detail::V3LayerWorkScope scope;
        EXPECT_TRUE(sample.contains("alpha"));
        EXPECT_EQ(v3_member_lookup_count(), 1u);
        EXPECT_EQ(v3_json_deep_copy_count(), 0u);

        EXPECT_EQ(sample["alpha"].get<int>(), 7);
        EXPECT_EQ(v3_member_lookup_count(), 2u);
        EXPECT_EQ(v3_json_deep_copy_count(), 0u);

        json scoped_copy(sample);
        EXPECT_EQ(scoped_copy.size(), 2u);
        EXPECT_EQ(v3_json_deep_copy_count(), 1u);
        EXPECT_EQ(v3_member_lookup_count(), 2u);
        EXPECT_EQ(v3_encoder_work_counts(), (V3EncoderWorkCounts{1, 0, 2}));
    }

    // Exiting the scope disables counting again.
    {
        json after_copy(sample);
        EXPECT_TRUE(after_copy.contains("beta"));
        EXPECT_EQ(v3_encoder_work_counts(), (V3EncoderWorkCounts{1, 0, 2}));
    }
}

TEST(RecordV3Vouched, PlanCallsRecordV3LayerDeepCopiesStrictTreeValidationsAndMemberLookups) {
    // Non-v3 calls do not increment the v3-layer counters.
    {
        reset_v3_work_counts();
        json sample = json{{"a", 1}, {"b", json::array()}};
        json copy(sample);
        EXPECT_TRUE(copy.contains("a"));
        EXPECT_EQ(copy["a"].get<int>(), 1);
        (void)neograph::program::detail::parse_json_strict("{\"a\":1}");
        EXPECT_EQ(v3_encoder_work_counts(), (V3EncoderWorkCounts{0, 0, 0}));
        EXPECT_EQ(v3_json_deep_copy_count(), 0u);
        EXPECT_EQ(v3_strict_tree_validation_count(), 0u);
        EXPECT_EQ(v3_member_lookup_count(), 0u);
    }

    struct MeasuredPlanCounts {
        V3WorkCounts        work;
        V3EncoderWorkCounts encoder;
        bool                vouched = false;
    };

    const auto assert_counter_getters_match = [](const V3EncoderWorkCounts& counts) {
        EXPECT_EQ(v3_json_deep_copy_count(), counts.json_deep_copies);
        EXPECT_EQ(v3_strict_tree_validation_count(), counts.strict_tree_validations);
        EXPECT_EQ(v3_member_lookup_count(), counts.member_lookups);
    };

    const auto plan_pub = [&](MemoryV3Storage&                    storage,
                              const ProgramTransitionPublication& pub,
                              std::string_view                    expected_head,
                              bool                                vouched) -> MeasuredPlanCounts {
        const auto prepared = validate_publication_for_v3(storage, pub, expected_head);
        std::optional<record_v3::VouchedText> vouched_pub;
        std::string                           text_bytes;
        if (vouched) {
            vouched_pub = transition::prepare_vouched_transition(
                kOwner, expected_head, pub.run_record.continuation().fence, pub, nullptr, nullptr, nullptr, nullptr);
            if (!vouched_pub.has_value()) {
                throw std::runtime_error("prepare_vouched_transition rejected publication");
            }
        } else {
            const auto bytes = transition::prepare_transition(
                kOwner, expected_head, pub.run_record.continuation().fence, pub, nullptr, nullptr, nullptr, nullptr);
            if (!bytes.has_value()) {
                throw std::runtime_error("prepare_transition rejected publication");
            }
            text_bytes = *bytes;
        }
        const transition::TransitionRequest req{kOwner,
                                                expected_head,
                                                pub.run_record.continuation().fence,
                                                pub,
                                                vouched ? vouched_pub->text() : std::string_view(text_bytes),
                                                nullptr,
                                                nullptr,
                                                nullptr,
                                                nullptr,
                                                true,
                                                vouched ? &*vouched_pub : nullptr};
        const PublicationWrite write{req, prepared.plan, prepared.parent_before, prepared.own_before};
        Stage                  stage = storage.layout().begin_stage();
        reset_v3_work_counts();
        assert_counter_getters_match(v3_encoder_work_counts());
        EXPECT_EQ(v3_encoder_work_counts(), (V3EncoderWorkCounts{0, 0, 0}));

        const WritePlan           plan     = storage.codec().plan_publication(stage, storage.layout(), write);
        const V3WorkCounts        work     = v3_work_counts();
        const V3EncoderWorkCounts encoder  = v3_encoder_work_counts();
        assert_counter_getters_match(encoder);
        storage.codec().apply_write_plan(stage, plan);
        commit_stage(stage);
        return MeasuredPlanCounts{work, encoder, plan.vouched};
    };

    const auto assert_vouched_and_text_counts = [](const char*               label,
                                                   const MeasuredPlanCounts& vouched,
                                                   const MeasuredPlanCounts& text) {
        SCOPED_TRACE(label);
        EXPECT_TRUE(vouched.vouched);
        EXPECT_FALSE(text.vouched);
        EXPECT_EQ(vouched.encoder.json_deep_copies, 0u);
        EXPECT_LE(vouched.encoder.strict_tree_validations, 1u);
        EXPECT_EQ(vouched.encoder.strict_tree_validations, 0u);
        EXPECT_EQ(vouched.encoder.member_lookups, 0u);
        EXPECT_EQ(text.encoder.json_deep_copies, 0u);
        EXPECT_GT(text.encoder.strict_tree_validations, vouched.encoder.strict_tree_validations);
        EXPECT_EQ(text.encoder.member_lookups, 0u);
        EXPECT_GT(vouched.work.strict_parses, 0u);
        EXPECT_GT(text.work.strict_parses, vouched.work.strict_parses);
        EXPECT_GT(text.work.canonicalisations, vouched.work.canonicalisations);
        EXPECT_GT(text.work.identity_hashes, vouched.work.identity_hashes);
    };

    MemoryV3Storage vouched_v3 = make_storage(kFixtureKeptScopes, true);
    MemoryV3Storage text_v3    = make_storage(kFixtureKeptScopes, false);

    // First publication.
    const auto first = first_pub("par-1", parent_budget(), 10);
    assert_vouched_and_text_counts("first_publication",
                                   plan_pub(vouched_v3, first, "", true),
                                   plan_pub(text_v3, first, "", false));

    // Steady-state increment.
    const auto second = next_pub(first, 20);
    assert_vouched_and_text_counts("steady_state_increment",
                                   plan_pub(vouched_v3, second, first.journal_record.id, true),
                                   plan_pub(text_v3, second, first.journal_record.id, false));

    // Emit publication with nested JSON payload (exercises FieldKind::Json objects and arrays).
    const auto emit_first = first_pub("par-emit", solo_budget(), 10);
    assert_vouched_and_text_counts("emit_first_publication",
                                   plan_pub(vouched_v3, emit_first, "", true),
                                   plan_pub(text_v3, emit_first, "", false));
    json nested_child      = json::object();
    nested_child["b_inner"] = "v";
    nested_child["a_inner"] = 2;
    json nested_arr        = json::array();
    nested_arr.push_back(std::move(nested_child));
    json nested_payload    = json::object();
    nested_payload["z_key"] = 1;
    nested_payload["a_arr"] = std::move(nested_arr);
    auto emit_next          = with_run_data(next_pub(emit_first, 20),
                                            [](ProgramRunRecordData& d) { d.event_sequence = 2; });
    emit_next.events        = {
        make_event("par-emit", 2, ProgramEventKind::Emit,
                   ProgramEmitEvent{"emit-op", std::move(nested_payload)}, 20, 1),
    };
    assert_vouched_and_text_counts("emit_nested_json_payload",
                                   plan_pub(vouched_v3, emit_next, emit_first.journal_record.id, true),
                                   plan_pub(text_v3, emit_next, emit_first.journal_record.id, false));

    // Takeover.
    const auto plan_takeover = [&](MemoryV3Storage& storage) -> MeasuredPlanCounts {
        const auto decision = decide_takeover(V3Source{MemoryV3Reader(storage)}, kOwner, "par-1",
                                              second.journal_record.id, 1, nullptr);
        if (decision.stale || !decision.takeover.has_value()) {
            throw std::runtime_error("decide_takeover failed");
        }
        const TakeoverWrite write{kOwner, second.journal_record.id, 1, *decision.takeover, nullptr};
        Stage               stage = storage.layout().begin_stage();
        reset_v3_work_counts();
        assert_counter_getters_match(v3_encoder_work_counts());
        EXPECT_EQ(v3_encoder_work_counts(), (V3EncoderWorkCounts{0, 0, 0}));

        const WritePlan           plan    = storage.codec().plan_takeover(stage, storage.layout(), write);
        const V3WorkCounts        work    = v3_work_counts();
        const V3EncoderWorkCounts encoder = v3_encoder_work_counts();
        assert_counter_getters_match(encoder);
        storage.codec().apply_write_plan(stage, plan);
        commit_stage(stage);
        return MeasuredPlanCounts{work, encoder, plan.vouched};
    };
    assert_vouched_and_text_counts("takeover", plan_takeover(vouched_v3), plan_takeover(text_v3));

    // Relation write with a restated result.
    const auto x1   = child_record("x1", leaf_grant(), "par-1", 1, ProgramChildState::Publishing);
    auto       disp = x1;
    disp.state      = ProgramChildState::Dispatched;
    for (MemoryV3Storage* storage : {&vouched_v3, &text_v3}) {
        {
            MemoryV3Reads reads(*storage, kOwner);
            insert_or_update_relation(*storage, transition::plan_relation_insert(reads, kOwner, "par-1", 2, x1, false),
                                      reads, "par-1");
        }
        {
            MemoryV3Reads reads(*storage, kOwner);
            insert_or_update_relation(
                *storage, transition::plan_relation_update(reads, kOwner, "par-1", 2, std::nullopt, disp, nullptr),
                reads, "par-1");
        }
    }

    auto cancelled            = disp;
    cancelled.state           = ProgramChildState::Cancelled;
    cancelled.terminal_result = record_v3_cases::relation_child_result("x1", ProgramTerminalStatus::Cancelled);

    const auto plan_restated_relation = [&](MemoryV3Storage& storage) -> MeasuredPlanCounts {
        MemoryV3Reads reads(storage, kOwner);
        const auto    rel_plan =
            transition::plan_relation_update(reads, kOwner, "par-1", 2, std::nullopt, cancelled, nullptr);
        if (rel_plan.status != ProgramChildRelationStatus::Applied || !rel_plan.row || !rel_plan.head) {
            throw std::runtime_error("plan_relation_update failed");
        }
        const auto          before = reads.relation_head("par-1", transition::TransitionReads::Lock::None);
        const RelationWrite write{kOwner, *rel_plan.row, *rel_plan.head, before};
        Stage               stage = storage.layout().begin_stage();
        reset_v3_work_counts();
        assert_counter_getters_match(v3_encoder_work_counts());
        EXPECT_EQ(v3_encoder_work_counts(), (V3EncoderWorkCounts{0, 0, 0}));

        const WritePlan           plan    = storage.codec().plan_relation(stage, storage.layout(), write);
        const V3WorkCounts        work    = v3_work_counts();
        const V3EncoderWorkCounts encoder = v3_encoder_work_counts();
        assert_counter_getters_match(encoder);
        storage.codec().apply_write_plan(stage, plan);
        commit_stage(stage);
        return MeasuredPlanCounts{work, encoder, plan.vouched};
    };
    assert_vouched_and_text_counts("restated_relation",
                                   plan_restated_relation(vouched_v3),
                                   plan_restated_relation(text_v3));
}

TEST(RecordV3Vouched, VouchedRefusalOrderMatchesTextPathOnCompetingFaults) {
    const record_v3::RecordLimits limits{record_v3::container_rules(4 * 1024 * 1024, 64).max_depth};
    const auto                    base_pub     = first_pub("run-refusal-order", solo_budget(), 10);
    const std::string             base_journal = base_pub.journal_record.serialize_canonical();

    const auto expect_competing_refusal = [&](const char*                  label,
                                              const json&                  mutated,
                                              record_v3::RecordV3ErrorCode expected) {
        SCOPED_TRACE(label);
        const std::string            canonical = neograph::detail::canonical_json_bytes(mutated);
        const record_v3::VouchedText vouched   = record_v3::VouchedTextTestAccess::mint(canonical);

        record_v3::TransactionEncoder text_enc(limits);
        record_v3::TransactionEncoder vouched_enc(limits);
        (void)text_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
        (void)vouched_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
        const EncoderSnapshot text_before  = snapshot_encoder(text_enc);
        const EncoderSnapshot vouch_before = snapshot_encoder(vouched_enc);

        std::optional<record_v3::RecordV3ErrorCode> text_code;
        reset_v3_work_counts();
        try {
            (void)text_enc.add_record(0, vouched.text());
            ADD_FAILURE() << "expected text add_record refusal";
        } catch (const record_v3::RecordV3Error& err) {
            text_code = err.code();
        }
        const V3EncoderWorkCounts text_counts = v3_encoder_work_counts();

        std::optional<record_v3::RecordV3ErrorCode> vouch_code;
        reset_v3_work_counts();
        try {
            (void)vouched_enc.add_record(0, vouched);
            ADD_FAILURE() << "expected vouched add_record refusal";
        } catch (const record_v3::RecordV3Error& err) {
            vouch_code = err.code();
        }
        const V3EncoderWorkCounts vouch_counts = v3_encoder_work_counts();

        EXPECT_EQ(text_code, std::optional<record_v3::RecordV3ErrorCode>(expected));
        EXPECT_EQ(vouch_code, text_code);
        EXPECT_EQ(vouch_counts.json_deep_copies, 0u);
        EXPECT_EQ(vouch_counts.member_lookups, 0u);
        EXPECT_EQ(text_counts.json_deep_copies, 0u);
        EXPECT_EQ(text_counts.member_lookups, 0u);
        expect_same_encoder_snapshot(snapshot_encoder(text_enc), text_before);
        expect_same_encoder_snapshot(snapshot_encoder(vouched_enc), vouch_before);
    };

    // Undeclared member (first and last in canonical member order) AND missing required member.
    {
        json j = json::parse(base_journal);
        j.erase("run_id");
        j["aaa_extra"] = 1;
        expect_competing_refusal("undeclared_first_and_missing_required", j, record_v3::RecordV3ErrorCode::UndeclaredMember);
    }
    {
        json j = json::parse(base_journal);
        j.erase("run_id");
        j["zzz_extra"] = 1;
        expect_competing_refusal("undeclared_last_and_missing_required", j, record_v3::RecordV3ErrorCode::UndeclaredMember);
    }

    // Missing required member ("run_id") AND type mismatch in a later declared field ("bundle_id"),
    // plus the reverse pair where the earlier declared field carries the type mismatch.
    {
        json j = json::parse(base_journal);
        j.erase("run_id");
        j["bundle_id"] = 123;
        expect_competing_refusal("missing_required_then_later_type_mismatch",
                                 j,
                                 record_v3::RecordV3ErrorCode::PresenceMismatch);
    }
    {
        json j = json::parse(base_journal);
        j["run_id"] = 123;
        j.erase("bundle_id");
        expect_competing_refusal("type_mismatch_then_later_missing_required",
                                 j,
                                 record_v3::RecordV3ErrorCode::TypeMismatch);
    }

    // Null in a non-nullable field AND an undeclared member sorting after it.
    {
        json j = json::parse(base_journal);
        j["bundle_id"] = nullptr;
        j["zzz_extra"] = 1;
        expect_competing_refusal("null_required_and_undeclared", j, record_v3::RecordV3ErrorCode::UndeclaredMember);
    }
    {
        json j = json::parse(base_journal);
        j["previous_id"] = nullptr;
        j["zzz_extra"]   = 1;
        expect_competing_refusal("null_empty_means_none_and_undeclared", j, record_v3::RecordV3ErrorCode::UndeclaredMember);
    }

    // Competing faults inside a nested struct ("continuation").
    {
        json j = json::parse(base_journal);
        j["continuation"]["state"]     = nullptr;
        j["continuation"]["zzz_extra"] = 1;
        expect_competing_refusal("struct_null_required_and_undeclared", j, record_v3::RecordV3ErrorCode::UndeclaredMember);
    }
    {
        json j = json::parse(base_journal);
        j["continuation"].erase("state");
        j["continuation"]["attempt"] = "not-uint";
        expect_competing_refusal("struct_missing_required_then_type_mismatch",
                                 j,
                                 record_v3::RecordV3ErrorCode::PresenceMismatch);
    }

    // Embedded record competing faults routed through add_record_tree.
    {
        const record_v3::SegmentRouter run_router = [](record_v3::StreamKind kind) -> std::optional<std::size_t> {
            if (kind == record_v3::StreamKind::Run) return 0u;
            return std::nullopt;
        };
        const auto run_tree_case = [&](const char*                  label,
                                       const json&                  pub_json,
                                       record_v3::RecordV3ErrorCode expected) {
            SCOPED_TRACE(label);
            const std::string            canonical = neograph::detail::canonical_json_bytes(pub_json);
            const record_v3::VouchedText vouched   = record_v3::VouchedTextTestAccess::mint(canonical);

            record_v3::TransactionEncoder text_enc(limits);
            record_v3::TransactionEncoder vouched_enc(limits);
            (void)text_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
            (void)vouched_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
            const EncoderSnapshot text_before  = snapshot_encoder(text_enc);
            const EncoderSnapshot vouch_before = snapshot_encoder(vouched_enc);

            std::optional<record_v3::RecordV3ErrorCode> text_code;
            reset_v3_work_counts();
            try {
                (void)text_enc.add_record_tree(0, vouched.text(), run_router);
                ADD_FAILURE() << "expected text add_record_tree refusal";
            } catch (const record_v3::RecordV3Error& err) {
                text_code = err.code();
            }
            const V3EncoderWorkCounts text_counts = v3_encoder_work_counts();

            std::optional<record_v3::RecordV3ErrorCode> vouch_code;
            reset_v3_work_counts();
            try {
                (void)vouched_enc.add_record_tree(0, vouched, run_router);
                ADD_FAILURE() << "expected vouched add_record_tree refusal";
            } catch (const record_v3::RecordV3Error& err) {
                vouch_code = err.code();
            }
            const V3EncoderWorkCounts vouch_counts = v3_encoder_work_counts();

            EXPECT_EQ(text_code, std::optional<record_v3::RecordV3ErrorCode>(expected));
            EXPECT_EQ(vouch_code, text_code);
            EXPECT_EQ(vouch_counts.json_deep_copies, 0u);
            EXPECT_EQ(vouch_counts.member_lookups, 0u);
            EXPECT_EQ(text_counts.json_deep_copies, 0u);
            EXPECT_EQ(text_counts.member_lookups, 0u);
            expect_same_encoder_snapshot(snapshot_encoder(text_enc), text_before);
            expect_same_encoder_snapshot(snapshot_encoder(vouched_enc), vouch_before);
        };

        json pub_undef = json::parse(base_pub.serialize_canonical());
        pub_undef["journal_record"]["bundle_id"] = nullptr;
        pub_undef["journal_record"]["zzz_extra"] = 1;
        run_tree_case("tree_embedded_null_and_undeclared", pub_undef, record_v3::RecordV3ErrorCode::UndeclaredMember);

        json pub_order = json::parse(base_pub.serialize_canonical());
        pub_order["journal_record"].erase("run_id");
        pub_order["journal_record"]["bundle_id"] = 123;
        run_tree_case("tree_embedded_missing_then_type_mismatch",
                      pub_order,
                      record_v3::RecordV3ErrorCode::PresenceMismatch);
    }
}

TEST(RecordV3Vouched, VouchedRecordWithMemberOrderDifferingFromDeclaredOrderEncodesIdenticalTuple) {
    const record_v3::RecordLimits limits{record_v3::container_rules(4 * 1024 * 1024, 64).max_depth};
    const auto                    pub1 = first_pub("run-order", solo_budget(), 10);

    const auto count_member_order_differences = [](std::string_view canonical_text,
                                                   std::string_view format_name) -> std::size_t {
        const json                    parsed = json::parse(canonical_text);
        const record_v3::FormatEntry* fmt    = record_v3::find_format(format_name);
        if (fmt == nullptr) return 0;
        const std::string ver_key(fmt->version_member);
        if (!parsed.contains(ver_key) || !parsed[ver_key].is_number_unsigned()) return 0;
        const auto version = static_cast<std::uint32_t>(parsed[ver_key].get<unsigned long long>());
        const record_v3::FieldTable* table = record_v3::find_table(fmt->code, version);
        if (table == nullptr) return 0;

        std::vector<std::string> json_names;
        for (auto it = parsed.begin(), end = parsed.end(); it != end; ++it) {
            json_names.push_back(it.key());
        }
        std::vector<std::string> declared_present_names;
        for (const auto& f : record_v3::fields_of(record_v3::schema_data(), *table)) {
            if (std::find(json_names.begin(), json_names.end(), f.name) != json_names.end()) {
                declared_present_names.emplace_back(f.name);
            }
        }
        if (json_names.size() != declared_present_names.size()) return 0;
        std::size_t diff = 0;
        for (std::size_t i = 0; i < json_names.size(); ++i) {
            if (json_names[i] != declared_present_names[i]) {
                ++diff;
            }
        }
        return diff;
    };

    // Case A: flat record whose canonical alphabetical member order differs from declared field order.
    {
        const auto journal2 = ProgramJournalRecord::create({
            pub1.journal_record.id,
            "run-order",
            digest('1'),
            digest('2'),
            2,
            {"root", ContinuationState::Running, 1, 2},
            solo_budget(),
            solo_budget(),
            checkpoint_of("run-order"),
            20,
        });
        const record_v3::VouchedText vouched_journal = record_v3::vouch_journal_record(journal2);
        ASSERT_GE(count_member_order_differences(vouched_journal.text(), "neograph-program-journal-record"), 3u);

        record_v3::TransactionEncoder text_enc(limits);
        record_v3::TransactionEncoder vouched_enc(limits);
        (void)text_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
        (void)vouched_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});

        reset_v3_work_counts();
        const auto                tref        = text_enc.add_record(0, vouched_journal.text());
        const V3EncoderWorkCounts text_counts = v3_encoder_work_counts();

        reset_v3_work_counts();
        const auto                vref         = vouched_enc.add_record(0, vouched_journal);
        const V3EncoderWorkCounts vouch_counts = v3_encoder_work_counts();

        EXPECT_EQ(tref.segment, vref.segment);
        EXPECT_EQ(tref.index, vref.index);
        EXPECT_EQ(vouch_counts.json_deep_copies, 0u);
        EXPECT_EQ(vouch_counts.member_lookups, 0u);
        EXPECT_EQ(text_counts.json_deep_copies, 0u);
        EXPECT_EQ(text_counts.member_lookups, 0u);
        EXPECT_EQ(vouched_enc.finish(), text_enc.finish());
        EXPECT_TRUE(same_visible_entries(text_enc.visible_run(0)->entries(), vouched_enc.visible_run(0)->entries()));

        record_v3::TransactionDecoder dec(limits);
        (void)dec.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}}, vouched_enc.finish()[0], {});
        EXPECT_EQ(dec.rebuild_and_verify(0, vref.index), vouched_journal.text());
    }

    // Case B: nested record tree with AbsentUnlessSet members and embedded invocation.
    {
        ProgramRunRecordData run_data = copy_run_record_data(pub1.run_record);
        run_data.logical_run_id       = "logical-run-order";
        run_data.exact_checkpoint     = checkpoint_of("run-order");
        run_data.exact_checkpoint_content_id = digest('9');
        const ProgramRunRecord       run_rec     = ProgramRunRecord::create(std::move(run_data));
        const record_v3::VouchedText vouched_run = record_v3::vouch_run_record(run_rec);
        ASSERT_GE(count_member_order_differences(vouched_run.text(), "neograph-program-run-record"), 3u);

        const record_v3::SegmentRouter run_router = [](record_v3::StreamKind kind) -> std::optional<std::size_t> {
            if (kind == record_v3::StreamKind::Run) return 0u;
            return std::nullopt;
        };

        record_v3::TransactionEncoder text_enc(limits);
        record_v3::TransactionEncoder vouched_enc(limits);
        (void)text_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
        (void)vouched_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});

        reset_v3_work_counts();
        const auto                tref        = text_enc.add_record_tree(0, vouched_run.text(), run_router);
        const V3EncoderWorkCounts text_counts = v3_encoder_work_counts();

        reset_v3_work_counts();
        const auto                vref         = vouched_enc.add_record_tree(0, vouched_run, run_router);
        const V3EncoderWorkCounts vouch_counts = v3_encoder_work_counts();

        EXPECT_EQ(tref.segment, vref.segment);
        EXPECT_EQ(tref.index, vref.index);
        EXPECT_EQ(vouch_counts.json_deep_copies, 0u);
        EXPECT_EQ(vouch_counts.member_lookups, 0u);
        EXPECT_EQ(text_counts.json_deep_copies, 0u);
        EXPECT_EQ(text_counts.member_lookups, 0u);
        EXPECT_EQ(vouched_enc.finish(), text_enc.finish());
        EXPECT_EQ(vouched_enc.peers(0), text_enc.peers(0));
        EXPECT_TRUE(same_visible_entries(text_enc.visible_run(0)->entries(), vouched_enc.visible_run(0)->entries()));
    }
}

TEST(RecordV3Vouched, VouchedPublicationBeyondDepthLimitRefusesWithBadRecordText) {
    const auto seed_pub = first_pub("run-deep-limit", solo_budget(), 10);
    const auto run_router = [](record_v3::StreamKind kind) -> std::optional<std::size_t> {
        return kind == record_v3::StreamKind::Run ? std::optional<std::size_t>(0u) : std::nullopt;
    };

    // A later publication whose event nests at the deepest levels the event's own text takes. The publication writer
    // refuses its text with the typed depth limit, before any layout; the layout's own refusal of such a text
    // (BadRecordText, the encoder unchanged, no deep copy or strict-tree pass on the vouched path) stays pinned below by
    // handing the record layout the assembled text directly, at each level that takes a text.
    for (const int n : {252, 253}) {
        SCOPED_TRACE("nesting n=" + std::to_string(n));
        const auto deep_event = make_event("run-deep-limit", 2, ProgramEventKind::Emit,
                                           ProgramEmitEvent{"emit-op", nested_null(n)}, 20, 1);
        ASSERT_NO_THROW((void)ProgramEvent::parse(deep_event.serialize_canonical()));

        auto deep_pub = with_run_data(next_pub(seed_pub, 20),
                                      [](ProgramRunRecordData& d) { d.event_sequence = 2; });
        deep_pub.events = {deep_event};
        expect_writer_refuses_depth(deep_pub);

        const auto shallow_event = make_event("run-deep-limit", 2, ProgramEventKind::Emit,
                                              ProgramEmitEvent{"emit-op", json(nullptr)}, 20, 1);
        auto shallow_pub = with_run_data(next_pub(seed_pub, 20),
                                         [](ProgramRunRecordData& d) { d.event_sequence = 2; });
        shallow_pub.events                        = {shallow_event};
        const record_v3::VouchedText vouched_deep = record_v3::VouchedTextTestAccess::mint(
            assembled_text_with_event(shallow_pub, shallow_event, deep_event), deep_pub.journal_record.id);

        // Direct single-record encoding with CBOR max_depth above 256 isolates the JSON root depth limit.
        {
            record_v3::TransactionEncoder text_enc(record_v3::RecordLimits{300});
            record_v3::TransactionEncoder vouched_enc(record_v3::RecordLimits{300});
            (void)text_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
            (void)vouched_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
            const EncoderSnapshot text_before  = snapshot_encoder(text_enc);
            const EncoderSnapshot vouch_before = snapshot_encoder(vouched_enc);

            std::optional<record_v3::RecordV3ErrorCode> text_code;
            reset_v3_work_counts();
            try {
                (void)text_enc.add_record(0, vouched_deep.text());
                ADD_FAILURE() << "expected text add_record BadRecordText refusal";
            } catch (const record_v3::RecordV3Error& err) {
                text_code = err.code();
            }

            std::optional<record_v3::RecordV3ErrorCode> vouch_code;
            reset_v3_work_counts();
            try {
                (void)vouched_enc.add_record(0, vouched_deep);
                ADD_FAILURE() << "expected vouched add_record BadRecordText refusal";
            } catch (const record_v3::RecordV3Error& err) {
                vouch_code = err.code();
            }
            const V3EncoderWorkCounts vouch_counts = v3_encoder_work_counts();

            EXPECT_EQ(text_code, std::optional<record_v3::RecordV3ErrorCode>(record_v3::RecordV3ErrorCode::BadRecordText));
            EXPECT_EQ(vouch_code, std::optional<record_v3::RecordV3ErrorCode>(record_v3::RecordV3ErrorCode::BadRecordText));
            EXPECT_EQ(vouch_counts.json_deep_copies, 0u);
            EXPECT_LE(vouch_counts.strict_tree_validations, 1u);
            EXPECT_EQ(vouch_counts.strict_tree_validations, 0u);
            EXPECT_EQ(vouch_counts.member_lookups, 0u);
            expect_same_encoder_snapshot(snapshot_encoder(text_enc), text_before);
            expect_same_encoder_snapshot(snapshot_encoder(vouched_enc), vouch_before);
        }

        // Subtree encoding with CBOR max_depth above 256 verifies root depth refusal before embedded traversal.
        {
            record_v3::TransactionEncoder text_enc(record_v3::RecordLimits{300});
            record_v3::TransactionEncoder vouched_enc(record_v3::RecordLimits{300});
            (void)text_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
            (void)vouched_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
            const EncoderSnapshot text_before  = snapshot_encoder(text_enc);
            const EncoderSnapshot vouch_before = snapshot_encoder(vouched_enc);

            std::optional<record_v3::RecordV3ErrorCode> text_code;
            reset_v3_work_counts();
            try {
                (void)text_enc.add_record_tree(0, vouched_deep.text(), run_router);
                ADD_FAILURE() << "expected text add_record_tree BadRecordText refusal";
            } catch (const record_v3::RecordV3Error& err) {
                text_code = err.code();
            }

            std::optional<record_v3::RecordV3ErrorCode> vouch_code;
            reset_v3_work_counts();
            try {
                (void)vouched_enc.add_record_tree(0, vouched_deep, run_router);
                ADD_FAILURE() << "expected vouched add_record_tree BadRecordText refusal";
            } catch (const record_v3::RecordV3Error& err) {
                vouch_code = err.code();
            }
            const V3EncoderWorkCounts vouch_counts = v3_encoder_work_counts();

            EXPECT_EQ(text_code, std::optional<record_v3::RecordV3ErrorCode>(record_v3::RecordV3ErrorCode::BadRecordText));
            EXPECT_EQ(vouch_code, std::optional<record_v3::RecordV3ErrorCode>(record_v3::RecordV3ErrorCode::BadRecordText));
            EXPECT_EQ(vouch_counts.json_deep_copies, 0u);
            EXPECT_LE(vouch_counts.strict_tree_validations, 1u);
            EXPECT_EQ(vouch_counts.strict_tree_validations, 0u);
            EXPECT_EQ(vouch_counts.member_lookups, 0u);
            expect_same_encoder_snapshot(snapshot_encoder(text_enc), text_before);
            expect_same_encoder_snapshot(snapshot_encoder(vouched_enc), vouch_before);
        }

        // Codec publication planning refuses an over-deep assembled publication text with BadRecordText on both paths,
        // and the layout and its kept scopes stay as they were. The typed side refuses this publication before planning,
        // so the plan is the one validation makes for the same publication without the deep value (an emitted value
        // changes no lineage or relation part of a plan), and the text is the assembled one.
        {
            MemoryV3Storage vouched_v3 = make_storage(kFixtureKeptScopes, true);
            MemoryV3Storage text_v3    = make_storage(kFixtureKeptScopes, false);
            (void)plan_and_commit_publication(vouched_v3, seed_pub, "");
            (void)plan_and_commit_publication(text_v3, seed_pub, "");

            const std::string v_layout_before = vouched_v3.layout().describe();
            const std::string v_kept_before   = kept_snapshot_text(vouched_v3);
            const std::string t_layout_before = text_v3.layout().describe();
            const std::string t_kept_before   = kept_snapshot_text(text_v3);

            const auto v_prep = validate_publication_for_v3(vouched_v3, shallow_pub, seed_pub.journal_record.id);
            const transition::TransitionRequest v_req{kOwner,
                                                      seed_pub.journal_record.id,
                                                      deep_pub.run_record.continuation().fence,
                                                      deep_pub,
                                                      vouched_deep.text(),
                                                      nullptr,
                                                      nullptr,
                                                      nullptr,
                                                      nullptr,
                                                      true,
                                                      &vouched_deep};
            const PublicationWrite v_write{v_req, v_prep.plan, v_prep.parent_before, v_prep.own_before};

            const auto t_prep = validate_publication_for_v3(text_v3, shallow_pub, seed_pub.journal_record.id);
            const transition::TransitionRequest t_req{kOwner,
                                                      seed_pub.journal_record.id,
                                                      deep_pub.run_record.continuation().fence,
                                                      deep_pub,
                                                      vouched_deep.text(),
                                                      nullptr,
                                                      nullptr,
                                                      nullptr,
                                                      nullptr,
                                                      true};
            const PublicationWrite t_write{t_req, t_prep.plan, t_prep.parent_before, t_prep.own_before};

            std::optional<record_v3::RecordV3ErrorCode> t_code;
            {
                Stage stage = text_v3.layout().begin_stage();
                try {
                    (void)text_v3.codec().plan_publication(stage, text_v3.layout(), t_write);
                    ADD_FAILURE() << "expected text plan_publication BadRecordText refusal";
                } catch (const record_v3::RecordV3Error& err) {
                    t_code = err.code();
                }
            }

            std::optional<record_v3::RecordV3ErrorCode> v_code;
            V3EncoderWorkCounts                         v_counts{};
            {
                Stage stage = vouched_v3.layout().begin_stage();
                reset_v3_work_counts();
                try {
                    (void)vouched_v3.codec().plan_publication(stage, vouched_v3.layout(), v_write);
                    ADD_FAILURE() << "expected vouched plan_publication BadRecordText refusal";
                } catch (const record_v3::RecordV3Error& err) {
                    v_code = err.code();
                }
                v_counts = v3_encoder_work_counts();
            }

            EXPECT_EQ(t_code, std::optional<record_v3::RecordV3ErrorCode>(record_v3::RecordV3ErrorCode::BadRecordText));
            EXPECT_EQ(v_code, std::optional<record_v3::RecordV3ErrorCode>(record_v3::RecordV3ErrorCode::BadRecordText));
            EXPECT_EQ(v_counts.json_deep_copies, 0u);
            EXPECT_LE(v_counts.strict_tree_validations, 1u);
            EXPECT_EQ(v_counts.strict_tree_validations, 0u);
            EXPECT_EQ(v_counts.member_lookups, 0u);
            EXPECT_EQ(vouched_v3.layout().describe(), v_layout_before);
            EXPECT_EQ(kept_snapshot_text(vouched_v3), v_kept_before);
            EXPECT_EQ(text_v3.layout().describe(), t_layout_before);
            EXPECT_EQ(kept_snapshot_text(text_v3), t_kept_before);
        }
    }
}

TEST(RecordV3Vouched, CanonicalVouchedSpanSlicingSkipsEmbeddedReCanonicalisationAndTakeEntriesMovesTuples) {
    const auto child_req = child_record("kid-span-slice", leaf_grant(), "par-span-slice", 1,
                                        ProgramChildState::Dispatched);
    auto spawn_pub = with_run_data(first_pub("kid-span-slice", leaf_grant(), 20, "par-span-slice", 1),
                                   [](ProgramRunRecordData& d) { d.event_sequence = 2; });
    spawn_pub.child_relations        = ProgramChildRelationPart{};
    spawn_pub.child_relations->spawn = ProgramChildRelationSpawn{"par-span-slice", 1, child_req};
    spawn_pub.events = {
        make_event("kid-span-slice", 1, ProgramEventKind::Started, ProgramStartedEvent{leaf_grant()}, 20, 1),
        make_event("kid-span-slice", 2, ProgramEventKind::Emit,
                   ProgramEmitEvent{"op\"escaped", json{{"nested\\key", "value\"with}braces]"}, {"arr", json::array({1, 2, 3})}}},
                   21, 1),
    };
    auto completed_child = child_record("kid-done", leaf_grant(), "par-span-slice", 1, ProgramChildState::Completed);
    completed_child.terminal_result =
        record_v3_cases::relation_child_result("kid-done", ProgramTerminalStatus::Completed);
    const auto completed_rel =
        ProgramChildRelation::create(ProgramChildRelationData{kOwner, "par-span-slice", 0, completed_child, 1});

    const record_v3::VouchedText vouched_pub = record_v3::vouch_publication(spawn_pub);
    ASSERT_TRUE(vouched_pub.has_canonical_slices());
    const record_v3::VouchedText vouched_rel = record_v3::vouch_child_relation(completed_rel);
    ASSERT_TRUE(vouched_rel.has_canonical_slices());

    const record_v3::SegmentRouter router = [](record_v3::StreamKind kind) -> std::optional<std::size_t> {
        switch (kind) {
            case record_v3::StreamKind::Run:
                return 0u;
            case record_v3::StreamKind::Relation:
                return 1u;
            case record_v3::StreamKind::Lineage:
            case record_v3::StreamKind::CoreThread:
                return std::nullopt;
        }
        return std::nullopt;
    };

    record_v3::TransactionEncoder text_enc(record_v3::RecordLimits{256});
    record_v3::TransactionEncoder vouched_enc(record_v3::RecordLimits{256});
    (void)text_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
    (void)text_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Relation, 1, {}, {}});
    (void)vouched_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
    (void)vouched_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Relation, 1, {}, {}});

    reset_v3_work_counts();
    (void)text_enc.add_record_tree(0, vouched_pub.text(), router);
    (void)text_enc.add_record_tree(1, vouched_rel.text(), router);
    const V3WorkCounts        text_work       = v3_work_counts();
    const V3EncoderWorkCounts text_enc_counts = v3_encoder_work_counts();
    (void)text_enc_counts;

    reset_v3_work_counts();
    (void)vouched_enc.add_record_tree(0, vouched_pub, router);
    (void)vouched_enc.add_record_tree(1, vouched_rel, router);
    const V3WorkCounts        vouched_work       = v3_work_counts();
    const V3EncoderWorkCounts vouched_enc_counts = v3_encoder_work_counts();

    EXPECT_GT(text_work.canonicalisations, 0u);
    EXPECT_EQ(vouched_work.canonicalisations, 0u);
    EXPECT_EQ(vouched_enc_counts.json_deep_copies, 0u);
    EXPECT_EQ(vouched_enc_counts.strict_tree_validations, 0u);

    const auto expected_entries = text_enc.finish();
    const auto text_visible0    = text_enc.visible_run(0);
    const auto text_visible1    = text_enc.visible_run(1);

    const auto moved_entries = vouched_enc.take_entries();
    EXPECT_EQ(moved_entries, expected_entries);
    EXPECT_TRUE(same_visible_entries(vouched_enc.visible_run(0)->entries(), text_visible0->entries()));
    EXPECT_TRUE(same_visible_entries(vouched_enc.visible_run(1)->entries(), text_visible1->entries()));
    EXPECT_EQ(vouched_enc.peers(0), text_enc.peers(0));

    EXPECT_THROW((void)vouched_enc.finish(), record_v3::RecordV3Error);
    EXPECT_THROW((void)vouched_enc.take_entries(), record_v3::RecordV3Error);
    EXPECT_THROW((void)vouched_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 2, {}, {}}),
                 record_v3::RecordV3Error);
    EXPECT_THROW((void)vouched_enc.add_record(0, vouched_pub), record_v3::RecordV3Error);
    EXPECT_THROW((void)vouched_enc.add_record_tree(0, vouched_pub, router), record_v3::RecordV3Error);

    // Minted non-canonical text still falls back to canonicalizing embedded objects safely.
    const std::string non_canonical_rel = json::parse(completed_rel.serialize_canonical()).dump(2);
    const record_v3::VouchedText minted = record_v3::VouchedTextTestAccess::mint(non_canonical_rel);
    EXPECT_FALSE(minted.has_canonical_slices());

    record_v3::TransactionEncoder fallback_enc(record_v3::RecordLimits{256});
    record_v3::TransactionEncoder canonical_enc(record_v3::RecordLimits{256});
    (void)fallback_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
    (void)fallback_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Relation, 1, {}, {}});
    (void)canonical_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Run, 1, {}, {}});
    (void)canonical_enc.add_segment(record_v3::StreamScope{record_v3::StreamKind::Relation, 1, {}, {}});
    (void)fallback_enc.add_record_tree(1, minted, router);
    (void)canonical_enc.add_record_tree(1, vouched_rel, router);
    EXPECT_EQ(fallback_enc.finish(), canonical_enc.finish());
}

}  // namespace
}  // namespace neograph::program::detail::memory_v3

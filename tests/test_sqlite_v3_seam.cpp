#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_schema.h"
#include "record_v3_typed.h"
#include "transition_validator.h"
#include "fixtures/record_v3_cases.h"

#include <neograph/program/child_relation.h>
#include <neograph/program/fork.h>
#include <neograph/program/journal.h>
#include <neograph/program/lineage.h>
#include <neograph/program/transition_store.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neograph::program::detail::memory_v3 {
namespace {

using record_v3::SegmentHeader;
using record_v3::SegmentKey;
using record_v3::SegmentSource;
using record_v3::StoredSegment;
using record_v3::StreamHead;
using record_v3::StreamKind;
using record_v3::TransactionPeer;

Segment make_segment(std::uint64_t profile_id, std::uint64_t index_in_frame, std::string body) {
    Segment out;
    out.header = record_v3::encode_segment_header(SegmentHeader{profile_id, index_in_frame, 1, body.size()});
    out.body   = std::move(body);
    return out;
}

std::string digest32(char tag) {
    return std::string(32, tag);
}

class RecordingCommitAction final : public CommitAction {
public:
    RecordingCommitAction(std::atomic<int>& count) noexcept : count_(count) {}
    void run() const noexcept override { count_.fetch_add(1, std::memory_order_relaxed); }

private:
    std::atomic<int>& count_;
};

TEST(SqliteV3Seam, LayoutAdapterAnswersIdenticallyToMemoryLayoutOnPopulatedAndAbsentState) {
    MemoryV3Layout layout(LayoutOptions{4});

    std::uint64_t owner_a = 0;
    std::uint64_t owner_b = 0;
    std::uint64_t parent_run = 0;
    std::uint64_t child_run = 0;
    std::uint64_t child_physical_run = 0;
    std::uint64_t lineage = 0;
    RelationSubject parent_subject{};
    RelationSubject physical_subject{};

    {
        Stage s = layout.begin_stage();
        owner_a = s.owner_ordinal("owner-a");
        owner_b = s.owner_ordinal("owner-b");
        parent_run = s.run_ordinal(owner_a, "parent-run");
        child_run = s.run_ordinal(owner_a, "child-run");
        child_physical_run = s.run_ordinal(owner_a, "child-run-phys-2");
        lineage = s.lineage_ordinal(owner_a, "lin-1");
        parent_subject = s.relation_subject(owner_a, "parent-run", std::nullopt);
        physical_subject = s.relation_subject(owner_a, "child-run-phys-2", std::string_view("child-run"));

        s.set_run_lineage(parent_run, lineage);

        s.append_segment(SegmentKey{StreamKind::Lineage, lineage, 1},
                         make_segment(0, 0, "lin-seg-1"),
                         SegmentColumns{std::nullopt, std::uint64_t{7}, {}});
        s.append_segment(SegmentKey{StreamKind::Run, parent_run, 1},
                         make_segment(0, 0, "run-seg-1"),
                         SegmentColumns{std::nullopt, std::nullopt, {TransactionPeer{StreamKind::Lineage, lineage, 1}}});
        s.append_segment(SegmentKey{StreamKind::Relation, parent_subject.ordinal, 1},
                         make_segment(0, 0, "rel-seg-1"),
                         SegmentColumns{child_run, std::nullopt, {TransactionPeer{StreamKind::Run, parent_run, 1}}});

        s.add_effect_id(owner_a, parent_run, digest32('e'), 1);
        s.add_capsule(owner_a, parent_run, digest32('c'), 1);
        s.add_synthesis_head(owner_a, parent_run, digest32('s'), 1);
        s.add_generation(owner_a, lineage, 7, GenerationLocator{1, parent_run, 1});
        s.add_child(owner_a, parent_subject, child_run, 1);

        s.move_lineage_ref(lineage, std::nullopt, LineageRef{1, "lin-head-1", false});
        s.move_run_ref(parent_run, std::nullopt,
                       RunRef{1, 3, "run-head-1", std::string("lease-1"), 1, 1, false});
        s.move_relation_ref(parent_subject, std::nullopt, RelationRef{1, "rel-head-1", false});

        ASSERT_TRUE(s.check().ok());
        ASSERT_TRUE(s.commit());
    }

    // Add a second relation segment updating the child index and a second child run.
    std::uint64_t second_child_run = 0;
    {
        Stage s = layout.begin_stage();
        second_child_run = s.run_ordinal(owner_a, "child-run-2");
        s.append_segment(SegmentKey{StreamKind::Relation, parent_subject.ordinal, 2},
                         make_segment(0, 1, "rel-seg-2"),
                         SegmentColumns{second_child_run, std::nullopt, {}});
        s.add_child(owner_a, parent_subject, second_child_run, 2);
        s.move_relation_ref(parent_subject, RefTuple{1, std::nullopt, "rel-head-1"},
                            RelationRef{2, "rel-head-2", false});
        ASSERT_TRUE(s.check().ok());
        ASSERT_TRUE(s.commit());
    }

    const MemoryV3LayoutAdapter adapter(layout);

    EXPECT_NE(layout.serial(), 0u);
    EXPECT_EQ(adapter.serial(), layout.serial());

    // Ordinals (present & absent)
    EXPECT_EQ(adapter.find_owner("owner-a"), layout.find_owner("owner-a"));
    EXPECT_EQ(adapter.find_owner("owner-b"), layout.find_owner("owner-b"));
    EXPECT_EQ(adapter.find_owner("missing-owner"), layout.find_owner("missing-owner"));

    EXPECT_EQ(adapter.find_run(owner_a, "parent-run"), layout.find_run(owner_a, "parent-run"));
    EXPECT_EQ(adapter.find_run(owner_b, "parent-run"), layout.find_run(owner_b, "parent-run"));
    EXPECT_EQ(adapter.find_run(owner_a, "missing-run"), layout.find_run(owner_a, "missing-run"));

    EXPECT_EQ(adapter.find_lineage(owner_a, "lin-1"), layout.find_lineage(owner_a, "lin-1"));
    EXPECT_EQ(adapter.find_lineage(owner_b, "lin-1"), layout.find_lineage(owner_b, "lin-1"));
    EXPECT_EQ(adapter.find_lineage(owner_a, "missing-lin"), layout.find_lineage(owner_a, "missing-lin"));

    EXPECT_EQ(adapter.run_owner(parent_run), layout.run_owner(parent_run));
    EXPECT_EQ(adapter.run_owner(child_physical_run), layout.run_owner(child_physical_run));
    EXPECT_EQ(adapter.run_owner(99999), layout.run_owner(99999));

    EXPECT_EQ(adapter.lineage_owner(lineage), layout.lineage_owner(lineage));
    EXPECT_EQ(adapter.lineage_owner(99999), layout.lineage_owner(99999));

    EXPECT_EQ(adapter.run_lineage(parent_run), layout.run_lineage(parent_run));
    EXPECT_EQ(adapter.run_lineage(child_run), layout.run_lineage(child_run));
    EXPECT_EQ(adapter.run_lineage(99999), layout.run_lineage(99999));

    EXPECT_EQ(adapter.next_ordinal(OrdinalSpace::Owner), layout.next_ordinal(OrdinalSpace::Owner));
    EXPECT_EQ(adapter.next_ordinal(OrdinalSpace::Run), layout.next_ordinal(OrdinalSpace::Run));
    EXPECT_EQ(adapter.next_ordinal(OrdinalSpace::Lineage), layout.next_ordinal(OrdinalSpace::Lineage));

    // Refs (present & absent)
    EXPECT_EQ(adapter.run_ref(parent_run), layout.run_ref(parent_run));
    EXPECT_EQ(adapter.run_ref(child_run), layout.run_ref(child_run));
    EXPECT_EQ(adapter.relation_ref(parent_subject), layout.relation_ref(parent_subject));
    EXPECT_EQ(adapter.relation_ref(physical_subject), layout.relation_ref(physical_subject));
    EXPECT_EQ(adapter.lineage_ref(lineage), layout.lineage_ref(lineage));
    EXPECT_EQ(adapter.lineage_ref(99999), layout.lineage_ref(99999));

    // Indexes (present & absent)
    EXPECT_EQ(adapter.effect_id_segment(owner_a, parent_run, digest32('e')),
              layout.effect_id_segment(owner_a, parent_run, digest32('e')));
    EXPECT_EQ(adapter.effect_id_segment(owner_a, parent_run, digest32('z')),
              layout.effect_id_segment(owner_a, parent_run, digest32('z')));

    EXPECT_EQ(adapter.capsule_segment(owner_a, parent_run, digest32('c')),
              layout.capsule_segment(owner_a, parent_run, digest32('c')));
    EXPECT_EQ(adapter.capsule_segment(owner_a, parent_run, digest32('z')),
              layout.capsule_segment(owner_a, parent_run, digest32('z')));

    EXPECT_EQ(adapter.synthesis_head_segment(owner_a, parent_run, digest32('s')),
              layout.synthesis_head_segment(owner_a, parent_run, digest32('s')));
    EXPECT_EQ(adapter.synthesis_head_segment(owner_a, parent_run, digest32('z')),
              layout.synthesis_head_segment(owner_a, parent_run, digest32('z')));

    EXPECT_EQ(adapter.generation(owner_a, lineage, 7), layout.generation(owner_a, lineage, 7));
    EXPECT_EQ(adapter.generation(owner_a, lineage, 8), layout.generation(owner_a, lineage, 8));

    EXPECT_EQ(adapter.child_segment(owner_a, parent_subject, child_run),
              layout.child_segment(owner_a, parent_subject, child_run));
    EXPECT_EQ(adapter.child_segment(owner_a, parent_subject, 99999),
              layout.child_segment(owner_a, parent_subject, 99999));

    EXPECT_EQ(adapter.has_child_row(owner_a, parent_subject, child_run, 1),
              layout.has_child_row(owner_a, parent_subject, child_run, 1));
    EXPECT_EQ(adapter.has_child_row(owner_a, parent_subject, child_run, 2),
              layout.has_child_row(owner_a, parent_subject, child_run, 2));

    EXPECT_EQ(adapter.children_of(owner_a, parent_subject), layout.children_of(owner_a, parent_subject));
    EXPECT_EQ(adapter.children_of(owner_b, parent_subject), layout.children_of(owner_b, parent_subject));

    // Streams and segment columns
    const auto lin_cols = adapter.segment_columns(SegmentKey{StreamKind::Lineage, lineage, 1});
    ASSERT_TRUE(lin_cols.has_value());
    EXPECT_EQ(*lin_cols, (StoredSegmentColumns{std::nullopt, std::uint64_t{7}}));
    const auto rel_cols = adapter.segment_columns(SegmentKey{StreamKind::Relation, parent_subject.ordinal, 1});
    ASSERT_TRUE(rel_cols.has_value());
    EXPECT_EQ(*rel_cols, (StoredSegmentColumns{child_run, std::nullopt}));
    EXPECT_EQ(adapter.segment_columns(SegmentKey{StreamKind::Run, parent_run, 99}), std::nullopt);
    EXPECT_THROW((void)adapter.segment_columns(SegmentKey{StreamKind::CoreThread, 1, 1}), std::invalid_argument);

    EXPECT_EQ(adapter.head_sequence(StreamKind::Run, parent_run), layout.head_sequence(StreamKind::Run, parent_run));
    EXPECT_EQ(adapter.head_sequence(StreamKind::Run, child_run), layout.head_sequence(StreamKind::Run, child_run));
    EXPECT_EQ(adapter.head_sequence(StreamKind::Relation, parent_subject.ordinal),
              layout.head_sequence(StreamKind::Relation, parent_subject.ordinal));
    EXPECT_THROW((void)adapter.head_sequence(StreamKind::CoreThread, 1), std::invalid_argument);

    const auto check_head_eq = [](const std::optional<StreamHead>& a, const std::optional<StreamHead>& b) {
        ASSERT_EQ(a.has_value(), b.has_value());
        if (a && b) {
            EXPECT_EQ(a->sequence, b->sequence);
            EXPECT_EQ(a->header.profile_id, b->header.profile_id);
            EXPECT_EQ(a->header.index_in_frame, b->header.index_in_frame);
            EXPECT_EQ(a->header.entry_count, b->header.entry_count);
        }
    };
    check_head_eq(adapter.head(StreamKind::Run, parent_run), layout.head(StreamKind::Run, parent_run));
    check_head_eq(adapter.head(StreamKind::Relation, parent_subject.ordinal),
                  layout.head(StreamKind::Relation, parent_subject.ordinal));
    check_head_eq(adapter.head(StreamKind::Lineage, 99999), layout.head(StreamKind::Lineage, 99999));

    // Write snapshot source comparison
    const std::vector<StreamId> captured_ids{
        StreamId{StreamKind::Run, parent_run},
        StreamId{StreamKind::Relation, parent_subject.ordinal},
    };
    StreamSnapshotSource direct_write = layout.capture(captured_ids);
    std::unique_ptr<SegmentSource> adapted_write = adapter.open_write_source(captured_ids);
    ASSERT_NE(adapted_write, nullptr);

    const std::vector<SegmentKey> write_keys{
        SegmentKey{StreamKind::Run, parent_run, 1},
        SegmentKey{StreamKind::Relation, parent_subject.ordinal, 2},
        SegmentKey{StreamKind::Relation, parent_subject.ordinal, 9},
    };
    const auto direct_write_res = direct_write.fetch(write_keys);
    const auto adapted_write_res = adapted_write->fetch(write_keys);
    ASSERT_EQ(adapted_write_res.size(), direct_write_res.size());
    for (std::size_t i = 0; i < direct_write_res.size(); ++i) {
        ASSERT_EQ(adapted_write_res[i].has_value(), direct_write_res[i].has_value());
        if (direct_write_res[i]) {
            EXPECT_EQ(adapted_write_res[i]->key, direct_write_res[i]->key);
            EXPECT_EQ(adapted_write_res[i]->segment, direct_write_res[i]->segment);
            EXPECT_EQ(adapted_write_res[i]->peers, direct_write_res[i]->peers);
        }
    }
    const std::vector<SegmentKey> uncaptured_key{SegmentKey{StreamKind::Lineage, lineage, 1}};
    try {
        (void)adapted_write->fetch(uncaptured_key);
        FAIL() << "expected SnapshotSourceError for uncaptured stream";
    } catch (const SnapshotSourceError& err) {
        EXPECT_EQ(err.reason(), SnapshotErrorReason::UncapturedStream);
    }

    // Point-read snapshot source comparison (including peer capture)
    const SegmentKey point_target{StreamKind::Relation, parent_subject.ordinal, 1};
    StreamSnapshotSource direct_point = layout.capture_point_read(point_target);
    std::unique_ptr<SegmentSource> adapted_point = adapter.open_point_read_source(point_target);
    ASSERT_NE(adapted_point, nullptr);
    const std::vector<SegmentKey> point_keys{
        point_target,
        SegmentKey{StreamKind::Run, parent_run, 1},
        SegmentKey{StreamKind::Relation, parent_subject.ordinal, 99},
    };
    const auto direct_point_res = direct_point.fetch(point_keys);
    const auto adapted_point_res = adapted_point->fetch(point_keys);
    ASSERT_EQ(adapted_point_res.size(), direct_point_res.size());
    for (std::size_t i = 0; i < direct_point_res.size(); ++i) {
        ASSERT_EQ(adapted_point_res[i].has_value(), direct_point_res[i].has_value());
        if (direct_point_res[i]) {
            EXPECT_EQ(adapted_point_res[i]->key, direct_point_res[i]->key);
            EXPECT_EQ(adapted_point_res[i]->segment.body, direct_point_res[i]->segment.body);
            EXPECT_EQ(adapted_point_res[i]->peers, direct_point_res[i]->peers);
        }
    }
}

TEST(SqliteV3Seam, StageAdapterMatchesDirectStageIncludingExpectRefsLayoutSerialAndAfterCommit) {
    MemoryV3Layout direct_layout(LayoutOptions{4});
    MemoryV3Layout adapted_layout(LayoutOptions{4});

    std::atomic<int> direct_commit_calls{0};
    std::atomic<int> adapted_commit_calls{0};

    {
        Stage direct_stage = direct_layout.begin_stage();
        Stage raw_adapted_stage = adapted_layout.begin_stage();
        MemoryV3StageAdapter adapted_stage(raw_adapted_stage);

        EXPECT_EQ(direct_stage.layout_serial(), direct_layout.serial());
        EXPECT_EQ(adapted_stage.layout_serial(), adapted_layout.serial());

        auto script_writes = [](auto& st, const Segment& run_seg, const Segment& lin_seg, const Segment& rel_seg,
                                std::atomic<int>& counter) {
            const auto owner = st.owner_ordinal("owner-1");
            const auto parent_run = st.run_ordinal(owner, "run-parent");
            const auto child_run = st.run_ordinal(owner, "run-child");
            const auto lin = st.lineage_ordinal(owner, "lin-1");
            const auto rel_sub = st.relation_subject(owner, "run-parent", std::nullopt);
            const auto rel_phys = st.relation_subject(owner, "run-child-phys", std::string_view("run-child"));

            st.set_run_lineage(parent_run, lin);

            st.append_segment(SegmentKey{StreamKind::Lineage, lin, 1}, lin_seg,
                              SegmentColumns{std::nullopt, std::uint64_t{1}, {}});
            st.append_segment(SegmentKey{StreamKind::Run, parent_run, 1}, run_seg,
                              SegmentColumns{std::nullopt, std::nullopt, {TransactionPeer{StreamKind::Lineage, lin, 1}}});
            st.append_segment(SegmentKey{StreamKind::Relation, rel_sub.ordinal, 1}, rel_seg,
                              SegmentColumns{child_run, std::nullopt, {TransactionPeer{StreamKind::Run, parent_run, 1}}});

            st.add_effect_id(owner, parent_run, digest32('1'), 1);
            st.add_capsule(owner, parent_run, digest32('2'), 1);
            st.add_synthesis_head(owner, parent_run, digest32('3'), 1);
            st.add_generation(owner, lin, 1, GenerationLocator{1, parent_run, 1});
            st.add_child(owner, rel_sub, child_run, 1);

            st.move_lineage_ref(lin, std::nullopt, LineageRef{1, "l1", false});
            st.move_run_ref(parent_run, std::nullopt, RunRef{1, 1, "r1", std::nullopt, std::nullopt, 1, false});
            st.move_relation_ref(rel_sub, std::nullopt, RelationRef{1, "rel1", false});

            // Read expectations matching current absent/unchanged refs
            st.expect_run_ref(child_run, std::nullopt);
            st.expect_relation_ref(rel_phys, std::nullopt);
            st.expect_lineage_ref(lin, std::nullopt);

            st.after_commit(std::make_shared<RecordingCommitAction>(counter));
            return std::tuple{owner, parent_run, child_run, lin, rel_sub, rel_phys};
        };

        const Segment s_run = make_segment(0, 0, "run-body");
        const Segment s_lin = make_segment(0, 0, "lin-body");
        const Segment s_rel = make_segment(0, 0, "rel-body");

        const auto d_ids = script_writes(direct_stage, s_run, s_lin, s_rel, direct_commit_calls);
        const auto a_ids = script_writes(adapted_stage, s_run, s_lin, s_rel, adapted_commit_calls);
        EXPECT_EQ(a_ids, d_ids);

        const StageVerdict d_verdict = direct_stage.check();
        const StageVerdict a_verdict = raw_adapted_stage.check();
        EXPECT_TRUE(d_verdict.ok()) << d_verdict.detail;
        EXPECT_TRUE(a_verdict.ok()) << a_verdict.detail;

        EXPECT_TRUE(direct_stage.commit());
        EXPECT_TRUE(raw_adapted_stage.commit());
        EXPECT_EQ(direct_commit_calls.load(), 1);
        EXPECT_EQ(adapted_commit_calls.load(), 1);
        EXPECT_EQ(adapted_layout.describe(), direct_layout.describe());
    }

    // Read-ref mismatch through the adapter: expect_run_ref, expect_relation_ref, expect_lineage_ref.
    {
        Stage raw_stage = adapted_layout.begin_stage();
        MemoryV3StageAdapter stage(raw_stage);
        const auto owner = *adapted_layout.find_owner("owner-1");
        const auto parent_run = *adapted_layout.find_run(owner, "run-parent");
        const auto lin = *adapted_layout.find_lineage(owner, "lin-1");

        stage.expect_run_ref(parent_run, RefTuple{1, 99, "r1"});
        stage.expect_relation_ref(RelationSubject{parent_run}, RefTuple{2, std::nullopt, "rel1"});
        stage.expect_lineage_ref(lin, RefTuple{1, std::nullopt, "wrong-head"});
        stage.after_commit(std::make_shared<RecordingCommitAction>(adapted_commit_calls));

        const StageVerdict verdict = raw_stage.check();
        EXPECT_EQ(verdict.kind, VerdictKind::RefMismatch);
        EXPECT_EQ(verdict.refs.size(), 3u);
        EXPECT_FALSE(raw_stage.commit());
        EXPECT_EQ(adapted_commit_calls.load(), 1);
    }
}

constexpr const char* kSeamOwner = "owner-seam";

std::string seam_digest(char c) { return "sha256:" + std::string(64, c); }

RunBudget seam_parent_budget() { return {100000, 1000, 1000, 4, 100, 100, 4, 3, 8}; }
RunBudget seam_leaf_grant() { return {100, 10, 10, 1, 5, 5, 0, 0, 0}; }

ProgramEvent seam_make_event(const std::string& run_id, std::uint64_t sequence, ProgramEventKind kind,
                             ProgramEventPayload payload, std::int64_t time) {
    ProgramEvent value;
    value.sequence           = sequence;
    value.timestamp_ms       = time;
    value.run_id             = run_id;
    value.program_version_id = seam_digest('1');
    value.bundle_id          = seam_digest('2');
    value.operation_id       = "root";
    value.core_generation_id = seam_digest('4');
    value.core_run_id        = program_root_core_thread_id(run_id, seam_digest('4'));
    value.trace_id           = "trace-" + run_id;
    value.kind               = kind;
    value.payload            = std::move(payload);
    value.attempt            = 1;
    return ProgramEvent::create(std::move(value));
}

ProgramRunRecordData seam_copy_run_data(const ProgramRunRecord& run) {
    ProgramRunRecordData data;
    data.owner_scope                      = run.owner_scope();
    data.run_id                           = run.run_id();
    data.program_version_id               = run.program_version_id();
    data.bundle_id                        = run.bundle_id();
    data.binding_fingerprint              = run.binding_fingerprint();
    data.invocation                       = run.invocation();
    if (run.logical_run_id() != run.run_id()) data.logical_run_id = run.logical_run_id();
    data.child_depth                      = run.child_depth();
    data.continuation                     = run.continuation();
    data.remaining_budget                 = run.remaining_budget();
    data.exact_checkpoint                 = run.exact_checkpoint();
    data.exact_checkpoint_content_id      = run.exact_checkpoint_content_id();
    data.attempt_resume                   = run.attempt_resume();
    data.settled_branches                 = run.settled_branches();
    data.pending_input                    = run.pending_input();
    data.pending_effect                   = run.pending_effect();
    data.terminal_result                  = run.terminal_result();
    data.fork_receipt                     = run.fork_receipt();
    data.journal_head                     = run.journal_head();
    data.fork_source_run_id               = run.fork_source_run_id();
    data.fork_source_program_version_id   = run.fork_source_program_version_id();
    data.fork_source_checkpoint_id        = run.fork_source_checkpoint_id();
    data.recorded_binding_set_fingerprint = run.recorded_binding_set_fingerprint();
    data.event_sequence                   = run.event_sequence();
    data.effect_sequence                  = run.effect_sequence();
    data.created_at_ms                    = run.created_at_ms();
    data.updated_at_ms                    = run.updated_at_ms();
    return data;
}

ProgramTransitionPublication seam_first_pub(const std::string& run_id, const RunBudget& granted, std::int64_t time) {
    auto journal = ProgramJournalRecord::create(
        {{}, run_id, seam_digest('1'), seam_digest('2'), 1, {"root", ContinuationState::Running, 1}, granted, {}, std::nullopt, time});
    RunInvocation invocation;
    invocation.owner_scope        = kSeamOwner;
    invocation.agent_id           = "agent-a";
    invocation.program_version_id = seam_digest('1');
    invocation.run_id             = run_id;
    invocation.budget             = granted;
    invocation.input              = json{{"input", 1}};
    invocation.message_sequence   = 1;
    invocation.idempotency_key    = "idem-" + run_id;
    invocation.correlation_id     = "trace-" + run_id;

    ProgramRunRecordData data;
    data.owner_scope         = kSeamOwner;
    data.run_id              = run_id;
    data.program_version_id  = seam_digest('1');
    data.bundle_id           = seam_digest('2');
    data.binding_fingerprint = seam_digest('3');
    data.invocation          = std::move(invocation);
    data.continuation        = journal.continuation;
    data.remaining_budget    = granted;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = time;
    data.updated_at_ms       = time;
    auto run                 = ProgramRunRecord::create(std::move(data));
    return {std::move(run), std::move(journal),
            {seam_make_event(run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{granted}, time)}, {}};
}

ProgramTransitionPublication seam_next_pub(const ProgramTransitionPublication& previous, std::int64_t time) {
    const auto& prev = previous.run_record;
    auto journal = ProgramJournalRecord::create(
        {previous.journal_record.id, prev.run_id(), seam_digest('1'), seam_digest('2'),
         previous.journal_record.sequence + 1, prev.continuation(), prev.remaining_budget(),
         previous.journal_record.inflight_reservation, previous.journal_record.core_checkpoint, time});
    auto data          = seam_copy_run_data(prev);
    data.journal_head  = journal.id;
    data.updated_at_ms = time;
    return {ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
}

void seam_attach_initial_lineage(ProgramTransitionPublication& publication) {
    const auto& run        = publication.run_record;
    const auto  lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms()});
    auto lineage = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(), run.journal_head(),
        publication.journal_record.remaining_budget, publication.journal_record.inflight_reservation, std::nullopt,
        run.created_at_ms(), run.updated_at_ms()});
    publication.run_generation = std::move(generation);
    publication.run_lineage    = std::move(lineage);
}

void seam_attach_same_generation_lineage(ProgramTransitionPublication& publication, const ProgramRunLineage& previous) {
    const auto& run = publication.run_record;
    publication.run_generation.reset();
    publication.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        previous.owner_scope(), previous.lineage_id(), previous.root_run_id(), previous.active_generation(),
        previous.active_generation_id(), run.id(), run.journal_head(), publication.journal_record.remaining_budget,
        publication.journal_record.inflight_reservation, previous.id(), previous.created_at_ms(), run.updated_at_ms()});
}

ProgramChildRecord seam_child_record(const std::string& id, const RunBudget& grant, const std::string& parent,
                                     std::uint32_t depth, ProgramChildState state) {
    return ProgramChildRecord{id, seam_digest('7'), "link-receipt",
                              ProgramPersistedInvocation{{{"child", true}}, grant, "trace-" + id, parent, depth}, state};
}

void expect_write_plan_equivalent(const WritePlan& lhs, const WritePlan& rhs,
                                  bool expect_lhs_kept, bool expect_rhs_kept) {
    ASSERT_EQ(lhs.segments.size(), rhs.segments.size());
    for (std::size_t i = 0; i < lhs.segments.size(); ++i) {
        const auto& a = lhs.segments[i];
        const auto& b = rhs.segments[i];
        EXPECT_EQ(a.key.kind, b.key.kind);
        EXPECT_EQ(a.key.subject, b.key.subject);
        EXPECT_EQ(a.key.sequence, b.key.sequence);
        EXPECT_EQ(a.segment.header, b.segment.header);
        EXPECT_EQ(a.segment.body, b.segment.body);
        EXPECT_EQ(a.columns.generation_ordinal, b.columns.generation_ordinal);
        EXPECT_EQ(a.columns.child_run_ordinal, b.columns.child_run_ordinal);
        ASSERT_EQ(a.columns.peers.size(), b.columns.peers.size());
        for (std::size_t p = 0; p < a.columns.peers.size(); ++p) {
            EXPECT_EQ(a.columns.peers[p].kind, b.columns.peers[p].kind);
            EXPECT_EQ(a.columns.peers[p].subject, b.columns.peers[p].subject);
        }
        EXPECT_EQ(a.entries.size(), b.entries.size());
        EXPECT_EQ(a.kept != nullptr, expect_lhs_kept);
        EXPECT_EQ(b.kept != nullptr, expect_rhs_kept);
    }

    ASSERT_EQ(lhs.effect_rows.size(), rhs.effect_rows.size());
    for (std::size_t i = 0; i < lhs.effect_rows.size(); ++i) {
        EXPECT_EQ(std::tie(lhs.effect_rows[i].owner, lhs.effect_rows[i].run, lhs.effect_rows[i].digest,
                           lhs.effect_rows[i].run_segment_sequence),
                  std::tie(rhs.effect_rows[i].owner, rhs.effect_rows[i].run, rhs.effect_rows[i].digest,
                           rhs.effect_rows[i].run_segment_sequence));
    }
    ASSERT_EQ(lhs.capsule_rows.size(), rhs.capsule_rows.size());
    ASSERT_EQ(lhs.synthesis_rows.size(), rhs.synthesis_rows.size());
    ASSERT_EQ(lhs.generation_rows.size(), rhs.generation_rows.size());
    for (std::size_t i = 0; i < lhs.generation_rows.size(); ++i) {
        EXPECT_EQ(std::tie(lhs.generation_rows[i].owner, lhs.generation_rows[i].lineage,
                           lhs.generation_rows[i].generation,
                           lhs.generation_rows[i].locator.run_segment_sequence,
                           lhs.generation_rows[i].locator.lineage_segment_sequence),
                  std::tie(rhs.generation_rows[i].owner, rhs.generation_rows[i].lineage,
                           rhs.generation_rows[i].generation,
                           rhs.generation_rows[i].locator.run_segment_sequence,
                           rhs.generation_rows[i].locator.lineage_segment_sequence));
    }
    ASSERT_EQ(lhs.child_rows.size(), rhs.child_rows.size());
    for (std::size_t i = 0; i < lhs.child_rows.size(); ++i) {
        EXPECT_EQ(std::tie(lhs.child_rows[i].owner, lhs.child_rows[i].parent.ordinal,
                           lhs.child_rows[i].child_run, lhs.child_rows[i].relation_segment_sequence),
                  std::tie(rhs.child_rows[i].owner, rhs.child_rows[i].parent.ordinal,
                           rhs.child_rows[i].child_run, rhs.child_rows[i].relation_segment_sequence));
    }
    EXPECT_EQ(lhs.run_lineages, rhs.run_lineages);

    ASSERT_EQ(lhs.run_moves.size(), rhs.run_moves.size());
    for (std::size_t i = 0; i < lhs.run_moves.size(); ++i) {
        EXPECT_EQ(lhs.run_moves[i].run, rhs.run_moves[i].run);
        EXPECT_EQ(lhs.run_moves[i].expected, rhs.run_moves[i].expected);
        EXPECT_EQ(lhs.run_moves[i].next.fence, rhs.run_moves[i].next.fence);
    }
    ASSERT_EQ(lhs.relation_moves.size(), rhs.relation_moves.size());
    for (std::size_t i = 0; i < lhs.relation_moves.size(); ++i) {
        EXPECT_EQ(lhs.relation_moves[i].subject.ordinal, rhs.relation_moves[i].subject.ordinal);
        EXPECT_EQ(lhs.relation_moves[i].expected, rhs.relation_moves[i].expected);
        EXPECT_EQ(lhs.relation_moves[i].next.head_id, rhs.relation_moves[i].next.head_id);
    }
    ASSERT_EQ(lhs.lineage_moves.size(), rhs.lineage_moves.size());
    for (std::size_t i = 0; i < lhs.lineage_moves.size(); ++i) {
        EXPECT_EQ(lhs.lineage_moves[i].lineage, rhs.lineage_moves[i].lineage);
        EXPECT_EQ(lhs.lineage_moves[i].expected, rhs.lineage_moves[i].expected);
    }
    ASSERT_EQ(lhs.read_refs.size(), rhs.read_refs.size());
    for (std::size_t i = 0; i < lhs.read_refs.size(); ++i) {
        EXPECT_EQ(std::tie(lhs.read_refs[i].kind, lhs.read_refs[i].subject, lhs.read_refs[i].expected),
                  std::tie(rhs.read_refs[i].kind, rhs.read_refs[i].subject, rhs.read_refs[i].expected));
    }
}

template <class Fn>
void expect_write_refused_reason(RefusalReason expected, Fn&& fn) {
    try {
        fn();
        FAIL() << "expected WriteRefused";
    } catch (const WriteRefused& error) {
        EXPECT_EQ(error.reason(), expected);
    }
}

TEST(SqliteV3Seam, SharedPlannerMatchesCodecPublicationAndDisablesKeptScopesWithoutOwner) {
    auto config = record_v3::schema_data().configuration;
    config.restart_frame_k = 4;
    MemoryV3Codec  direct_codec(config, KeptScopeOptions{static_cast<std::size_t>(config.kept_scopes_budget_bytes)});
    MemoryV3Layout direct_layout(LayoutOptions{3});

    MemoryV3Codec  non_kept_codec(config, KeptScopeOptions{static_cast<std::size_t>(config.kept_scopes_budget_bytes)});
    MemoryV3Layout non_kept_layout(LayoutOptions{3});
    V3CodecEnv     non_kept_env = make_v3_codec_env(non_kept_codec);
    non_kept_env.read_env       = record_v3::StreamReadEnv(non_kept_codec.profiles(), non_kept_codec.rules());
    non_kept_env.kept_owner     = nullptr;

    MemoryV3Codec  kept_codec(config, KeptScopeOptions{static_cast<std::size_t>(config.kept_scopes_budget_bytes)});
    MemoryV3Layout kept_layout(LayoutOptions{3});
    V3CodecEnv     kept_env = make_v3_codec_env(kept_codec);

    auto start = seam_first_pub("run-1", seam_parent_budget(), 10);
    seam_attach_initial_lineage(start);
    const auto bytes1 = transition::prepare_transition(kSeamOwner, {}, 1, start, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(bytes1.has_value());
    const transition::TransitionRequest req1{kSeamOwner, {}, 1, start, *bytes1, nullptr, nullptr, nullptr, nullptr, true};
    transition::TransitionPlan          tx1;
    tx1.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
    const PublicationWrite write1{req1, tx1, std::nullopt, std::nullopt};

    {
        Stage                  d_stage = direct_layout.begin_stage();
        Stage                  n_raw   = non_kept_layout.begin_stage();
        Stage                  k_raw   = kept_layout.begin_stage();
        MemoryV3StageAdapter   n_stage(n_raw);
        MemoryV3StageAdapter   k_stage(k_raw);
        MemoryV3LayoutAdapter  n_layout(non_kept_layout);
        MemoryV3LayoutAdapter  k_layout(kept_layout);

        const WritePlan d_plan = direct_codec.plan_publication(d_stage, direct_layout, write1);
        const WritePlan n_plan = with_v3_read_scope(n_layout, [&](V3ScopedLayout scoped_layout) {
            return plan_v3_publication(n_stage, scoped_layout, non_kept_env, write1);
        });
        const WritePlan k_plan = with_v3_read_scope(k_layout, [&](V3ScopedLayout scoped_layout) {
            return plan_v3_publication(k_stage, scoped_layout, kept_env, write1);
        });

        expect_write_plan_equivalent(d_plan, n_plan, /*expect_lhs_kept=*/true, /*expect_rhs_kept=*/false);
        expect_write_plan_equivalent(d_plan, k_plan, /*expect_lhs_kept=*/true, /*expect_rhs_kept=*/true);
        ASSERT_FALSE(n_plan.read_refs.empty());

        MemoryV3Codec::apply_write_plan(d_stage, d_plan);
        apply_v3_write_plan(n_stage, n_plan);
        apply_v3_write_plan(k_stage, k_plan);

        ASSERT_TRUE(d_stage.check().ok());
        ASSERT_TRUE(n_raw.check().ok());
        ASSERT_TRUE(k_raw.check().ok());
        ASSERT_TRUE(d_stage.commit());
        ASSERT_TRUE(n_raw.commit());
        ASSERT_TRUE(k_raw.commit());
    }
    EXPECT_EQ(non_kept_layout.describe(), direct_layout.describe());
    EXPECT_EQ(kept_layout.describe(), direct_layout.describe());

    auto second = seam_next_pub(start, 20);
    seam_attach_same_generation_lineage(second, *start.run_lineage);
    const auto bytes2 =
        transition::prepare_transition(kSeamOwner, start.journal_record.id, 1, second, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(bytes2.has_value());
    const transition::TransitionRequest req2{
        kSeamOwner, start.journal_record.id, 1, second, *bytes2, nullptr, nullptr, nullptr, nullptr, true};
    transition::TransitionPlan tx2;
    tx2.run_lineage_recorded = true;
    tx2.lineage_head_exists  = true;
    tx2.own_relation_read    = transition::TransitionPlan::RelationHeadRead{std::nullopt};
    const PublicationWrite write2{req2, tx2, std::nullopt, std::nullopt};

    {
        Stage                 d_stage = direct_layout.begin_stage();
        Stage                 n_raw   = non_kept_layout.begin_stage();
        Stage                 k_raw   = kept_layout.begin_stage();
        MemoryV3StageAdapter  n_stage(n_raw);
        MemoryV3StageAdapter  k_stage(k_raw);
        MemoryV3LayoutAdapter n_layout(non_kept_layout);
        MemoryV3LayoutAdapter k_layout(kept_layout);

        const WritePlan d_plan = direct_codec.plan_publication(d_stage, direct_layout, write2);
        const WritePlan n_plan = with_v3_read_scope(n_layout, [&](V3ScopedLayout scoped_layout) {
            return plan_v3_publication(n_stage, scoped_layout, non_kept_env, write2);
        });
        const WritePlan k_plan = with_v3_read_scope(k_layout, [&](V3ScopedLayout scoped_layout) {
            return plan_v3_publication(k_stage, scoped_layout, kept_env, write2);
        });

        expect_write_plan_equivalent(d_plan, n_plan, /*expect_lhs_kept=*/true, /*expect_rhs_kept=*/false);
        expect_write_plan_equivalent(d_plan, k_plan, /*expect_lhs_kept=*/true, /*expect_rhs_kept=*/true);

        MemoryV3Codec::apply_write_plan(d_stage, d_plan);
        apply_v3_write_plan(n_stage, n_plan);
        apply_v3_write_plan(k_stage, k_plan);

        ASSERT_TRUE(d_stage.check().ok());
        ASSERT_TRUE(n_raw.check().ok());
        ASSERT_TRUE(k_raw.check().ok());
        ASSERT_TRUE(d_stage.commit());
        ASSERT_TRUE(n_raw.commit());
        ASSERT_TRUE(k_raw.commit());
    }
    EXPECT_EQ(non_kept_layout.describe(), direct_layout.describe());
    EXPECT_EQ(kept_layout.describe(), direct_layout.describe());

    const ScopeStats d_warm = direct_codec.scope_stats();
    const ScopeStats k_warm = kept_codec.scope_stats();
    EXPECT_EQ(d_warm.kept, 2u);
    EXPECT_EQ(d_warm.cold, 0u);
    EXPECT_EQ(d_warm.checks, 0u);
    EXPECT_EQ(std::tie(k_warm.checks, k_warm.kept, k_warm.cold),
              std::tie(d_warm.checks, d_warm.kept, d_warm.cold));

    direct_codec.drop_kept_scopes();
    kept_codec.drop_kept_scopes();

    auto third = seam_next_pub(second, 30);
    seam_attach_same_generation_lineage(third, *second.run_lineage);
    const auto bytes3 =
        transition::prepare_transition(kSeamOwner, second.journal_record.id, 1, third, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(bytes3.has_value());
    const transition::TransitionRequest req3{
        kSeamOwner, second.journal_record.id, 1, third, *bytes3, nullptr, nullptr, nullptr, nullptr, true};
    transition::TransitionPlan tx3;
    tx3.run_lineage_recorded = true;
    tx3.lineage_head_exists  = true;
    tx3.own_relation_read    = transition::TransitionPlan::RelationHeadRead{std::nullopt};
    const PublicationWrite write3{req3, tx3, std::nullopt, std::nullopt};

    {
        Stage                 d_stage = direct_layout.begin_stage();
        Stage                 n_raw   = non_kept_layout.begin_stage();
        Stage                 k_raw   = kept_layout.begin_stage();
        MemoryV3StageAdapter  n_stage(n_raw);
        MemoryV3StageAdapter  k_stage(k_raw);
        MemoryV3LayoutAdapter n_layout(non_kept_layout);
        MemoryV3LayoutAdapter k_layout(kept_layout);

        const WritePlan d_plan = direct_codec.plan_publication(d_stage, direct_layout, write3);
        const WritePlan n_plan = with_v3_read_scope(n_layout, [&](V3ScopedLayout scoped_layout) {
            return plan_v3_publication(n_stage, scoped_layout, non_kept_env, write3);
        });
        const WritePlan k_plan = with_v3_read_scope(k_layout, [&](V3ScopedLayout scoped_layout) {
            return plan_v3_publication(k_stage, scoped_layout, kept_env, write3);
        });

        expect_write_plan_equivalent(d_plan, n_plan, /*expect_lhs_kept=*/true, /*expect_rhs_kept=*/false);
        expect_write_plan_equivalent(d_plan, k_plan, /*expect_lhs_kept=*/true, /*expect_rhs_kept=*/true);

        MemoryV3Codec::apply_write_plan(d_stage, d_plan);
        apply_v3_write_plan(n_stage, n_plan);
        apply_v3_write_plan(k_stage, k_plan);

        ASSERT_TRUE(d_stage.check().ok());
        ASSERT_TRUE(n_raw.check().ok());
        ASSERT_TRUE(k_raw.check().ok());
        ASSERT_TRUE(d_stage.commit());
        ASSERT_TRUE(n_raw.commit());
        ASSERT_TRUE(k_raw.commit());
    }
    EXPECT_EQ(non_kept_layout.describe(), direct_layout.describe());
    EXPECT_EQ(kept_layout.describe(), direct_layout.describe());

    const ScopeStats d_stats = direct_codec.scope_stats();
    const ScopeStats k_stats = kept_codec.scope_stats();
    const ScopeStats n_stats = non_kept_codec.scope_stats();
    EXPECT_EQ(d_stats.kept, 2u);
    EXPECT_EQ(d_stats.cold, 2u);
    EXPECT_GT(d_stats.checks, 0u);
    EXPECT_EQ(std::tie(k_stats.checks, k_stats.kept, k_stats.cold),
              std::tie(d_stats.checks, d_stats.kept, d_stats.cold));
    EXPECT_EQ(std::tie(n_stats.checks, n_stats.kept, n_stats.cold),
              (std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>{0, 0, 0}));
    EXPECT_TRUE(non_kept_codec.kept_streams().empty());
}

TEST(SqliteV3Seam, SharedPlannerMatchesCodecTakeoverAndRelationWrites) {
    const auto& config = record_v3::schema_data().configuration;
    MemoryV3Codec  direct_codec(config, KeptScopeOptions{static_cast<std::size_t>(config.kept_scopes_budget_bytes)});
    MemoryV3Layout direct_layout(LayoutOptions{3});

    MemoryV3Codec  seam_codec(config, KeptScopeOptions{0});
    MemoryV3Layout seam_layout(LayoutOptions{3});
    V3CodecEnv     seam_env = make_v3_codec_env(seam_codec);
    seam_env.kept_owner     = nullptr;

    auto start = seam_first_pub("run-1", seam_parent_budget(), 10);
    seam_attach_initial_lineage(start);
    const auto bytes1 = transition::prepare_transition(kSeamOwner, {}, 1, start, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(bytes1.has_value());
    const transition::TransitionRequest req1{kSeamOwner, {}, 1, start, *bytes1, nullptr, nullptr, nullptr, nullptr, true};
    const transition::TransitionPlan    tx1{};
    const PublicationWrite              pub_write{req1, tx1, std::nullopt, std::nullopt};
    {
        Stage                 d_stage = direct_layout.begin_stage();
        Stage                 s_raw   = seam_layout.begin_stage();
        MemoryV3StageAdapter  s_stage(s_raw);
        MemoryV3LayoutAdapter s_layout(seam_layout);
        const WritePlan d_plan = direct_codec.plan_publication(d_stage, direct_layout, pub_write);
        const WritePlan s_plan = with_v3_read_scope(s_layout, [&](V3ScopedLayout scoped_layout) {
            return plan_v3_publication(s_stage, scoped_layout, seam_env, pub_write);
        });
        MemoryV3Codec::apply_write_plan(d_stage, d_plan);
        apply_v3_write_plan(s_stage, s_plan);
        ASSERT_TRUE(d_stage.check().ok() && d_stage.commit());
        ASSERT_TRUE(s_raw.check().ok() && s_raw.commit());
    }

    // Standalone relation write with parent_run read ref.
    {
        const auto x1 = seam_child_record("x1", seam_leaf_grant(), "run-1", 1, ProgramChildState::Publishing);
        const auto row =
            ProgramChildRelation::create(ProgramChildRelationData{kSeamOwner, "run-1", 0, x1, 1});
        auto head_data = ProgramChildRelationHead::empty(kSeamOwner, "run-1").data();
        head_data.epoch            = 1;
        head_data.count            = 1;
        head_data.open_count       = 1;
        const auto reservation     = transition::child_permanent_reservation(seam_leaf_grant());
        ASSERT_TRUE(reservation.has_value());
        head_data.committed_budget = *reservation;
        const auto head            = ProgramChildRelationHead::create(std::move(head_data));
        const transition::RunRefRead parent_read{"run-1", start.journal_record.sequence,
                                                 start.run_record.continuation().fence, start.journal_record.id};
        const RelationWrite rel_write{kSeamOwner, row, head, std::nullopt, parent_read};

        Stage                 d_stage = direct_layout.begin_stage();
        Stage                 s_raw   = seam_layout.begin_stage();
        MemoryV3StageAdapter  s_stage(s_raw);
        MemoryV3LayoutAdapter s_layout(seam_layout);

        const WritePlan d_plan = direct_codec.plan_relation(d_stage, direct_layout, rel_write);
        const WritePlan s_plan = with_v3_read_scope(s_layout, [&](V3ScopedLayout scoped_layout) {
            return plan_v3_relation(s_stage, scoped_layout, seam_env, rel_write);
        });
        expect_write_plan_equivalent(d_plan, s_plan, /*expect_lhs_kept=*/true, /*expect_rhs_kept=*/false);
        ASSERT_FALSE(s_plan.read_refs.empty());

        MemoryV3Codec::apply_write_plan(d_stage, d_plan);
        apply_v3_write_plan(s_stage, s_plan);
        ASSERT_TRUE(d_stage.check().ok() && d_stage.commit());
        ASSERT_TRUE(s_raw.check().ok() && s_raw.commit());
        EXPECT_EQ(seam_layout.describe(), direct_layout.describe());
    }

    // Takeover write with lineage ref and read ref.
    {
        const auto takeover = transition::prepare_takeover(
            kSeamOwner, "run-1", start.journal_record.id, start.run_record.continuation().fence,
            start.run_record, start.journal_record, start.run_lineage);
        ASSERT_TRUE(takeover.has_value());
        const TakeoverWrite take_write{
            kSeamOwner, start.journal_record.id, start.run_record.continuation().fence, *takeover, nullptr};

        Stage                 d_stage = direct_layout.begin_stage();
        Stage                 s_raw   = seam_layout.begin_stage();
        MemoryV3StageAdapter  s_stage(s_raw);
        MemoryV3LayoutAdapter s_layout(seam_layout);

        const WritePlan d_plan = direct_codec.plan_takeover(d_stage, direct_layout, take_write);
        const WritePlan s_plan = with_v3_read_scope(s_layout, [&](V3ScopedLayout scoped_layout) {
            return plan_v3_takeover(s_stage, scoped_layout, seam_env, take_write);
        });
        expect_write_plan_equivalent(d_plan, s_plan, /*expect_lhs_kept=*/true, /*expect_rhs_kept=*/false);

        MemoryV3Codec::apply_write_plan(d_stage, d_plan);
        apply_v3_write_plan(s_stage, s_plan);
        ASSERT_TRUE(d_stage.check().ok() && d_stage.commit());
        ASSERT_TRUE(s_raw.check().ok() && s_raw.commit());
        EXPECT_EQ(seam_layout.describe(), direct_layout.describe());
    }
}

TEST(SqliteV3Seam, SharedPlannerMatchesCodecRefusals) {
    const auto& config = record_v3::schema_data().configuration;
    MemoryV3Codec  direct_codec(config);
    MemoryV3Layout layout(LayoutOptions{3});
    V3CodecEnv     seam_env = make_v3_codec_env(direct_codec);
    seam_env.kept_owner     = nullptr;

    auto start = seam_first_pub("run-1", seam_parent_budget(), 10);
    seam_attach_initial_lineage(start);
    const auto bytes1 = transition::prepare_transition(kSeamOwner, {}, 1, start, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(bytes1.has_value());
    const transition::TransitionRequest req1{kSeamOwner, {}, 1, start, *bytes1, nullptr, nullptr, nullptr, nullptr, true};
    {
        Stage stage = layout.begin_stage();
        MemoryV3Codec::apply_write_plan(
            stage, direct_codec.plan_publication(stage, layout, {req1, {}, std::nullopt, std::nullopt}));
        ASSERT_TRUE(stage.check().ok() && stage.commit());
    }

    // OwnRelationRefDisagrees on publication.
    {
        auto second = seam_next_pub(start, 20);
        seam_attach_same_generation_lineage(second, *start.run_lineage);
        const auto bytes2 = transition::prepare_transition(
            kSeamOwner, start.journal_record.id, 1, second, nullptr, nullptr, nullptr, nullptr);
        ASSERT_TRUE(bytes2.has_value());
        const transition::TransitionRequest req2{
            kSeamOwner, start.journal_record.id, 1, second, *bytes2, nullptr, nullptr, nullptr, nullptr, true};
        transition::TransitionPlan bad_tx;
        bad_tx.run_lineage_recorded = true;
        bad_tx.lineage_head_exists  = true;
        bad_tx.own_relation_read    = transition::TransitionPlan::RelationHeadRead{
            ProgramChildRelationHead::empty(kSeamOwner, "run-1")};
        const PublicationWrite bad_write{req2, bad_tx, std::nullopt, std::nullopt};

        Stage                 d_stage = layout.begin_stage();
        Stage                 s_raw   = layout.begin_stage();
        MemoryV3StageAdapter  s_stage(s_raw);
        MemoryV3LayoutAdapter s_layout(layout);
        expect_write_refused_reason(RefusalReason::OwnRelationRefDisagrees,
                                    [&] { (void)direct_codec.plan_publication(d_stage, layout, bad_write); });
        expect_write_refused_reason(RefusalReason::OwnRelationRefDisagrees, [&] {
            with_v3_read_scope(s_layout, [&](V3ScopedLayout scoped_layout) {
                (void)plan_v3_publication(s_stage, scoped_layout, seam_env, bad_write);
            });
        });
    }

    // RunRefDisagrees and RunLineageDisagrees on takeover.
    {
        const auto takeover = transition::prepare_takeover(
            kSeamOwner, "run-1", start.journal_record.id, start.run_record.continuation().fence,
            start.run_record, start.journal_record, start.run_lineage);
        ASSERT_TRUE(takeover.has_value());

        const std::string wrong_head = seam_digest('e');
        const TakeoverWrite wrong_ref{
            kSeamOwner, wrong_head, start.run_record.continuation().fence, *takeover, nullptr};
        Stage                 d_stage = layout.begin_stage();
        Stage                 s_raw   = layout.begin_stage();
        MemoryV3StageAdapter  s_stage(s_raw);
        MemoryV3LayoutAdapter s_layout(layout);
        expect_write_refused_reason(RefusalReason::RunRefDisagrees,
                                    [&] { (void)direct_codec.plan_takeover(d_stage, layout, wrong_ref); });
        expect_write_refused_reason(RefusalReason::RunRefDisagrees, [&] {
            with_v3_read_scope(s_layout, [&](V3ScopedLayout scoped_layout) {
                (void)plan_v3_takeover(s_stage, scoped_layout, seam_env, wrong_ref);
            });
        });

        auto without_lineage = transition::prepare_takeover(
            kSeamOwner, "run-1", start.journal_record.id, start.run_record.continuation().fence,
            start.run_record, start.journal_record, std::nullopt);
        ASSERT_TRUE(without_lineage.has_value());
        const TakeoverWrite wrong_lineage{
            kSeamOwner, start.journal_record.id, start.run_record.continuation().fence, *without_lineage, nullptr};
        Stage                d_stage2 = layout.begin_stage();
        Stage                s_raw2   = layout.begin_stage();
        MemoryV3StageAdapter s_stage2(s_raw2);
        expect_write_refused_reason(RefusalReason::RunLineageDisagrees,
                                    [&] { (void)direct_codec.plan_takeover(d_stage2, layout, wrong_lineage); });
        expect_write_refused_reason(RefusalReason::RunLineageDisagrees, [&] {
            with_v3_read_scope(s_layout, [&](V3ScopedLayout scoped_layout) {
                (void)plan_v3_takeover(s_stage2, scoped_layout, seam_env, wrong_lineage);
            });
        });
    }

    // ParentRunRefDisagrees on standalone relation write.
    {
        const auto x1 = seam_child_record("x1", seam_leaf_grant(), "run-1", 1, ProgramChildState::Publishing);
        const auto row =
            ProgramChildRelation::create(ProgramChildRelationData{kSeamOwner, "run-1", 0, x1, 1});
        auto head_data = ProgramChildRelationHead::empty(kSeamOwner, "run-1").data();
        head_data.epoch            = 1;
        head_data.count            = 1;
        head_data.open_count       = 1;
        const auto reservation     = transition::child_permanent_reservation(seam_leaf_grant());
        ASSERT_TRUE(reservation.has_value());
        head_data.committed_budget = *reservation;
        const auto head            = ProgramChildRelationHead::create(std::move(head_data));
        const transition::RunRefRead bad_parent_read{
            "run-1", start.journal_record.sequence, start.run_record.continuation().fence, seam_digest('e')};
        const RelationWrite bad_rel{kSeamOwner, row, head, std::nullopt, bad_parent_read};

        Stage                 d_stage = layout.begin_stage();
        Stage                 s_raw   = layout.begin_stage();
        MemoryV3StageAdapter  s_stage(s_raw);
        MemoryV3LayoutAdapter s_layout(layout);
        expect_write_refused_reason(RefusalReason::ParentRunRefDisagrees,
                                    [&] { (void)direct_codec.plan_relation(d_stage, layout, bad_rel); });
        expect_write_refused_reason(RefusalReason::ParentRunRefDisagrees, [&] {
            with_v3_read_scope(s_layout, [&](V3ScopedLayout scoped_layout) {
                (void)plan_v3_relation(s_stage, scoped_layout, seam_env, bad_rel);
            });
        });
    }
}

ProgramTransitionPublication seam_first_pub_for_owner(std::string_view owner_scope, const std::string& run_id,
                                                      const RunBudget& granted, std::int64_t time) {
    auto journal = ProgramJournalRecord::create(
        {{}, run_id, seam_digest('1'), seam_digest('2'), 1, {"root", ContinuationState::Running, 1}, granted, {}, std::nullopt, time});
    RunInvocation invocation;
    invocation.owner_scope        = std::string(owner_scope);
    invocation.agent_id           = "agent-a";
    invocation.program_version_id = seam_digest('1');
    invocation.run_id             = run_id;
    invocation.budget             = granted;
    invocation.input              = json{{"input", 1}};
    invocation.message_sequence   = 1;
    invocation.idempotency_key    = "idem-" + run_id;
    invocation.correlation_id     = "trace-" + run_id;

    ProgramRunRecordData data;
    data.owner_scope         = std::string(owner_scope);
    data.run_id              = run_id;
    data.program_version_id  = seam_digest('1');
    data.bundle_id           = seam_digest('2');
    data.binding_fingerprint = seam_digest('3');
    data.invocation          = std::move(invocation);
    data.continuation        = journal.continuation;
    data.remaining_budget    = granted;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = time;
    data.updated_at_ms       = time;
    auto run                 = ProgramRunRecord::create(std::move(data));
    return {std::move(run), std::move(journal),
            {seam_make_event(run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{granted}, time)}, {}};
}

CoreCheckpointIdentity seam_checkpoint_of(const std::string& run_id) {
    return CoreCheckpointIdentity{"main", seam_digest('4'), program_root_core_thread_id(run_id, seam_digest('4')),
                                  "checkpoint-1", 1};
}

ProgramExecutionLease seam_lease_for(const ProgramTransitionPublication& pub, std::string holder_id) {
    const auto& run = pub.run_record;
    return ProgramExecutionLease(ProgramExecutionLeaseData{
        run.owner_scope(), run.run_id(), run.continuation().attempt, run.program_version_id(), run.bundle_id(),
        "main", seam_digest('4'), program_root_core_thread_id(run.run_id(), seam_digest('4')), std::move(holder_id),
        run.updated_at_ms(), run.updated_at_ms() + static_cast<std::int64_t>(run.remaining_budget().wall_time_ms)});
}

ProgramJavaScriptCommandJournalEntry seam_command_for(std::uint64_t sequence) {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence, seam_digest('2'), sequence,
        JavaScriptCommand::call_core("journal:golden", "main", json{{"input", 1}}), seam_digest('8'), std::nullopt});
}

ProgramPendingEffect seam_pending_effect(std::string effect_id) {
    ProgramPendingEffectData data;
    data.operation_id         = "root";
    data.call_id              = "effect-call";
    data.effect_id            = std::move(effect_id);
    data.result_schema        = {{"type", "object"}, {"additionalProperties", true}};
    data.payload              = {{"kind", "publish"}};
    data.expires_at_unix_ms   = 5000;
    data.effect_mode          = EffectMode::Brokered;
    data.idempotency          = ProgramEffectIdempotency::NonIdempotent;
    data.core_node            = "main";
    data.core_interrupt_value = {{"value", "effect"}};
    return ProgramPendingEffect(std::move(data));
}

ProgramTransitionPublication seam_interrupted_effect_pub(const ProgramTransitionPublication& previous,
                                                         std::string effect_id, std::int64_t time) {
    const auto& prev_run = previous.run_record;
    auto        pending  = seam_pending_effect(std::move(effect_id));
    const auto  cp       = seam_checkpoint_of(prev_run.run_id());
    auto        journal  = ProgramJournalRecord::create(
        {previous.journal_record.id, prev_run.run_id(), seam_digest('1'), seam_digest('2'),
         previous.journal_record.sequence + 1, {"root", ContinuationState::Interrupted, prev_run.continuation().fence},
         prev_run.remaining_budget(), previous.journal_record.inflight_reservation, cp, time});

    ProgramResultData result_data;
    result_data.status             = ProgramTerminalStatus::Interrupted;
    result_data.run_id             = prev_run.run_id();
    result_data.program_version_id = seam_digest('1');
    result_data.bundle_id          = seam_digest('2');
    result_data.attempt            = 1;
    result_data.output             = json::object();
    result_data.remaining_budget   = prev_run.remaining_budget();
    result_data.checkpoint         = cp;
    result_data.interrupt          = ProgramInterrupt{"main", pending.core_interrupt_value(), std::nullopt, pending};

    auto data            = seam_copy_run_data(prev_run);
    data.continuation    = journal.continuation;
    data.exact_checkpoint = cp;
    data.pending_effect  = pending;
    data.terminal_result = ProgramResult::create(std::move(result_data));
    data.journal_head    = journal.id;
    data.event_sequence  = prev_run.event_sequence() + 1;
    data.effect_sequence = prev_run.effect_sequence() + 1;
    data.updated_at_ms   = time;
    const auto event_seq  = data.event_sequence;
    const auto effect_seq = data.effect_sequence;
    return {ProgramRunRecord::create(std::move(data)),
            std::move(journal),
            {seam_make_event(prev_run.run_id(), event_seq, ProgramEventKind::Terminal,
                             ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, time)},
            {ProgramEffectOutboxEntry{effect_seq, std::move(pending)}}};
}

ProgramContextPublication seam_context_pub_for_run1() {
    const auto                    artifacts = ::record_v3_cases::context_artifacts();
    const auto                    epochs    = ::record_v3_cases::context_epochs();
    const neograph::ContextEpoch& epoch     = epochs.front().second;  // run-1, sequence 1
    std::vector<neograph::ContextArtifact> selected;
    std::vector<std::string>               required_skills;
    for (const std::string& id : epoch.artifact_ids()) {
        const auto it = std::find_if(artifacts.begin(), artifacts.end(),
                                     [&](const auto& item) { return item.second.id() == id; });
        if (it != artifacts.end()) {
            selected.push_back(it->second);
            if (it->second.kind() == neograph::ContextArtifactKind::RequiredSkill) {
                required_skills.push_back(it->second.id());
            }
        }
    }
    neograph::ContextAssemblyReceiptData receipt_data;
    receipt_data.context_epoch_id            = epoch.id();
    receipt_data.normalized_request_digest   = seam_digest('a');
    receipt_data.message_window_digest       = seam_digest('b');
    receipt_data.artifact_ids                = epoch.artifact_ids();
    receipt_data.required_skill_artifact_ids = std::move(required_skills);
    receipt_data.raw_from_sequence           = epoch.raw_from_sequence();
    receipt_data.raw_through_sequence        = epoch.raw_through_sequence();
    receipt_data.estimated_input_tokens      = 128;
    receipt_data.mandatory_input_tokens      = 32;
    auto receipt = neograph::ContextAssemblyReceipt::create(std::move(receipt_data), epoch, selected);
    return ProgramContextPublication{epoch, std::move(selected), std::move(receipt)};
}

HookOutboxEntry seam_hook_entry(std::string_view owner_scope, std::string_view run_id) {
    const auto event = neograph::RuntimeEvent::create(
        {{}, 1, neograph::HookPhase::BeforeTerminalPublication, "program_terminal",
         std::string(owner_scope), std::string(run_id), json{{"step", 1}}});
    const auto invocation = neograph::HookInvocation::create(
        {{}, seam_digest('f'), event.id(), "audit", neograph::HookPhase::BeforeTerminalPublication,
         neograph::HookDelivery::BlockingMandatory, neograph::HookFailureMode::FailClosed,
         neograph::HookIdempotency::NonIdempotent, neograph::ToolEffectClass::ExternalWrite, {}, {}, json::object()});
    neograph::InMemoryHookJournal journal;
    return journal.enqueue(invocation, event, 2,
                           std::chrono::system_clock::time_point(std::chrono::milliseconds(1000000)));
}

MigrationPlan seam_migration_plan(std::string_view owner_scope) {
    MigrationPlanData data;
    data.source_version_id = seam_digest('a');
    data.target_version_id = seam_digest('1');
    data.owner_scope       = std::string(owner_scope);
    data.compatibility     = MigrationCompatibility::ForkCompatible;
    data.mappings.push_back(MigrationMapping{
        MigrationDimension::Channels, "exact_channel_reducer_and_presence",
        json{{"channel", "counter"}}, json{{"channel", "counter"}, {"presence", "required"}}});
    return MigrationPlan::create(std::move(data));
}

void seam_attach_fork_migration(ProgramTransitionPublication& publication) {
    auto data                           = seam_copy_run_data(publication.run_record);
    data.fork_source_run_id             = "run-source";
    data.fork_source_program_version_id = seam_digest('a');
    data.fork_source_checkpoint_id      = "checkpoint-1";
    data.fork_receipt =
        ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
            data.owner_scope, *data.fork_source_run_id, *data.fork_source_program_version_id,
            *data.fork_source_checkpoint_id, data.program_version_id, ForkCompatibilityStatus::Compatible, {}})
            .with_initial_resume_binding(std::nullopt, json::object());
    publication.run_record     = ProgramRunRecord::create(std::move(data));
    publication.migration_plan = seam_migration_plan(publication.run_record.owner_scope());
}

void seam_stage_pub(const MemoryV3Codec& codec, MemoryV3Layout& layout, std::string_view owner_scope,
                    std::string_view expected_head, std::uint64_t fence, const ProgramTransitionPublication& pub,
                    const ProgramExecutionLease* expected_lease = nullptr,
                    const ProgramExecutionLease* next_lease     = nullptr,
                    const GraphMigrationCapsule* capsule        = nullptr) {
    const std::string                  bytes = pub.serialize_canonical();
    const transition::TransitionRequest req{owner_scope, expected_head, fence, pub, bytes,
                                            nullptr,     capsule,       expected_lease,
                                            next_lease,  true};
    transition::TransitionPlan         tx_plan;
    if (!expected_head.empty() && pub.run_lineage) {
        tx_plan.run_lineage_recorded = true;
        tx_plan.lineage_head_exists  = true;
    }
    tx_plan.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
    Stage           stage     = layout.begin_stage();
    const WritePlan plan      = codec.plan_publication(stage, layout, PublicationWrite{req, tx_plan, std::nullopt, std::nullopt});
    MemoryV3Codec::apply_write_plan(stage, plan);
    ASSERT_TRUE(stage.check().ok());
    ASSERT_TRUE(stage.commit());
}

void seam_stage_relation(const MemoryV3Codec& codec, MemoryV3Layout& layout, const RelationWrite& write) {
    Stage           stage = layout.begin_stage();
    const WritePlan plan  = codec.plan_relation(stage, layout, write);
    MemoryV3Codec::apply_write_plan(stage, plan);
    ASSERT_TRUE(stage.check().ok());
    ASSERT_TRUE(stage.commit());
}

void seam_stage_takeover(const MemoryV3Codec& codec, MemoryV3Layout& layout, const TakeoverWrite& write) {
    Stage           stage = layout.begin_stage();
    const WritePlan plan  = codec.plan_takeover(stage, layout, write);
    MemoryV3Codec::apply_write_plan(stage, plan);
    ASSERT_TRUE(stage.check().ok());
    ASSERT_TRUE(stage.commit());
}

void expect_run_segment_eq(const RunSegmentContent& lhs, const RunSegmentContent& rhs) {
    EXPECT_EQ(lhs.sequence, rhs.sequence);
    EXPECT_EQ(lhs.publication.has_value(), rhs.publication.has_value());
    if (lhs.publication && rhs.publication) {
        EXPECT_EQ(lhs.publication->serialize_canonical(), rhs.publication->serialize_canonical());
    }
    EXPECT_EQ(lhs.publication_text, rhs.publication_text);
    EXPECT_EQ(lhs.takeover.has_value(), rhs.takeover.has_value());
    if (lhs.takeover && rhs.takeover) {
        EXPECT_EQ(lhs.takeover->run_record.serialize_canonical(), rhs.takeover->run_record.serialize_canonical());
        EXPECT_EQ(lhs.takeover->journal_record.serialize_canonical(),
                  rhs.takeover->journal_record.serialize_canonical());
    }
    EXPECT_EQ(lhs.lease.has_value(), rhs.lease.has_value());
    if (lhs.lease && rhs.lease) EXPECT_EQ(lhs.lease->serialize_canonical(), rhs.lease->serialize_canonical());
    EXPECT_EQ(lhs.capsule.has_value(), rhs.capsule.has_value());
    if (lhs.capsule && rhs.capsule) EXPECT_EQ(lhs.capsule->serialize_canonical(), rhs.capsule->serialize_canonical());
    EXPECT_EQ(lhs.peers, rhs.peers);
}

void expect_lineage_segment_eq(const LineageSegmentContent& lhs, const LineageSegmentContent& rhs) {
    EXPECT_EQ(lhs.sequence, rhs.sequence);
    EXPECT_EQ(lhs.head.has_value(), rhs.head.has_value());
    if (lhs.head && rhs.head) EXPECT_EQ(lhs.head->serialize_canonical(), rhs.head->serialize_canonical());
    EXPECT_EQ(lhs.generation.has_value(), rhs.generation.has_value());
    if (lhs.generation && rhs.generation) {
        EXPECT_EQ(lhs.generation->serialize_canonical(), rhs.generation->serialize_canonical());
    }
}

void expect_relation_segment_eq(const RelationSegmentContent& lhs, const RelationSegmentContent& rhs) {
    EXPECT_EQ(lhs.sequence, rhs.sequence);
    EXPECT_EQ(lhs.row.has_value(), rhs.row.has_value());
    if (lhs.row && rhs.row) EXPECT_EQ(lhs.row->serialize_canonical(), rhs.row->serialize_canonical());
    EXPECT_EQ(lhs.head.has_value(), rhs.head.has_value());
    if (lhs.head && rhs.head) EXPECT_EQ(lhs.head->serialize_canonical(), rhs.head->serialize_canonical());
    EXPECT_EQ(lhs.peers, rhs.peers);
}

void expect_context_pub_eq(const ProgramContextPublication& lhs, const ProgramContextPublication& rhs) {
    EXPECT_EQ(lhs.epoch.serialize_canonical(), rhs.epoch.serialize_canonical());
    ASSERT_EQ(lhs.artifacts.size(), rhs.artifacts.size());
    for (std::size_t i = 0; i < lhs.artifacts.size(); ++i) {
        EXPECT_EQ(lhs.artifacts[i].serialize_canonical(), rhs.artifacts[i].serialize_canonical());
    }
    EXPECT_EQ(lhs.assembly_receipt.serialize_canonical(), rhs.assembly_receipt.serialize_canonical());
}

void expect_current_run_eq(const CurrentRun& lhs, const CurrentRun& rhs) {
    EXPECT_EQ(lhs.run_record.serialize_canonical(), rhs.run_record.serialize_canonical());
    EXPECT_EQ(lhs.journal_record.serialize_canonical(), rhs.journal_record.serialize_canonical());
    EXPECT_EQ(lhs.migration_plan.has_value(), rhs.migration_plan.has_value());
    if (lhs.migration_plan && rhs.migration_plan) {
        EXPECT_EQ(lhs.migration_plan->serialize_canonical(), rhs.migration_plan->serialize_canonical());
    }
    EXPECT_EQ(lhs.last_publication_bytes, rhs.last_publication_bytes);
    EXPECT_EQ(lhs.lease.has_value(), rhs.lease.has_value());
    if (lhs.lease && rhs.lease) EXPECT_EQ(lhs.lease->serialize_canonical(), rhs.lease->serialize_canonical());
}

TEST(SqliteV3Seam, SharedReadersAndReplaysMatchCodecAndDisableKeptScopesWithoutOwner) {
    auto config = record_v3::schema_data().configuration;
    config.restart_frame_k = 2;

    MemoryV3Codec  writer_codec(config, KeptScopeOptions{0});
    MemoryV3Codec  oracle_codec(config, KeptScopeOptions{0});
    MemoryV3Layout layout(LayoutOptions{3});

    MemoryV3Codec non_kept_codec(config, KeptScopeOptions{static_cast<std::size_t>(config.kept_scopes_budget_bytes)});
    V3CodecEnv     non_kept_env = make_v3_codec_env(non_kept_codec);
    non_kept_env.read_env       = record_v3::StreamReadEnv(non_kept_codec.profiles(), non_kept_codec.rules());
    non_kept_env.kept_owner     = nullptr;

    MemoryV3Codec kept_codec(config, KeptScopeOptions{static_cast<std::size_t>(config.kept_scopes_budget_bytes)});
    V3CodecEnv    kept_env = make_v3_codec_env(kept_codec);

    // Run with lineage, lease, commands, context, hook, migration plan and effect across two restart frames.
    auto pub1 = seam_first_pub("run-1", seam_parent_budget(), 10);
    seam_attach_fork_migration(pub1);
    seam_attach_initial_lineage(pub1);
    const auto lease1 = seam_lease_for(pub1, "holder-1");
    seam_stage_pub(writer_codec, layout, kSeamOwner, {}, 1, pub1, nullptr, &lease1);

    auto pub2 = seam_next_pub(pub1, 20);
    seam_attach_same_generation_lineage(pub2, *pub1.run_lineage);
    pub2.commands = {seam_command_for(1)};
    seam_stage_pub(writer_codec, layout, kSeamOwner, pub1.journal_record.id, 1, pub2, &lease1, &lease1);

    auto pub3 = seam_next_pub(pub2, 30);
    seam_attach_same_generation_lineage(pub3, *pub2.run_lineage);
    pub3.context_publication = seam_context_pub_for_run1();
    pub3.hook_outbox_entries = {seam_hook_entry(kSeamOwner, "run-1")};
    seam_stage_pub(writer_codec, layout, kSeamOwner, pub2.journal_record.id, 1, pub3, &lease1, &lease1);

    auto pub4 = seam_interrupted_effect_pub(pub3, "effect-one", 40);
    seam_attach_same_generation_lineage(pub4, *pub3.run_lineage);
    seam_stage_pub(writer_codec, layout, kSeamOwner, pub3.journal_record.id, 1, pub4, &lease1, &lease1);

    // Standalone relation writes on run-1.
    const auto x1_child    = seam_child_record("x1", seam_leaf_grant(), "run-1", 1, ProgramChildState::Publishing);
    const auto row1        = ProgramChildRelation::create(ProgramChildRelationData{kSeamOwner, "run-1", 0, x1_child, 1});
    const auto reservation = transition::child_permanent_reservation(seam_leaf_grant());
    ASSERT_TRUE(reservation.has_value());
    auto head1_data             = ProgramChildRelationHead::empty(kSeamOwner, "run-1").data();
    head1_data.epoch            = 1;
    head1_data.count            = 1;
    head1_data.open_count       = 1;
    head1_data.committed_budget = *reservation;
    const auto                     head1 = ProgramChildRelationHead::create(std::move(head1_data));
    const transition::RunRefRead   parent_read{"run-1", pub4.journal_record.sequence,
                                               pub4.run_record.continuation().fence, pub4.journal_record.id};
    seam_stage_relation(writer_codec, layout, RelationWrite{kSeamOwner, row1, head1, std::nullopt, parent_read});

    auto x1_done            = x1_child;
    x1_done.state           = ProgramChildState::Cancelled;
    x1_done.terminal_result = ::record_v3_cases::relation_child_result("x1", ProgramTerminalStatus::Cancelled);
    const auto row2         = ProgramChildRelation::create(ProgramChildRelationData{kSeamOwner, "run-1", 0, x1_done, 2});
    auto       head2_data   = head1.data();
    head2_data.epoch        = 2;
    head2_data.open_count   = 0;
    const auto head2        = ProgramChildRelationHead::create(std::move(head2_data));
    seam_stage_relation(writer_codec, layout, RelationWrite{kSeamOwner, row2, head2, head1, parent_read});

    // Capsule run.
    const auto cap_start = seam_first_pub_for_owner("capsule-owner", "capsule-run", seam_parent_budget(), 10);
    const auto cap_lease = seam_lease_for(cap_start, "cap-holder");
    seam_stage_pub(writer_codec, layout, "capsule-owner", {}, 1, cap_start, nullptr, &cap_lease);
    const auto cap_next = seam_next_pub(cap_start, 20);
    seam_stage_pub(writer_codec, layout, "capsule-owner", cap_start.journal_record.id, 1, cap_next, &cap_lease, nullptr,
                   &::record_v3_cases::graph_migration_capsule());

    // Child synthesis run.
    const auto synth_pub = ::record_v3_cases::child_synthesis_publication(false);
    seam_stage_pub(writer_codec, layout, "owner-golden", {}, 1, synth_pub);

    const MemoryV3LayoutAdapter s_layout(layout);
    const std::uint64_t         seam_owner  = *layout.find_owner(kSeamOwner);
    const std::uint64_t         run1        = *layout.find_run(seam_owner, "run-1");
    const std::uint64_t         lin1        = *layout.find_lineage(seam_owner, pub1.run_lineage->lineage_id());
    const RelationSubject       parent_subj{run1};
    const std::uint64_t         x1_run      = *layout.find_run(seam_owner, "x1");
    const std::uint64_t         cap_owner   = *layout.find_owner("capsule-owner");
    const std::uint64_t         cap_run     = *layout.find_run(cap_owner, "capsule-run");
    const std::uint64_t         gold_owner  = *layout.find_owner("owner-golden");
    const std::uint64_t         gold_run    = *layout.find_run(gold_owner, "run-golden");

    const V3LayoutReadScope read_scope(s_layout);
    const V3ScopedLayout    scoped_layout = read_scope.layout();

    // 1..3: segment readers.
    for (std::uint64_t seq = 1; seq <= 4; ++seq) {
        expect_run_segment_eq(read_v3_run_segment(scoped_layout, non_kept_env, run1, seq),
                              oracle_codec.read_run_segment(layout, run1, seq));
        expect_lineage_segment_eq(read_v3_lineage_segment(scoped_layout, non_kept_env, lin1, seq),
                                  oracle_codec.read_lineage_segment(layout, lin1, seq));
    }
    for (std::uint64_t seq : {std::uint64_t{0}, std::uint64_t{99}}) {
        try {
            (void)read_v3_run_segment(scoped_layout, non_kept_env, run1, seq);
            FAIL() << "expected StoredSegmentCorrupt";
        } catch (const StoredSegmentCorrupt& error) {
            EXPECT_EQ(error.reason(), CorruptReason::SegmentNotHeld);
        }
    }
    for (std::uint64_t seq = 1; seq <= 2; ++seq) {
        expect_relation_segment_eq(read_v3_relation_segment(scoped_layout, non_kept_env, parent_subj, seq),
                                   oracle_codec.read_relation_segment(layout, parent_subj, seq));
    }

    // 4..8: index readers (hits and misses).
    const auto eff_hit   = read_v3_by_effect_id(scoped_layout, non_kept_env, seam_owner, run1, "effect-one");
    const auto eff_oracl = oracle_codec.read_by_effect_id(layout, seam_owner, run1, "effect-one");
    ASSERT_TRUE(eff_hit.has_value() && eff_oracl.has_value());
    expect_run_segment_eq(*eff_hit, *eff_oracl);
    EXPECT_FALSE(read_v3_by_effect_id(scoped_layout, non_kept_env, seam_owner, run1, "no-such-effect").has_value());
    EXPECT_FALSE(oracle_codec.read_by_effect_id(layout, seam_owner, run1, "no-such-effect").has_value());

    const auto& synth_id  = synth_pub.child_synthesis_records.front().id();
    const auto  syn_hit   = read_v3_by_synthesis_head(scoped_layout, non_kept_env, gold_owner, gold_run, synth_id);
    const auto  syn_oracl = oracle_codec.read_by_synthesis_head(layout, gold_owner, gold_run, synth_id);
    ASSERT_TRUE(syn_hit.has_value() && syn_oracl.has_value());
    expect_run_segment_eq(*syn_hit, *syn_oracl);
    EXPECT_FALSE(read_v3_by_synthesis_head(scoped_layout, non_kept_env, gold_owner, gold_run, "no-such-synth").has_value());
    EXPECT_FALSE(oracle_codec.read_by_synthesis_head(layout, gold_owner, gold_run, "no-such-synth").has_value());

    const auto& cap_head_id = ::record_v3_cases::graph_migration_capsule().source_lineage_head_id();
    const auto  cap_hit     = read_v3_by_capsule(scoped_layout, non_kept_env, cap_owner, cap_run, cap_head_id);
    const auto  cap_oracl   = oracle_codec.read_by_capsule(layout, cap_owner, cap_run, cap_head_id);
    ASSERT_TRUE(cap_hit.has_value() && cap_oracl.has_value());
    expect_run_segment_eq(*cap_hit, *cap_oracl);
    EXPECT_FALSE(read_v3_by_capsule(scoped_layout, non_kept_env, cap_owner, cap_run, "no-such-head").has_value());
    EXPECT_FALSE(oracle_codec.read_by_capsule(layout, cap_owner, cap_run, "no-such-head").has_value());

    const auto gen_hit   = read_v3_generation_initial(scoped_layout, non_kept_env, seam_owner, lin1, 1);
    const auto gen_oracl = oracle_codec.read_generation_initial(layout, seam_owner, lin1, 1);
    ASSERT_TRUE(gen_hit.has_value() && gen_oracl.has_value());
    expect_run_segment_eq(*gen_hit, *gen_oracl);
    EXPECT_FALSE(read_v3_generation_initial(scoped_layout, non_kept_env, seam_owner, lin1, 99).has_value());
    EXPECT_FALSE(oracle_codec.read_generation_initial(layout, seam_owner, lin1, 99).has_value());

    const auto ch_hit   = read_v3_by_child(scoped_layout, non_kept_env, seam_owner, parent_subj, x1_run);
    const auto ch_oracl = oracle_codec.read_by_child(layout, seam_owner, parent_subj, x1_run);
    ASSERT_TRUE(ch_hit.has_value() && ch_oracl.has_value());
    expect_relation_segment_eq(*ch_hit, *ch_oracl);
    EXPECT_FALSE(read_v3_by_child(scoped_layout, non_kept_env, seam_owner, parent_subj, run1).has_value());
    EXPECT_FALSE(oracle_codec.read_by_child(layout, seam_owner, parent_subj, run1).has_value());

    // 9..11: stream replays.
    const auto v3_run_stream = replay_v3_run_stream(scoped_layout, non_kept_env, run1);
    const auto or_run_stream = oracle_codec.replay_run_stream(layout, run1);
    ASSERT_EQ(v3_run_stream.size(), or_run_stream.size());
    ASSERT_EQ(v3_run_stream.size(), 4u);
    for (std::size_t i = 0; i < v3_run_stream.size(); ++i) {
        expect_run_segment_eq(v3_run_stream[i], or_run_stream[i]);
    }

    const auto v3_lin_stream = replay_v3_lineage_stream(scoped_layout, non_kept_env, lin1);
    const auto or_lin_stream = oracle_codec.replay_lineage_stream(layout, lin1);
    ASSERT_EQ(v3_lin_stream.size(), or_lin_stream.size());
    ASSERT_EQ(v3_lin_stream.size(), 4u);
    for (std::size_t i = 0; i < v3_lin_stream.size(); ++i) {
        expect_lineage_segment_eq(v3_lin_stream[i], or_lin_stream[i]);
    }

    const auto v3_rel_stream = replay_v3_relation_stream(scoped_layout, non_kept_env, parent_subj);
    const auto or_rel_stream = oracle_codec.replay_relation_stream(layout, parent_subj);
    ASSERT_EQ(v3_rel_stream.size(), or_rel_stream.size());
    ASSERT_EQ(v3_rel_stream.size(), 2u);
    for (std::size_t i = 0; i < v3_rel_stream.size(); ++i) {
        expect_relation_segment_eq(v3_rel_stream[i], or_rel_stream[i]);
    }

    // Disabling kept_owner prevents kept-scope state or statistics from being recorded.
    const ScopeStats n_stats = non_kept_codec.scope_stats();
    EXPECT_EQ(std::tie(n_stats.checks, n_stats.kept, n_stats.cold),
              (std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>{0, 0, 0}));
    EXPECT_TRUE(non_kept_codec.kept_streams().empty());

    // With kept_owner installed, reading the head segment warms kept_streams and a repeat head read hits kept.
    (void)read_v3_run_segment(scoped_layout, kept_env, run1, 4);
    const ScopeStats first_kept = kept_codec.scope_stats();
    EXPECT_FALSE(kept_codec.kept_streams().empty());
    EXPECT_EQ(first_kept.kept, 0u);
    EXPECT_GE(first_kept.cold, 1u);

    (void)read_v3_run_segment(scoped_layout, kept_env, run1, 4);
    const ScopeStats second_kept = kept_codec.scope_stats();
    EXPECT_GT(second_kept.kept, first_kept.kept);
}

TEST(SqliteV3Seam, SharedV3ReaderAndV3ReadsMatchMemoryWrappers) {
    auto config = record_v3::schema_data().configuration;
    config.restart_frame_k = 2;

    MemoryV3Storage storage(config, LayoutOptions{3}, KeptScopeOptions{static_cast<std::size_t>(config.kept_scopes_budget_bytes)});

    auto pub1 = seam_first_pub("run-1", seam_parent_budget(), 10);
    seam_attach_fork_migration(pub1);
    seam_attach_initial_lineage(pub1);
    const auto lease1 = seam_lease_for(pub1, "holder-1");
    seam_stage_pub(storage.codec(), storage.layout(), kSeamOwner, {}, 1, pub1, nullptr, &lease1);

    auto pub2 = seam_next_pub(pub1, 20);
    seam_attach_same_generation_lineage(pub2, *pub1.run_lineage);
    pub2.commands = {seam_command_for(1)};
    seam_stage_pub(storage.codec(), storage.layout(), kSeamOwner, pub1.journal_record.id, 1, pub2, &lease1, &lease1);

    auto pub3 = seam_next_pub(pub2, 30);
    seam_attach_same_generation_lineage(pub3, *pub2.run_lineage);
    pub3.context_publication = seam_context_pub_for_run1();
    pub3.hook_outbox_entries = {seam_hook_entry(kSeamOwner, "run-1")};
    seam_stage_pub(storage.codec(), storage.layout(), kSeamOwner, pub2.journal_record.id, 1, pub3, &lease1, &lease1);

    auto pub4 = seam_interrupted_effect_pub(pub3, "effect-one", 40);
    seam_attach_same_generation_lineage(pub4, *pub3.run_lineage);
    seam_stage_pub(storage.codec(), storage.layout(), kSeamOwner, pub3.journal_record.id, 1, pub4, &lease1, &lease1);

    // Two children: x1 updated to Cancelled, x2 inserted as Dispatched so open_only=true filters to 1 row.
    const auto x1_child    = seam_child_record("x1", seam_leaf_grant(), "run-1", 1, ProgramChildState::Publishing);
    const auto row1        = ProgramChildRelation::create(ProgramChildRelationData{kSeamOwner, "run-1", 0, x1_child, 1});
    const auto res_x1      = transition::child_permanent_reservation(seam_leaf_grant());
    ASSERT_TRUE(res_x1.has_value());
    auto head1_data             = ProgramChildRelationHead::empty(kSeamOwner, "run-1").data();
    head1_data.epoch            = 1;
    head1_data.count            = 1;
    head1_data.open_count       = 1;
    head1_data.committed_budget = *res_x1;
    const auto                   head1 = ProgramChildRelationHead::create(std::move(head1_data));
    const transition::RunRefRead parent_read{"run-1", pub4.journal_record.sequence,
                                             pub4.run_record.continuation().fence, pub4.journal_record.id};
    seam_stage_relation(storage.codec(), storage.layout(), RelationWrite{kSeamOwner, row1, head1, std::nullopt, parent_read});

    auto x1_done            = x1_child;
    x1_done.state           = ProgramChildState::Cancelled;
    x1_done.terminal_result = ::record_v3_cases::relation_child_result("x1", ProgramTerminalStatus::Cancelled);
    const auto row2         = ProgramChildRelation::create(ProgramChildRelationData{kSeamOwner, "run-1", 0, x1_done, 2});
    auto       head2_data   = head1.data();
    head2_data.epoch        = 2;
    head2_data.open_count   = 0;
    const auto head2        = ProgramChildRelationHead::create(std::move(head2_data));
    seam_stage_relation(storage.codec(), storage.layout(), RelationWrite{kSeamOwner, row2, head2, head1, parent_read});

    const auto x2_child    = seam_child_record("x2", seam_leaf_grant(), "run-1", 1, ProgramChildState::Dispatched);
    const auto row3        = ProgramChildRelation::create(ProgramChildRelationData{kSeamOwner, "run-1", 1, x2_child, 1});
    const auto res_total   = transition::add_permanent_budget(*res_x1, *res_x1);
    ASSERT_TRUE(res_total.has_value());
    auto head3_data             = head2.data();
    head3_data.epoch            = 3;
    head3_data.count            = 2;
    head3_data.open_count       = 1;
    head3_data.committed_budget = *res_total;
    const auto head3            = ProgramChildRelationHead::create(std::move(head3_data));
    seam_stage_relation(storage.codec(), storage.layout(), RelationWrite{kSeamOwner, row3, head3, head2, parent_read});

    const auto cap_start = seam_first_pub_for_owner("capsule-owner", "capsule-run", seam_parent_budget(), 10);
    const auto cap_lease = seam_lease_for(cap_start, "cap-holder");
    seam_stage_pub(storage.codec(), storage.layout(), "capsule-owner", {}, 1, cap_start, nullptr, &cap_lease);
    const auto cap_next = seam_next_pub(cap_start, 20);
    seam_stage_pub(storage.codec(), storage.layout(), "capsule-owner", cap_start.journal_record.id, 1, cap_next,
                   &cap_lease, nullptr, &::record_v3_cases::graph_migration_capsule());

    const auto synth_pub = ::record_v3_cases::child_synthesis_publication(false);
    seam_stage_pub(storage.codec(), storage.layout(), "owner-golden", {}, 1, synth_pub);

    const MemoryV3LayoutAdapter s_layout(storage.layout());
    const V3CodecEnv            env = make_v3_codec_env(storage.codec());
    const V3Reader              v3_reader(env, s_layout);
    const MemoryV3Reader        mem_reader(storage);

    const std::string& lin_id  = pub1.run_lineage->lineage_id();
    const std::string& head_id = pub4.run_lineage->id();
    const std::string& cap_hid = ::record_v3_cases::graph_migration_capsule().source_lineage_head_id();

    // All 23 V3Reader queries compared against MemoryV3Reader.
    {
        const auto a = v3_reader.run_publication_head(kSeamOwner, "run-1");
        const auto b = mem_reader.run_publication_head(kSeamOwner, "run-1");
        ASSERT_TRUE(a.has_value() && b.has_value());
        EXPECT_EQ(a->run_record.serialize_canonical(), b->run_record.serialize_canonical());
        EXPECT_EQ(a->journal_record.serialize_canonical(), b->journal_record.serialize_canonical());
        EXPECT_FALSE(v3_reader.run_publication_head(kSeamOwner, "missing").has_value());
    }
    {
        const auto a = v3_reader.command_publication_head(kSeamOwner, "run-1");
        const auto b = mem_reader.command_publication_head(kSeamOwner, "run-1");
        ASSERT_TRUE(a.has_value() && b.has_value());
        EXPECT_EQ(a->run_record.serialize_canonical(), b->run_record.serialize_canonical());
        EXPECT_EQ(a->journal_record.serialize_canonical(), b->journal_record.serialize_canonical());
        ASSERT_TRUE(a->latest_command.has_value() && b->latest_command.has_value());
        EXPECT_EQ(a->latest_command->serialize_canonical(), b->latest_command->serialize_canonical());
    }
    {
        const auto a = v3_reader.run(kSeamOwner, "run-1");
        const auto b = mem_reader.run(kSeamOwner, "run-1");
        ASSERT_TRUE(a.has_value() && b.has_value());
        EXPECT_EQ(a->serialize_canonical(), b->serialize_canonical());
    }
    {
        const auto a = v3_reader.latest(kSeamOwner, "run-1");
        const auto b = mem_reader.latest(kSeamOwner, "run-1");
        ASSERT_TRUE(a.has_value() && b.has_value());
        EXPECT_EQ(a->serialize_canonical(), b->serialize_canonical());
    }
    for (std::uint64_t after : {std::uint64_t{0}, std::uint64_t{1}}) {
        const auto a_ev = v3_reader.events(kSeamOwner, "run-1", after);
        const auto b_ev = mem_reader.events(kSeamOwner, "run-1", after);
        ASSERT_EQ(a_ev.size(), b_ev.size());
        ASSERT_FALSE(a_ev.empty());
        for (std::size_t i = 0; i < a_ev.size(); ++i) EXPECT_EQ(a_ev[i].serialize_canonical(), b_ev[i].serialize_canonical());
    }
    {
        const auto a_ef0 = v3_reader.effects(kSeamOwner, "run-1", 0);
        const auto b_ef0 = mem_reader.effects(kSeamOwner, "run-1", 0);
        ASSERT_EQ(a_ef0.size(), b_ef0.size());
        ASSERT_EQ(a_ef0.size(), 1u);
        EXPECT_EQ(a_ef0[0].serialize_canonical(), b_ef0[0].serialize_canonical());
        EXPECT_TRUE(v3_reader.effects(kSeamOwner, "run-1", 1).empty());
        EXPECT_TRUE(mem_reader.effects(kSeamOwner, "run-1", 1).empty());
    }
    {
        const auto a_cm0 = v3_reader.javascript_commands(kSeamOwner, "run-1", 0);
        const auto b_cm0 = mem_reader.javascript_commands(kSeamOwner, "run-1", 0);
        ASSERT_EQ(a_cm0.size(), b_cm0.size());
        ASSERT_EQ(a_cm0.size(), 1u);
        EXPECT_EQ(a_cm0[0].serialize_canonical(), b_cm0[0].serialize_canonical());
        EXPECT_TRUE(v3_reader.javascript_commands(kSeamOwner, "run-1", 1).empty());
        EXPECT_TRUE(mem_reader.javascript_commands(kSeamOwner, "run-1", 1).empty());
    }
    {
        const auto a_ctx = v3_reader.context_publications(kSeamOwner, "run-1", 0);
        const auto b_ctx = mem_reader.context_publications(kSeamOwner, "run-1", 0);
        ASSERT_EQ(a_ctx.size(), b_ctx.size());
        ASSERT_EQ(a_ctx.size(), 1u);
        expect_context_pub_eq(a_ctx[0], b_ctx[0]);
        EXPECT_TRUE(v3_reader.context_publications(kSeamOwner, "run-1", 1).empty());
        EXPECT_TRUE(mem_reader.context_publications(kSeamOwner, "run-1", 1).empty());
    }
    {
        const auto a_syn = v3_reader.child_syntheses("owner-golden", "run-golden");
        const auto b_syn = mem_reader.child_syntheses("owner-golden", "run-golden");
        ASSERT_EQ(a_syn.size(), b_syn.size());
        ASSERT_EQ(a_syn.size(), 1u);
        EXPECT_EQ(a_syn[0].serialize_canonical(), b_syn[0].serialize_canonical());
        EXPECT_TRUE(v3_reader.child_syntheses(kSeamOwner, "run-1").empty());
    }
    {
        const auto a_hk = v3_reader.hook_outbox_entries(kSeamOwner, "run-1");
        const auto b_hk = mem_reader.hook_outbox_entries(kSeamOwner, "run-1");
        ASSERT_EQ(a_hk.size(), b_hk.size());
        ASSERT_EQ(a_hk.size(), 1u);
        EXPECT_EQ(a_hk[0].serialize_canonical(), b_hk[0].serialize_canonical());
    }
    {
        const auto a_mp = v3_reader.migration_plan(kSeamOwner, "run-1");
        const auto b_mp = mem_reader.migration_plan(kSeamOwner, "run-1");
        ASSERT_TRUE(a_mp.has_value() && b_mp.has_value());
        EXPECT_EQ(a_mp->serialize_canonical(), b_mp->serialize_canonical());
    }
    {
        const auto a_lin = v3_reader.lineage(kSeamOwner, lin_id);
        const auto b_lin = mem_reader.lineage(kSeamOwner, lin_id);
        ASSERT_TRUE(a_lin.has_value() && b_lin.has_value());
        EXPECT_EQ(a_lin->serialize_canonical(), b_lin->serialize_canonical());

        const auto a_rlin = v3_reader.run_lineage(kSeamOwner, "run-1");
        const auto b_rlin = mem_reader.run_lineage(kSeamOwner, "run-1");
        ASSERT_TRUE(a_rlin.has_value() && b_rlin.has_value());
        EXPECT_EQ(a_rlin->serialize_canonical(), b_rlin->serialize_canonical());

        const auto a_lhd = v3_reader.lineage_head(kSeamOwner, lin_id, head_id);
        const auto b_lhd = mem_reader.lineage_head(kSeamOwner, lin_id, head_id);
        ASSERT_TRUE(a_lhd.has_value() && b_lhd.has_value());
        EXPECT_EQ(a_lhd->serialize_canonical(), b_lhd->serialize_canonical());
        EXPECT_FALSE(v3_reader.lineage_head(kSeamOwner, lin_id, "wrong-head").has_value());
        EXPECT_FALSE(mem_reader.lineage_head(kSeamOwner, lin_id, "wrong-head").has_value());
    }
    {
        const auto a_gen = v3_reader.generation(kSeamOwner, lin_id, 1);
        const auto b_gen = mem_reader.generation(kSeamOwner, lin_id, 1);
        ASSERT_TRUE(a_gen.has_value() && b_gen.has_value());
        EXPECT_EQ(a_gen->serialize_canonical(), b_gen->serialize_canonical());
        EXPECT_FALSE(v3_reader.generation(kSeamOwner, lin_id, 99).has_value());

        const auto a_init = v3_reader.generation_initial_publication(kSeamOwner, lin_id, 1);
        const auto b_init = mem_reader.generation_initial_publication(kSeamOwner, lin_id, 1);
        ASSERT_TRUE(a_init.has_value() && b_init.has_value());
        EXPECT_EQ(a_init->serialize_canonical(), b_init->serialize_canonical());
        EXPECT_FALSE(v3_reader.generation_initial_publication(kSeamOwner, lin_id, 99).has_value());
    }
    {
        const auto a_cap = v3_reader.graph_migration_capsule("capsule-owner", "capsule-run", cap_hid);
        const auto b_cap = mem_reader.graph_migration_capsule("capsule-owner", "capsule-run", cap_hid);
        ASSERT_TRUE(a_cap.has_value() && b_cap.has_value());
        EXPECT_EQ(a_cap->serialize_canonical(), b_cap->serialize_canonical());
        EXPECT_FALSE(v3_reader.graph_migration_capsule("capsule-owner", "capsule-run", "missing").has_value());
    }
    {
        const auto a_lease = v3_reader.execution_lease(kSeamOwner, "run-1");
        const auto b_lease = mem_reader.execution_lease(kSeamOwner, "run-1");
        ASSERT_TRUE(a_lease.has_value() && b_lease.has_value());
        EXPECT_EQ(a_lease->serialize_canonical(), b_lease->serialize_canonical());
    }
    {
        const auto a_rh = v3_reader.child_relation_head(kSeamOwner, "run-1");
        const auto b_rh = mem_reader.child_relation_head(kSeamOwner, "run-1");
        ASSERT_TRUE(a_rh.has_value() && b_rh.has_value());
        EXPECT_EQ(a_rh->serialize_canonical(), b_rh->serialize_canonical());

        const auto a_r1 = v3_reader.child_relation(kSeamOwner, "run-1", "x1");
        const auto b_r1 = mem_reader.child_relation(kSeamOwner, "run-1", "x1");
        ASSERT_TRUE(a_r1.has_value() && b_r1.has_value());
        EXPECT_EQ(a_r1->serialize_canonical(), b_r1->serialize_canonical());
        EXPECT_FALSE(v3_reader.child_relation(kSeamOwner, "run-1", "missing").has_value());

        const auto a_all = v3_reader.child_relations(kSeamOwner, "run-1", /*open_only=*/false);
        const auto b_all = mem_reader.child_relations(kSeamOwner, "run-1", /*open_only=*/false);
        ASSERT_EQ(a_all.size(), b_all.size());
        ASSERT_EQ(a_all.size(), 2u);
        for (std::size_t i = 0; i < a_all.size(); ++i) EXPECT_EQ(a_all[i].serialize_canonical(), b_all[i].serialize_canonical());

        const auto a_open = v3_reader.child_relations(kSeamOwner, "run-1", /*open_only=*/true);
        const auto b_open = mem_reader.child_relations(kSeamOwner, "run-1", /*open_only=*/true);
        ASSERT_EQ(a_open.size(), b_open.size());
        ASSERT_EQ(a_open.size(), 1u);
        EXPECT_EQ(a_open[0].serialize_canonical(), b_open[0].serialize_canonical());
    }
    {
        EXPECT_EQ(v3_reader.writer_is_stale(kSeamOwner, "run-1", 0), mem_reader.writer_is_stale(kSeamOwner, "run-1", 0));
        EXPECT_EQ(v3_reader.writer_is_stale(kSeamOwner, "run-1", 1), mem_reader.writer_is_stale(kSeamOwner, "run-1", 1));
        EXPECT_TRUE(v3_reader.writer_is_stale(kSeamOwner, "run-1", 0));
        EXPECT_FALSE(v3_reader.writer_is_stale(kSeamOwner, "run-1", 1));

        const auto a_head = v3_reader.current_run(kSeamOwner, "run-1", pub4.journal_record.id, true);
        const auto b_head = mem_reader.current_run(kSeamOwner, "run-1", pub4.journal_record.id, true);
        ASSERT_TRUE(a_head.has_value() && b_head.has_value());
        EXPECT_FALSE(a_head->last_publication_bytes.empty());
        ASSERT_TRUE(a_head->migration_plan.has_value());
        expect_current_run_eq(*a_head, *b_head);

        const auto a_noplan = v3_reader.current_run(kSeamOwner, "run-1", pub1.journal_record.id, false);
        const auto b_noplan = mem_reader.current_run(kSeamOwner, "run-1", pub1.journal_record.id, false);
        ASSERT_TRUE(a_noplan.has_value() && b_noplan.has_value());
        EXPECT_TRUE(a_noplan->last_publication_bytes.empty());
        EXPECT_FALSE(a_noplan->migration_plan.has_value());
        expect_current_run_eq(*a_noplan, *b_noplan);

        EXPECT_FALSE(v3_reader.current_run(kSeamOwner, "missing", pub4.journal_record.id, true).has_value());
    }

    // All 15 V3Reads overrides compared against MemoryV3Reads.
    {
        using Lock = transition::TransitionReads::Lock;
        V3Reads      v3_reads(env, s_layout, kSeamOwner);
        MemoryV3Reads mem_reads(storage, kSeamOwner);
        V3Reads      cap_v3_reads(env, s_layout, "capsule-owner");
        MemoryV3Reads cap_mem_reads(storage, "capsule-owner");
        V3Reads      gold_v3_reads(env, s_layout, "owner-golden");
        MemoryV3Reads gold_mem_reads(storage, "owner-golden");

        const auto a_cap = cap_v3_reads.graph_migration_capsule("capsule-run", cap_hid);
        const auto b_cap = cap_mem_reads.graph_migration_capsule("capsule-run", cap_hid);
        ASSERT_TRUE(a_cap.has_value() && b_cap.has_value());
        EXPECT_EQ(a_cap->serialize_canonical(), b_cap->serialize_canonical());
        EXPECT_FALSE(cap_v3_reads.graph_migration_capsule("capsule-run", "missing").has_value());

        EXPECT_TRUE(v3_reads.effect_id_published("run-1", "effect-one"));
        EXPECT_EQ(v3_reads.effect_id_published("run-1", "effect-one"),
                  mem_reads.effect_id_published("run-1", "effect-one"));
        EXPECT_FALSE(v3_reads.effect_id_published("run-1", "no-such-effect"));
        EXPECT_EQ(v3_reads.effect_id_published("run-1", "no-such-effect"),
                  mem_reads.effect_id_published("run-1", "no-such-effect"));

        const auto  a_cmd1 = v3_reads.command_log("run-1");
        const auto  a_cmd2 = v3_reads.command_log("run-1");
        const auto  b_cmd  = mem_reads.command_log("run-1");
        EXPECT_EQ(&a_cmd1.get(), &a_cmd2.get());
        ASSERT_EQ(a_cmd1.get().size(), b_cmd.get().size());
        ASSERT_EQ(a_cmd1.get().size(), 1u);
        EXPECT_EQ(a_cmd1.get()[0].serialize_canonical(), b_cmd.get()[0].serialize_canonical());

        const auto a_lcmd = v3_reads.latest_command("run-1");
        const auto b_lcmd = mem_reads.latest_command("run-1");
        ASSERT_TRUE(a_lcmd.has_value() && b_lcmd.has_value());
        EXPECT_EQ(a_lcmd->serialize_canonical(), b_lcmd->serialize_canonical());

        for (Lock lock : {Lock::None, Lock::Update}) {
            const auto a_run = v3_reads.run_record("run-1", lock);
            const auto b_run = mem_reads.run_record("run-1", lock);
            ASSERT_TRUE(a_run.has_value() && b_run.has_value());
            EXPECT_EQ(a_run->serialize_canonical(), b_run->serialize_canonical());

            const auto a_lin = v3_reads.lineage_head(lin_id, lock);
            const auto b_lin = mem_reads.lineage_head(lin_id, lock);
            ASSERT_TRUE(a_lin.has_value() && b_lin.has_value());
            EXPECT_EQ(a_lin->serialize_canonical(), b_lin->serialize_canonical());

            const auto a_jr = v3_reads.journal_record("run-1", lock);
            const auto b_jr = mem_reads.journal_record("run-1", lock);
            ASSERT_TRUE(a_jr.has_value() && b_jr.has_value());
            EXPECT_EQ(a_jr->serialize_canonical(), b_jr->serialize_canonical());

            const auto a_rh = v3_reads.relation_head("run-1", lock);
            const auto b_rh = mem_reads.relation_head("run-1", lock);
            ASSERT_TRUE(a_rh.has_value() && b_rh.has_value());
            EXPECT_EQ(a_rh->serialize_canonical(), b_rh->serialize_canonical());

            const auto a_rr = v3_reads.relation_row("run-1", "x2", lock);
            const auto b_rr = mem_reads.relation_row("run-1", "x2", lock);
            ASSERT_TRUE(a_rr.has_value() && b_rr.has_value());
            EXPECT_EQ(a_rr->serialize_canonical(), b_rr->serialize_canonical());
            EXPECT_FALSE(v3_reads.relation_row("run-1", "missing", lock).has_value());
        }

        const auto a_gen = v3_reads.generation(lin_id, 1);
        const auto b_gen = mem_reads.generation(lin_id, 1);
        ASSERT_TRUE(a_gen.has_value() && b_gen.has_value());
        EXPECT_EQ(a_gen->serialize_canonical(), b_gen->serialize_canonical());
        EXPECT_FALSE(v3_reads.generation(lin_id, 99).has_value());

        EXPECT_EQ(v3_reads.run_lineage_id("run-1"), mem_reads.run_lineage_id("run-1"));
        EXPECT_EQ(v3_reads.run_lineage_id("run-1"), std::optional<std::string>(lin_id));

        const auto a_ctx1 = v3_reads.context_history("run-1");
        const auto a_ctx2 = v3_reads.context_history("run-1");
        const auto b_ctx  = mem_reads.context_history("run-1");
        EXPECT_EQ(&a_ctx1.get(), &a_ctx2.get());
        ASSERT_EQ(a_ctx1.get().size(), b_ctx.get().size());
        ASSERT_EQ(a_ctx1.get().size(), 1u);
        expect_context_pub_eq(a_ctx1.get()[0], b_ctx.get()[0]);
        EXPECT_EQ(v3_reads.context_history_is_intact(a_ctx1.get()),
                  mem_reads.context_history_is_intact(b_ctx.get()));
        EXPECT_TRUE(v3_reads.context_history_is_intact(a_ctx1.get()));
        EXPECT_EQ(v3_reads.context_history_is_intact(std::vector<ProgramContextPublication>{}),
                  mem_reads.context_history_is_intact(std::vector<ProgramContextPublication>{}));

        const auto a_syn = gold_v3_reads.synthesis_heads("run-golden");
        const auto b_syn = gold_mem_reads.synthesis_heads("run-golden");
        ASSERT_EQ(a_syn.get().size(), b_syn.get().size());
        ASSERT_EQ(a_syn.get().size(), 1u);
        EXPECT_EQ(a_syn.get()[0].serialize_canonical(), b_syn.get()[0].serialize_canonical());

        const auto a_hk = v3_reads.hook_heads("run-1", pub4.run_record);
        const auto b_hk = mem_reads.hook_heads("run-1", pub4.run_record);
        ASSERT_EQ(a_hk.get().size(), b_hk.get().size());
        ASSERT_EQ(a_hk.get().size(), 1u);
        EXPECT_EQ(a_hk.get()[0].serialize_canonical(), b_hk.get()[0].serialize_canonical());
    }

    // Takeover ends the lease, bumps the fence, and leaves a head without publication bytes.
    const auto takeover = transition::prepare_takeover(
        kSeamOwner, "run-1", pub4.journal_record.id, pub4.run_record.continuation().fence,
        pub4.run_record, pub4.journal_record, pub4.run_lineage);
    ASSERT_TRUE(takeover.has_value());
    seam_stage_takeover(storage.codec(), storage.layout(),
                        TakeoverWrite{kSeamOwner, pub4.journal_record.id, pub4.run_record.continuation().fence,
                                      *takeover, &lease1});

    EXPECT_FALSE(v3_reader.execution_lease(kSeamOwner, "run-1").has_value());
    EXPECT_FALSE(mem_reader.execution_lease(kSeamOwner, "run-1").has_value());
    EXPECT_EQ(v3_reader.writer_is_stale(kSeamOwner, "run-1", 1),
              mem_reader.writer_is_stale(kSeamOwner, "run-1", 1));
    EXPECT_EQ(v3_reader.writer_is_stale(kSeamOwner, "run-1", 2),
              mem_reader.writer_is_stale(kSeamOwner, "run-1", 2));
    EXPECT_TRUE(v3_reader.writer_is_stale(kSeamOwner, "run-1", 1));
    EXPECT_FALSE(v3_reader.writer_is_stale(kSeamOwner, "run-1", 2));

    const auto taken_latest = v3_reader.latest(kSeamOwner, "run-1");
    ASSERT_TRUE(taken_latest.has_value());
    const auto a_taken = v3_reader.current_run(kSeamOwner, "run-1", taken_latest->id, true);
    const auto b_taken = mem_reader.current_run(kSeamOwner, "run-1", taken_latest->id, true);
    ASSERT_TRUE(a_taken.has_value() && b_taken.has_value());
    EXPECT_TRUE(a_taken->last_publication_bytes.empty());
    EXPECT_FALSE(a_taken->lease.has_value());
    expect_current_run_eq(*a_taken, *b_taken);
}

}  // namespace
}  // namespace neograph::program::detail::memory_v3

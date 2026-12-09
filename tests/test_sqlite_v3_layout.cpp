#include "fixtures/memory_v3_reads_fixtures.h"
#include "fixtures/unique_temp_dir.h"

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "sha256.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_store_shadow.h"
#include "sqlite_v3_writer.h"
#include "transition_validator.h"

#include <neograph/program/sqlite_transition_store.h>

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3 {
namespace {

namespace mv3 = neograph::program::detail::memory_v3;
namespace rv3 = neograph::program::detail::record_v3;

constexpr std::string_view kOwnerA = "owner-layout-a";
constexpr std::string_view kOwnerB = "owner-layout-b";

std::string hex_digest(char fill) {
    return "sha256:" + std::string(64, fill);
}

RunBudget parent_budget() {
    return {100000, 1000, 1000, 4, 100, 100, 4, 3, 8};
}

RunBudget child_grant() {
    return {100, 10, 10, 1, 5, 5, 0, 0, 0};
}

struct MemorySqliteDb {
    sqlite3* db = nullptr;

    MemorySqliteDb() {
        if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
            const std::string msg = db ? sqlite3_errmsg(db) : "sqlite3_open_v2 failed";
            if (db) sqlite3_close(db);
            db = nullptr;
            throw std::runtime_error(msg);
        }
        exec(schema::kEnableForeignKeysSql);
        for (const auto stmt : schema::kCreateTableStatements) {
            exec(stmt);
        }
        for (const auto stmt : schema::kCreateIndexStatements) {
            exec(stmt);
        }
    }

    ~MemorySqliteDb() {
        if (db) sqlite3_close(db);
    }

    MemorySqliteDb(const MemorySqliteDb&)            = delete;
    MemorySqliteDb& operator=(const MemorySqliteDb&) = delete;

    void exec(std::string_view sql) const {
        char* err = nullptr;
        const std::string copy(sql);
        if (sqlite3_exec(db, copy.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
            const std::string msg = err ? err : sqlite3_errmsg(db);
            sqlite3_free(err);
            throw std::runtime_error(msg);
        }
    }

    int count_rows(std::string_view table_name) const {
        const std::string sql = "SELECT COUNT(*) FROM " + std::string(table_name) + ";";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        int count = 0;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            count = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
        return count;
    }
};

struct RecordingCommitAction final : mv3::CommitAction {
    explicit RecordingCommitAction(std::atomic<int>& counter) : counter_(&counter) {}
    void run() const noexcept override { counter_->fetch_add(1, std::memory_order_relaxed); }
    std::atomic<int>* counter_;
};

ProgramEvent make_event(const std::string& run_id, std::uint64_t sequence, ProgramEventKind kind,
                        ProgramEventPayload payload, std::int64_t time) {
    ProgramEvent ev;
    ev.sequence           = sequence;
    ev.timestamp_ms       = time;
    ev.run_id             = run_id;
    ev.program_version_id = hex_digest('1');
    ev.bundle_id          = hex_digest('2');
    ev.operation_id       = "root";
    ev.core_generation_id = hex_digest('4');
    ev.core_run_id        = program_root_core_thread_id(run_id, hex_digest('4'));
    ev.trace_id           = "trace-" + run_id;
    ev.kind               = kind;
    ev.payload            = std::move(payload);
    ev.attempt            = 1;
    return ProgramEvent::create(std::move(ev));
}

ProgramRunRecordData copy_run_data(const ProgramRunRecord& run) {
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

ProgramExecutionLease make_lease(const ProgramTransitionPublication& pub, std::string holder_id) {
    const auto& run = pub.run_record;
    return ProgramExecutionLease(ProgramExecutionLeaseData{
        run.owner_scope(), run.run_id(), run.continuation().attempt, run.program_version_id(), run.bundle_id(),
        "main", hex_digest('4'), program_root_core_thread_id(run.run_id(), hex_digest('4')), std::move(holder_id),
        run.updated_at_ms(), run.updated_at_ms() + static_cast<std::int64_t>(run.remaining_budget().wall_time_ms)});
}

ProgramJavaScriptCommandJournalEntry make_command(std::uint64_t sequence) {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence, hex_digest('2'), 1, JavaScriptCommand::call_core("journal:golden", "main", json{{"input", 1}}),
        hex_digest('8'), std::nullopt});
}

ProgramPendingEffect make_pending_effect(std::string effect_id) {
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

ProgramTransitionPublication make_first_pub(std::string_view owner_scope, const std::string& run_id,
                                            std::int64_t time,
                                            std::optional<std::string> logical_run_id = std::nullopt) {
    const auto granted = parent_budget();
    auto journal = ProgramJournalRecord::create(
        {{}, run_id, hex_digest('1'), hex_digest('2'), 1, {"root", ContinuationState::Running, 1}, granted, {},
         std::nullopt, time});
    RunInvocation invocation;
    invocation.owner_scope        = std::string(owner_scope);
    invocation.agent_id           = "agent-a";
    invocation.program_version_id = hex_digest('1');
    invocation.run_id             = run_id;
    invocation.budget             = granted;
    invocation.input              = json{{"input", 1}};
    invocation.message_sequence   = 1;
    invocation.idempotency_key    = "idem-" + run_id;
    invocation.correlation_id     = "trace-" + run_id;

    ProgramRunRecordData data;
    data.owner_scope                      = std::string(owner_scope);
    data.run_id                           = run_id;
    if (logical_run_id) data.logical_run_id = std::move(*logical_run_id);
    data.program_version_id               = hex_digest('1');
    data.bundle_id                        = hex_digest('2');
    data.binding_fingerprint              = hex_digest('3');
    data.recorded_binding_set_fingerprint = hex_digest('4');
    data.invocation                       = std::move(invocation);
    data.continuation                     = journal.continuation;
    data.remaining_budget                 = granted;
    data.journal_head                     = journal.id;
    data.event_sequence                   = 1;
    data.created_at_ms                    = time;
    data.updated_at_ms                    = time;
    auto run                              = ProgramRunRecord::create(std::move(data));
    return {std::move(run), std::move(journal),
            {make_event(run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{granted}, time)}, {}};
}

ProgramTransitionPublication make_next_pub(const ProgramTransitionPublication& previous, std::int64_t time) {
    const auto& prev = previous.run_record;
    auto journal = ProgramJournalRecord::create(
        {previous.journal_record.id, prev.run_id(), hex_digest('1'), hex_digest('2'),
         previous.journal_record.sequence + 1, prev.continuation(), prev.remaining_budget(),
         previous.journal_record.inflight_reservation, previous.journal_record.core_checkpoint, time});
    auto data          = copy_run_data(prev);
    data.journal_head  = journal.id;
    data.updated_at_ms = time;
    return {ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
}

void attach_initial_lineage(ProgramTransitionPublication& pub) {
    const auto& run        = pub.run_record;
    const auto  lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms()});
    auto lineage = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(), run.journal_head(),
        pub.journal_record.remaining_budget, pub.journal_record.inflight_reservation, std::nullopt,
        run.created_at_ms(), run.updated_at_ms()});
    pub.run_generation = std::move(generation);
    pub.run_lineage    = std::move(lineage);
}

void attach_same_generation_lineage(ProgramTransitionPublication& pub, const ProgramRunLineage& prev) {
    const auto& run = pub.run_record;
    pub.run_generation.reset();
    pub.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        prev.owner_scope(), prev.lineage_id(), prev.root_run_id(), prev.active_generation(),
        prev.active_generation_id(), run.id(), run.journal_head(), pub.journal_record.remaining_budget,
        pub.journal_record.inflight_reservation, prev.id(), prev.created_at_ms(), run.updated_at_ms()});
}

void attach_successor_generation(ProgramTransitionPublication& pub, const ProgramRunLineage& prev,
                                 std::string_view source_run_id) {
    const auto& run = pub.run_record;
    ProgramReplacementReceiptData receipt;
    receipt.owner_scope                  = run.owner_scope();
    receipt.lineage_id                   = prev.lineage_id();
    receipt.source_generation            = prev.active_generation();
    receipt.source_generation_id         = prev.active_generation_id();
    receipt.source_lineage_head_id       = prev.id();
    receipt.source_run_id                = std::string(source_run_id);
    receipt.source_run_record_id         = prev.active_run_record_id();
    receipt.source_journal_head          = prev.active_journal_head();
    receipt.source_program_version_id    = run.program_version_id();
    receipt.source_bundle_id             = run.bundle_id();
    receipt.checkpoint_coordinate_id     = hex_digest('8');
    receipt.checkpoint_entry_id          = hex_digest('9');
    receipt.handoff_value_identity       = hex_digest('a');
    receipt.target_generation            = prev.active_generation() + 1;
    receipt.target_run_id                = run.run_id();
    receipt.target_program_version_id    = run.program_version_id();
    receipt.target_bundle_id             = run.bundle_id();
    receipt.target_input_identity        = hex_digest('d');
    receipt.target_invocation_id         = hex_digest('e');
    receipt.target_binding_fingerprint   = hex_digest('f');
    receipt.target_initial_run_record_id = run.id();
    receipt.target_initial_journal_head  = pub.journal_record.id;
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), prev.lineage_id(), prev.active_generation() + 1, run.run_id(),
        run.program_version_id(), run.bundle_id(), run.id(), run.journal_head(), prev.active_generation_id(),
        run.created_at_ms(), run.child_depth(), ProgramReplacementReceipt(std::move(receipt))});
    pub.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        prev.owner_scope(), prev.lineage_id(), prev.root_run_id(), generation.generation(), generation.id(),
        run.id(), run.journal_head(), pub.journal_record.remaining_budget, pub.journal_record.inflight_reservation,
        prev.id(), prev.created_at_ms(), run.updated_at_ms()});
    pub.run_generation = std::move(generation);
}

rv3::Configuration config_with_k(std::uint64_t k) {
    auto cfg            = rv3::schema_data().configuration;
    cfg.restart_frame_k = static_cast<std::int64_t>(k);
    return cfg;
}

void expect_layout_sources_equal(const mv3::V3LayoutSource& mem, const mv3::V3LayoutSource& sql,
                                 std::span<const std::string_view> owners, std::span<const std::string_view> runs,
                                 std::span<const std::string_view> lineages,
                                 std::span<const std::string_view> effect_ids) {
    EXPECT_EQ(sql.serial(), 0u);
    EXPECT_EQ(sql.next_ordinal(mv3::OrdinalSpace::Owner), mem.next_ordinal(mv3::OrdinalSpace::Owner));
    EXPECT_EQ(sql.next_ordinal(mv3::OrdinalSpace::Run), mem.next_ordinal(mv3::OrdinalSpace::Run));
    EXPECT_EQ(sql.next_ordinal(mv3::OrdinalSpace::Lineage), mem.next_ordinal(mv3::OrdinalSpace::Lineage));

    for (const auto owner : owners) {
        const auto m_own = mem.find_owner(owner);
        const auto s_own = sql.find_owner(owner);
        EXPECT_EQ(s_own, m_own);
        if (!m_own || !s_own) continue;

        for (const auto lin_id : lineages) {
            const auto m_lin = mem.find_lineage(*m_own, lin_id);
            const auto s_lin = sql.find_lineage(*s_own, lin_id);
            EXPECT_EQ(s_lin, m_lin);
            if (!m_lin || !s_lin) continue;
            EXPECT_EQ(sql.lineage_owner(*s_lin), mem.lineage_owner(*m_lin));
            EXPECT_EQ(sql.lineage_ref(*s_lin), mem.lineage_ref(*m_lin));
            EXPECT_EQ(sql.head_sequence(rv3::StreamKind::Lineage, *s_lin),
                      mem.head_sequence(rv3::StreamKind::Lineage, *m_lin));
            for (std::uint64_t g : {1ULL, 2ULL, 3ULL}) {
                EXPECT_EQ(sql.generation(*s_own, *s_lin, g), mem.generation(*m_own, *m_lin, g));
            }
        }

        for (const auto run_id : runs) {
            const auto m_run = mem.find_run(*m_own, run_id);
            const auto s_run = sql.find_run(*s_own, run_id);
            EXPECT_EQ(s_run, m_run);
            if (!m_run || !s_run) continue;

            EXPECT_EQ(sql.run_owner(*s_run), mem.run_owner(*m_run));
            EXPECT_EQ(sql.run_lineage(*s_run), mem.run_lineage(*m_run));
            EXPECT_EQ(sql.run_ref(*s_run), mem.run_ref(*m_run));
            EXPECT_EQ(sql.relation_ref(mv3::RelationSubject{*s_run}),
                      mem.relation_ref(mv3::RelationSubject{*m_run}));
            EXPECT_EQ(sql.head_sequence(rv3::StreamKind::Run, *s_run),
                      mem.head_sequence(rv3::StreamKind::Run, *m_run));
            EXPECT_EQ(sql.head_sequence(rv3::StreamKind::Relation, *s_run),
                      mem.head_sequence(rv3::StreamKind::Relation, *m_run));
            EXPECT_EQ(sql.children_of(*s_own, mv3::RelationSubject{*s_run}),
                      mem.children_of(*m_own, mv3::RelationSubject{*m_run}));

            for (const auto child_id : runs) {
                const auto m_child = mem.find_run(*m_own, child_id);
                const auto s_child = sql.find_run(*s_own, child_id);
                if (!m_child || !s_child) continue;
                EXPECT_EQ(sql.child_segment(*s_own, mv3::RelationSubject{*s_run}, *s_child),
                          mem.child_segment(*m_own, mv3::RelationSubject{*m_run}, *m_child));
                for (std::uint64_t seq : {1ULL, 2ULL, 3ULL}) {
                    EXPECT_EQ(sql.has_child_row(*s_own, mv3::RelationSubject{*s_run}, *s_child, seq),
                              mem.has_child_row(*m_own, mv3::RelationSubject{*m_run}, *m_child, seq));
                }
            }

            for (const auto eff : effect_ids) {
                const auto dig = mv3::index_digest(eff);
                EXPECT_EQ(sql.effect_id_segment(*s_own, *s_run, dig), mem.effect_id_segment(*m_own, *m_run, dig));
            }
        }
    }
}

void expect_store_reads_equal(const mv3::V3CodecEnv& env, const mv3::V3LayoutSource& mem,
                              const mv3::V3LayoutSource& sql, std::string_view owner,
                              std::span<const std::string_view> run_ids, std::string_view lineage_id,
                              std::string_view child_id, std::string_view effect_id) {
    mv3::V3Reader mem_reader(env, mem);
    mv3::V3Reader sql_reader(env, sql);

    for (const auto run_id : run_ids) {
        const auto m_head = mem_reader.run_publication_head(owner, run_id);
        const auto s_head = sql_reader.run_publication_head(owner, run_id);
        ASSERT_EQ(s_head.has_value(), m_head.has_value());
        if (m_head) {
            EXPECT_EQ(s_head->run_record.serialize_canonical(), m_head->run_record.serialize_canonical());
            EXPECT_EQ(s_head->journal_record.serialize_canonical(), m_head->journal_record.serialize_canonical());
        }

        const auto m_cmd = mem_reader.command_publication_head(owner, run_id);
        const auto s_cmd = sql_reader.command_publication_head(owner, run_id);
        ASSERT_EQ(s_cmd.has_value(), m_cmd.has_value());
        if (m_cmd) {
            EXPECT_EQ(s_cmd->latest_command.has_value(), m_cmd->latest_command.has_value());
            if (m_cmd->latest_command) {
                EXPECT_EQ(s_cmd->latest_command->serialize_canonical(),
                          m_cmd->latest_command->serialize_canonical());
            }
        }

        const auto m_ev = mem_reader.events(owner, run_id, 0);
        const auto s_ev = sql_reader.events(owner, run_id, 0);
        ASSERT_EQ(s_ev.size(), m_ev.size());
        for (std::size_t i = 0; i < m_ev.size(); ++i) {
            EXPECT_EQ(s_ev[i].serialize_canonical(), m_ev[i].serialize_canonical());
        }

        const auto m_eff = mem_reader.effects(owner, run_id, 0);
        const auto s_eff = sql_reader.effects(owner, run_id, 0);
        ASSERT_EQ(s_eff.size(), m_eff.size());
        for (std::size_t i = 0; i < m_eff.size(); ++i) {
            EXPECT_EQ(s_eff[i].serialize_canonical(), m_eff[i].serialize_canonical());
        }

        const auto m_cmds = mem_reader.javascript_commands(owner, run_id, 0);
        const auto s_cmds = sql_reader.javascript_commands(owner, run_id, 0);
        ASSERT_EQ(s_cmds.size(), m_cmds.size());
        for (std::size_t i = 0; i < m_cmds.size(); ++i) {
            EXPECT_EQ(s_cmds[i].serialize_canonical(), m_cmds[i].serialize_canonical());
        }

        const auto m_rel_head = mem_reader.child_relation_head(owner, run_id);
        const auto s_rel_head = sql_reader.child_relation_head(owner, run_id);
        ASSERT_EQ(s_rel_head.has_value(), m_rel_head.has_value());
        if (m_rel_head) {
            EXPECT_EQ(s_rel_head->serialize_canonical(), m_rel_head->serialize_canonical());
        }

        const auto m_rel = mem_reader.child_relation(owner, run_id, child_id);
        const auto s_rel = sql_reader.child_relation(owner, run_id, child_id);
        ASSERT_EQ(s_rel.has_value(), m_rel.has_value());
        if (m_rel) {
            EXPECT_EQ(s_rel->serialize_canonical(), m_rel->serialize_canonical());
        }

        const auto m_rels = mem_reader.child_relations(owner, run_id, false);
        const auto s_rels = sql_reader.child_relations(owner, run_id, false);
        ASSERT_EQ(s_rels.size(), m_rels.size());
        for (std::size_t i = 0; i < m_rels.size(); ++i) {
            EXPECT_EQ(s_rels[i].serialize_canonical(), m_rels[i].serialize_canonical());
        }
    }

    const auto m_lin = mem_reader.lineage(owner, lineage_id);
    const auto s_lin = sql_reader.lineage(owner, lineage_id);
    ASSERT_EQ(s_lin.has_value(), m_lin.has_value());
    if (m_lin) {
        EXPECT_EQ(s_lin->serialize_canonical(), m_lin->serialize_canonical());
    }

    mv3::V3Reads mem_reads(env, mem, owner);
    mv3::V3Reads sql_reads(env, sql, owner);
    for (const auto run_id : run_ids) {
        EXPECT_EQ(sql_reads.effect_id_published(run_id, effect_id),
                  mem_reads.effect_id_published(run_id, effect_id));
        EXPECT_EQ(sql_reads.run_lineage_id(run_id), mem_reads.run_lineage_id(run_id));
        const auto m_rec = mem_reads.run_record(run_id, transition::TransitionReads::Lock{});
        const auto s_rec = sql_reads.run_record(run_id, transition::TransitionReads::Lock{});
        ASSERT_EQ(s_rec.has_value(), m_rec.has_value());
        if (m_rec) EXPECT_EQ(s_rec->serialize_canonical(), m_rec->serialize_canonical());
    }
}

TEST(SqliteV3Layout, EmptyAndInvalidInputsMatchMemoryLayoutAndStage) {
    MemorySqliteDb          sqlite_db;
    mv3::MemoryV3Layout     mem_layout(mv3::LayoutOptions{3});
    mv3::MemoryV3LayoutAdapter mem_source(mem_layout);
    SqliteLayoutSource      sql_source(sqlite_db.db);

    const std::vector<std::string_view> owners{kOwnerA, kOwnerB};
    const std::vector<std::string_view> runs{"run-1", "run-missing"};
    const std::vector<std::string_view> lineages{"lin-1", "lin-missing"};
    const std::vector<std::string_view> effects{"effect-1"};

    expect_layout_sources_equal(mem_source, sql_source, owners, runs, lineages, effects);

    EXPECT_THROW((void)sql_source.next_ordinal(static_cast<mv3::OrdinalSpace>(99)), std::invalid_argument);
    EXPECT_THROW((void)sql_source.segment_columns(rv3::SegmentKey{rv3::StreamKind::CoreThread, 1, 1}),
                 std::invalid_argument);
    EXPECT_THROW((void)sql_source.head_sequence(rv3::StreamKind::CoreThread, 1), std::invalid_argument);
    EXPECT_THROW((void)sql_source.head(rv3::StreamKind::CoreThread, 1), std::invalid_argument);

    const std::vector<mv3::StreamId> bad_streams{mv3::StreamId{rv3::StreamKind::CoreThread, 1}};
    EXPECT_THROW((void)sql_source.open_write_source(bad_streams), std::invalid_argument);
    EXPECT_THROW((void)sql_source.open_point_read_source(rv3::SegmentKey{rv3::StreamKind::CoreThread, 1, 1}),
                 std::invalid_argument);

    // Capturing only Run:1 allows querying absent Run:1, and rejects querying uncaptured Run:2.
    const std::vector<mv3::StreamId> captured{mv3::StreamId{rv3::StreamKind::Run, 1}};
    auto m_src = mem_source.open_write_source(captured);
    auto s_src = sql_source.open_write_source(captured);
    ASSERT_NE(s_src, nullptr);

    const std::vector<rv3::SegmentKey> ok_keys{rv3::SegmentKey{rv3::StreamKind::Run, 1, 1}};
    const auto                         m_ok = m_src->fetch(ok_keys);
    const auto                         s_ok = s_src->fetch(ok_keys);
    ASSERT_EQ(s_ok.size(), m_ok.size());
    for (std::size_t idx = 0; idx < m_ok.size(); ++idx) {
        EXPECT_EQ(s_ok[idx].has_value(), m_ok[idx].has_value());
    }
    const std::vector<rv3::SegmentKey> uncaptured_keys{rv3::SegmentKey{rv3::StreamKind::Run, 2, 1}};
    try {
        (void)m_src->fetch(uncaptured_keys);
        FAIL() << "expected SnapshotSourceError for uncaptured memory snapshot stream";
    } catch (const mv3::SnapshotSourceError& err) {
        EXPECT_EQ(err.reason(), mv3::SnapshotErrorReason::UncapturedStream);
    }
    try {
        (void)s_src->fetch(uncaptured_keys);
        FAIL() << "expected SqliteV3Error for uncaptured SQLite snapshot stream";
    } catch (const SqliteV3Error& err) {
        EXPECT_EQ(err.reason(), SqliteV3ErrorReason::UncapturedSnapshotStream);
    }

    // Stage argument validation parity.
    SqliteStage sql_stage(sqlite_db.db);
    const rv3::Segment valid_seg{rv3::encode_segment_header({0, 0, 0, 0}), {}};
    EXPECT_THROW(sql_stage.append_segment(rv3::SegmentKey{rv3::StreamKind::Run, 1, 0}, valid_seg),
                 std::invalid_argument);
    EXPECT_THROW(
        sql_stage.append_segment(rv3::SegmentKey{rv3::StreamKind::Run, 1, 1}, valid_seg,
                                 mv3::SegmentColumns{std::uint64_t{2}, std::nullopt, {}}),
        std::invalid_argument);
    EXPECT_THROW(
        sql_stage.append_segment(rv3::SegmentKey{rv3::StreamKind::Run, 1, 1}, valid_seg,
                                 mv3::SegmentColumns{std::nullopt, std::uint64_t{1}, {}}),
        std::invalid_argument);
    sql_stage.append_segment(rv3::SegmentKey{rv3::StreamKind::Run, 1, 1}, valid_seg);
    EXPECT_THROW(sql_stage.append_segment(rv3::SegmentKey{rv3::StreamKind::Run, 1, 1}, valid_seg),
                 std::invalid_argument);
    EXPECT_THROW(sql_stage.after_commit(nullptr), std::invalid_argument);
    EXPECT_THROW(sql_stage.move_run_ref(1, mv3::RefTuple{1, std::nullopt, "h"},
                                        mv3::RunRef{1, 1, "h", std::nullopt, std::nullopt, std::nullopt, false}),
                 std::invalid_argument);
    EXPECT_THROW(sql_stage.expect_relation_ref(mv3::RelationSubject{1}, mv3::RefTuple{1, std::uint64_t{1}, "h"}),
                 std::invalid_argument);
}

TEST(SqliteV3Layout, AdaptersAndReadersMatchMemoryAcrossMultiStreamWritePlans) {
    MemorySqliteDb sqlite_db;
    const auto     config = config_with_k(3);
    mv3::MemoryV3Codec codec(config, mv3::KeptScopeOptions{static_cast<std::size_t>(config.kept_scopes_budget_bytes)});
    mv3::V3CodecEnv    env = mv3::make_v3_codec_env(codec);

    mv3::MemoryV3Layout mem_layout(mv3::LayoutOptions{3});
    SqliteLayoutSource  sql_source(sqlite_db.db);

    std::atomic<int> sql_commits{0};
    const auto       commit_action = std::make_shared<RecordingCommitAction>(sql_commits);

    auto run_both_pub = [&](const mv3::PublicationWrite& pub, bool expect_ok = true) {
        mv3::Stage                mem_raw = mem_layout.begin_stage();
        mv3::MemoryV3StageAdapter mem_stage(mem_raw);
        mv3::MemoryV3LayoutAdapter mem_adapter(mem_layout);
        SqliteStage               sql_stage(sqlite_db.db);

        const mv3::WritePlan m_plan = mv3::with_v3_read_scope(mem_adapter, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(mem_stage, scoped_layout, env, pub);
        });
        const mv3::WritePlan s_plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(sql_stage, scoped_layout, env, pub);
        });
        EXPECT_EQ(s_plan.segments.size(), m_plan.segments.size());

        mv3::apply_v3_write_plan(mem_stage, m_plan);
        mv3::apply_v3_write_plan(sql_stage, s_plan);
        sql_stage.after_commit(commit_action);

        const auto m_verdict = mem_raw.check();
        const auto s_res     = commit_sqlite_stage(sqlite_db.db, sql_stage);
        EXPECT_EQ(s_res.verdict.kind, m_verdict.kind);
        if (expect_ok) {
            ASSERT_TRUE(m_verdict.ok()) << m_verdict.detail;
            ASSERT_TRUE(s_res.ok()) << s_res.verdict.detail;
            ASSERT_TRUE(mem_raw.commit());
        }
    };

    // 1. Initial publication with lineage, generation, and execution lease.
    auto pub1 = make_first_pub(kOwnerA, "run-parent", 10);
    attach_initial_lineage(pub1);
    const auto lease1 = make_lease(pub1, hex_digest('5'));
    const auto bytes1 =
        transition::prepare_transition(kOwnerA, {}, 1, pub1, nullptr, nullptr, nullptr, &lease1);
    ASSERT_TRUE(bytes1.has_value());
    {
        const transition::TransitionRequest req{
            kOwnerA, {}, 1, pub1, *bytes1, nullptr, nullptr, nullptr, &lease1, true};
        transition::TransitionPlan tx;
        tx.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
        run_both_pub({req, tx, std::nullopt, std::nullopt});
    }
    EXPECT_EQ(sql_commits.load(), 1);

    // 2. Second publication adding command (same generation, advancing frame index).
    auto pub2            = make_next_pub(pub1, 20);
    pub2.commands        = {make_command(1)};
    attach_same_generation_lineage(pub2, *pub1.run_lineage);
    const auto bytes2 = transition::prepare_transition(
        kOwnerA, pub1.journal_record.id, 1, pub2, nullptr, nullptr, &lease1, &lease1);
    ASSERT_TRUE(bytes2.has_value());
    {
        const transition::TransitionRequest req{
            kOwnerA, pub1.journal_record.id, 1, pub2, *bytes2, nullptr, nullptr, &lease1, &lease1, true};
        transition::TransitionPlan tx;
        tx.run_lineage_recorded = true;
        tx.lineage_head_exists  = true;
        tx.own_relation_read    = transition::TransitionPlan::RelationHeadRead{std::nullopt};
        run_both_pub({req, tx, std::nullopt, std::nullopt});
    }

    // 3. Third publication interrupted with a brokered pending effect and outbox entry.
    ProgramTransitionPublication pub3 = [&]() {
        const auto& prev_run = pub2.run_record;
        auto        pending  = make_pending_effect("eff-layout-1");
        const CoreCheckpointIdentity cp{
            "main", hex_digest('4'), program_root_core_thread_id(prev_run.run_id(), hex_digest('4')),
            "checkpoint-1", 1};
        auto journal = ProgramJournalRecord::create(
            {pub2.journal_record.id, prev_run.run_id(), hex_digest('1'), hex_digest('2'),
             pub2.journal_record.sequence + 1, {"root", ContinuationState::Interrupted, prev_run.continuation().fence},
             prev_run.remaining_budget(), pub2.journal_record.inflight_reservation, cp, 25});
        ProgramResultData res_data;
        res_data.status             = ProgramTerminalStatus::Interrupted;
        res_data.run_id             = prev_run.run_id();
        res_data.program_version_id = hex_digest('1');
        res_data.bundle_id          = hex_digest('2');
        res_data.attempt            = 1;
        res_data.output             = json::object();
        res_data.remaining_budget   = prev_run.remaining_budget();
        res_data.checkpoint         = cp;
        res_data.interrupt = ProgramInterrupt{"main", pending.core_interrupt_value(), std::nullopt, pending};

        auto data            = copy_run_data(prev_run);
        data.continuation    = journal.continuation;
        data.exact_checkpoint = cp;
        data.pending_effect  = pending;
        data.terminal_result = ProgramResult::create(std::move(res_data));
        data.journal_head    = journal.id;
        data.event_sequence  = prev_run.event_sequence() + 1;
        data.effect_sequence = prev_run.effect_sequence() + 1;
        data.updated_at_ms   = 25;
        const auto ev_seq    = data.event_sequence;
        const auto ef_seq    = data.effect_sequence;
        ProgramTransitionPublication out{
            ProgramRunRecord::create(std::move(data)),
            std::move(journal),
            {make_event(prev_run.run_id(), ev_seq, ProgramEventKind::Terminal,
                        ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 25)},
            {ProgramEffectOutboxEntry{ef_seq, std::move(pending)}}};
        attach_same_generation_lineage(out, *pub2.run_lineage);
        return out;
    }();
    const auto bytes3 = transition::prepare_transition(
        kOwnerA, pub2.journal_record.id, 1, pub3, nullptr, nullptr, &lease1, &lease1);
    ASSERT_TRUE(bytes3.has_value());
    {
        const transition::TransitionRequest req{
            kOwnerA, pub2.journal_record.id, 1, pub3, *bytes3, nullptr, nullptr, &lease1, &lease1, true};
        transition::TransitionPlan tx;
        tx.run_lineage_recorded = true;
        tx.lineage_head_exists  = true;
        tx.own_relation_read    = transition::TransitionPlan::RelationHeadRead{std::nullopt};
        run_both_pub({req, tx, std::nullopt, std::nullopt});
    }

    // 4. Takeover on run-parent (updates fence and clears lease) before successor advances lineage.
    const auto takeover = transition::prepare_takeover(
        kOwnerA, "run-parent", pub3.journal_record.id, pub3.run_record.continuation().fence,
        pub3.run_record, pub3.journal_record, pub3.run_lineage);
    ASSERT_TRUE(takeover.has_value());
    {
        const mv3::TakeoverWrite take_write{
            kOwnerA, pub3.journal_record.id, pub3.run_record.continuation().fence, *takeover, &lease1};
        mv3::Stage                 mem_raw = mem_layout.begin_stage();
        mv3::MemoryV3StageAdapter  mem_stage(mem_raw);
        mv3::MemoryV3LayoutAdapter mem_adapter(mem_layout);
        SqliteStage                sql_stage(sqlite_db.db);

        const mv3::WritePlan m_plan = mv3::with_v3_read_scope(mem_adapter, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_takeover(mem_stage, scoped_layout, env, take_write);
        });
        const mv3::WritePlan s_plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_takeover(sql_stage, scoped_layout, env, take_write);
        });
        mv3::apply_v3_write_plan(mem_stage, m_plan);
        mv3::apply_v3_write_plan(sql_stage, s_plan);

        ASSERT_TRUE(mem_raw.check().ok() && mem_raw.commit());
        ASSERT_TRUE(commit_sqlite_stage(sqlite_db.db, sql_stage).ok());
    }

    // 5. Successor run sharing the same lineage (generation 2).
    auto pub_succ = make_first_pub(kOwnerA, "run-successor", 30);
    attach_successor_generation(pub_succ, *takeover->run_lineage, "run-parent");
    const auto bytes_succ =
        transition::prepare_transition(kOwnerA, {}, 1, pub_succ, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(bytes_succ.has_value());
    {
        const transition::TransitionRequest req{
            kOwnerA, {}, 1, pub_succ, *bytes_succ, nullptr, nullptr, nullptr, nullptr, true};
        transition::TransitionPlan tx;
        tx.run_lineage_recorded = true;
        tx.lineage_head_exists  = true;
        tx.own_relation_read    = transition::TransitionPlan::RelationHeadRead{std::nullopt};
        run_both_pub({req, tx, std::nullopt, std::nullopt});
    }

    // 6. Standalone relation write on run-parent using takeover's updated run head and fence.
    const auto child_rec =
        ProgramChildRecord{"run-child", hex_digest('7'), "link-receipt",
                           ProgramPersistedInvocation{{{"child", true}}, child_grant(), "trace-c", "run-parent", 1},
                           ProgramChildState::Publishing};
    const auto rel_row = ProgramChildRelation::create(
        ProgramChildRelationData{std::string(kOwnerA), "run-parent", 0, child_rec, 1});
    auto rel_head_data             = ProgramChildRelationHead::empty(kOwnerA, "run-parent").data();
    rel_head_data.epoch            = 1;
    rel_head_data.count            = 1;
    rel_head_data.open_count       = 1;
    const auto res_budget          = transition::child_permanent_reservation(child_grant());
    ASSERT_TRUE(res_budget.has_value());
    rel_head_data.committed_budget = *res_budget;
    const auto rel_head            = ProgramChildRelationHead::create(std::move(rel_head_data));
    const transition::RunRefRead parent_read{
        "run-parent", takeover->journal_record.sequence, takeover->run_record.continuation().fence,
        takeover->journal_record.id};
    const mv3::RelationWrite rel_write{kOwnerA, rel_row, rel_head, std::nullopt, parent_read};
    {
        mv3::Stage                 mem_raw = mem_layout.begin_stage();
        mv3::MemoryV3StageAdapter  mem_stage(mem_raw);
        mv3::MemoryV3LayoutAdapter mem_adapter(mem_layout);
        SqliteStage                sql_stage(sqlite_db.db);

        const mv3::WritePlan m_plan = mv3::with_v3_read_scope(mem_adapter, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(mem_stage, scoped_layout, env, rel_write);
        });
        const mv3::WritePlan s_plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(sql_stage, scoped_layout, env, rel_write);
        });
        mv3::apply_v3_write_plan(mem_stage, m_plan);
        mv3::apply_v3_write_plan(sql_stage, s_plan);

        ASSERT_TRUE(mem_raw.check().ok() && mem_raw.commit());
        ASSERT_TRUE(commit_sqlite_stage(sqlite_db.db, sql_stage).ok());
        EXPECT_TRUE(sql_stage.committed());
        EXPECT_THROW(sql_stage.owner_ordinal(kOwnerA), std::invalid_argument);
    }

    const mv3::MemoryV3LayoutAdapter mem_adapter(mem_layout);
    const std::vector<std::string_view> owners{kOwnerA, kOwnerB};
    const std::vector<std::string_view> runs{"run-parent", "run-successor", "run-child"};
    const std::string lineage_owned = program_run_lineage_id(kOwnerA, "run-parent");
    const std::vector<std::string_view> lineages{lineage_owned, "missing-lin"};
    const std::vector<std::string_view> effs{"eff-layout-1", "eff-absent"};

    expect_layout_sources_equal(mem_adapter, sql_source, owners, runs, lineages, effs);
    expect_store_reads_equal(env, mem_adapter, sql_source, kOwnerA, runs,
                             program_run_lineage_id(kOwnerA, "run-parent"), "run-child", "eff-layout-1");

    // 7. apply_sqlite_write_plan directly on existing ordinals (standalone relation update on same child row 0).
    auto child_done     = child_rec;
    child_done.state    = ProgramChildState::Cancelled;
    const auto rel_row2 = ProgramChildRelation::create(
        ProgramChildRelationData{std::string(kOwnerA), "run-parent", 0, std::move(child_done), 2});
    auto rel_head2_data        = rel_head.data();
    rel_head2_data.epoch       = 2;
    rel_head2_data.open_count  = 0;
    const auto rel_head2       = ProgramChildRelationHead::create(std::move(rel_head2_data));
    const mv3::RelationWrite rel_write2{kOwnerA, rel_row2, rel_head2, rel_head, parent_read};
    {
        mv3::Stage                 mem_raw = mem_layout.begin_stage();
        mv3::MemoryV3StageAdapter  mem_stage(mem_raw);
        const mv3::WritePlan m_plan = mv3::with_v3_read_scope(mem_adapter, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(mem_stage, scoped_layout, env, rel_write2);
        });
        SqliteStage          s_dummy(sqlite_db.db);
        const mv3::WritePlan s_plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(s_dummy, scoped_layout, env, rel_write2);
        });

        mv3::apply_v3_write_plan(mem_stage, m_plan);
        ASSERT_TRUE(mem_raw.check().ok() && mem_raw.commit());
        ASSERT_TRUE(apply_sqlite_write_plan(sqlite_db.db, s_plan).ok());
    }
    expect_layout_sources_equal(mem_adapter, sql_source, owners, runs, lineages, effs);
}

// A planner emits at most one (run, lineage) pair per run, so no publication reaches a second binding; the stage itself is
// the seam that refuses it. A run created in the stage takes its lineage once, as in the memory stage.
TEST(SqliteV3Layout, AFreshRunsLineageOrdinalIsSetOnceWithinAStageLikeInTheMemoryStage) {
    MemorySqliteDb      sqlite_db;
    mv3::MemoryV3Layout mem_layout(mv3::LayoutOptions{3});

    const auto bind_twice = [](auto& stage) {
        const auto owner = stage.owner_ordinal(kOwnerA);
        const auto run   = stage.run_ordinal(owner, "run-1");
        const auto a     = stage.lineage_ordinal(owner, "lin-a");
        const auto b     = stage.lineage_ordinal(owner, "lin-b");
        EXPECT_NO_THROW(stage.set_run_lineage(run, a));
        EXPECT_NO_THROW(stage.set_run_lineage(run, a)) << "the same ordinal again is no change";
        EXPECT_THROW(stage.set_run_lineage(run, b), std::invalid_argument) << "another lineage for the same fresh run";
    };
    {
        mv3::Stage memory_stage = mem_layout.begin_stage();
        bind_twice(memory_stage);
    }
    {
        SqliteStage sql_stage(sqlite_db.db);
        bind_twice(sql_stage);
    }
}

TEST(SqliteV3Layout, TransactionRollbackLeavesTablesUnchangedAndReusesProvisionalOrdinals) {
    MemorySqliteDb      sqlite_db;
    const auto          config = config_with_k(3);
    mv3::MemoryV3Codec  codec(config, mv3::KeptScopeOptions{0});
    mv3::V3CodecEnv     env = mv3::make_v3_codec_env(codec);
    mv3::MemoryV3Layout mem_layout(mv3::LayoutOptions{3});
    SqliteLayoutSource  sql_source(sqlite_db.db);

    // Prepare a rich multi-stream publication closing/creating owner, parent, child, lineage, and index rows
    // so every SqliteWriteStep (run, lineage, relation segments, index rows, and all 3 ref moves) fires.
    auto pub1 = make_first_pub(kOwnerA, "run-rb", 10);
    attach_initial_lineage(pub1);
    const auto bytes1 =
        transition::prepare_transition(kOwnerA, {}, 1, pub1, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(bytes1.has_value());
    const transition::TransitionRequest req1{
        kOwnerA, {}, 1, pub1, *bytes1, nullptr, nullptr, nullptr, nullptr, true};
    const mv3::PublicationWrite pub_first{req1, {}, std::nullopt, std::nullopt};

    // Fault at every write step while tables start empty -> everything rolls back and provisional ordinals stay 1.
    for (const SqliteWriteStep fault_step : {
             SqliteWriteStep::AfterRunSegment,
             SqliteWriteStep::AfterLineageSegment,
             SqliteWriteStep::AfterIndexRows,
             SqliteWriteStep::AfterRunRefMove,
             SqliteWriteStep::AfterLineageRefMove,
             SqliteWriteStep::BeforeCommit,
         }) {
        std::atomic<int> commit_calls{0};
        SqliteStage      stage(sqlite_db.db);
        const auto       plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(stage, scoped_layout, env, pub_first);
        });
        mv3::apply_v3_write_plan(stage, plan);
        stage.after_commit(std::make_shared<RecordingCommitAction>(commit_calls));

        SqliteWriteOptions opts;
        opts.on_step = [fault_step](SqliteWriteStep step) {
            if (step == fault_step) throw std::runtime_error("injected write rollback");
        };
        EXPECT_THROW((void)commit_sqlite_stage(sqlite_db.db, stage, opts), std::runtime_error);
        EXPECT_FALSE(stage.committed());
        EXPECT_EQ(commit_calls.load(), 0);
        EXPECT_EQ(sqlite_db.count_rows("owner"), 0);
        EXPECT_EQ(sqlite_db.count_rows("run"), 0);
        EXPECT_EQ(sqlite_db.count_rows("lineage"), 0);
        EXPECT_EQ(sqlite_db.count_rows("run_segment"), 0);
        EXPECT_EQ(sqlite_db.count_rows("lineage_segment"), 0);
        EXPECT_EQ(sqlite_db.count_rows("run_ref"), 0);
        EXPECT_EQ(sqlite_db.count_rows("lineage_ref"), 0);
        EXPECT_EQ(sqlite_db.count_rows("generation_index"), 0);
        EXPECT_EQ(sql_source.next_ordinal(mv3::OrdinalSpace::Owner), 1u);
        EXPECT_EQ(sql_source.next_ordinal(mv3::OrdinalSpace::Run), 1u);
        EXPECT_EQ(sql_source.next_ordinal(mv3::OrdinalSpace::Lineage), 1u);
    }

    // Retry commits cleanly reusing provisional ordinals (owner=1, run=1, lineage=1).
    {
        mv3::Stage                 mem_raw = mem_layout.begin_stage();
        mv3::MemoryV3StageAdapter  mem_stage(mem_raw);
        mv3::MemoryV3LayoutAdapter mem_adapter(mem_layout);
        SqliteStage                sql_stage(sqlite_db.db);

        const auto m_plan = mv3::with_v3_read_scope(mem_adapter, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(mem_stage, scoped_layout, env, pub_first);
        });
        const auto s_plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(sql_stage, scoped_layout, env, pub_first);
        });
        EXPECT_EQ(sql_stage.owner_ordinal(kOwnerA), 1u);
        EXPECT_EQ(sql_stage.run_ordinal(1, "run-rb"), 1u);
        EXPECT_EQ(sql_stage.lineage_ordinal(1, program_run_lineage_id(kOwnerA, "run-rb")), 1u);

        mv3::apply_v3_write_plan(mem_stage, m_plan);
        mv3::apply_v3_write_plan(sql_stage, s_plan);
        ASSERT_TRUE(mem_raw.check().ok() && mem_raw.commit());
        ASSERT_TRUE(commit_sqlite_stage(sqlite_db.db, sql_stage).ok());
    }

    // Now fault relation steps (AfterRelationSegment and AfterRelationRefMove) and check rollback leaves state intact.
    const auto child_rec =
        ProgramChildRecord{"run-rb-child", hex_digest('7'), "link-receipt",
                           ProgramPersistedInvocation{{{"child", true}}, child_grant(), "trace-c", "run-rb", 1},
                           ProgramChildState::Publishing};
    const auto rel_row =
        ProgramChildRelation::create(ProgramChildRelationData{std::string(kOwnerA), "run-rb", 0, child_rec, 1});
    auto rel_head_data              = ProgramChildRelationHead::empty(kOwnerA, "run-rb").data();
    rel_head_data.epoch             = 1;
    rel_head_data.count             = 1;
    rel_head_data.open_count        = 1;
    const auto res_budget           = transition::child_permanent_reservation(child_grant());
    ASSERT_TRUE(res_budget.has_value());
    rel_head_data.committed_budget  = *res_budget;
    const auto rel_head             = ProgramChildRelationHead::create(std::move(rel_head_data));
    const transition::RunRefRead parent_read{
        "run-rb", pub1.journal_record.sequence, pub1.run_record.continuation().fence, pub1.journal_record.id};
    const mv3::RelationWrite rel_write{kOwnerA, rel_row, rel_head, std::nullopt, parent_read};

    for (const SqliteWriteStep fault_step : {
             SqliteWriteStep::AfterRelationSegment,
             SqliteWriteStep::AfterRelationRefMove,
         }) {
        SqliteStage sql_stage(sqlite_db.db);
        const auto  plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(sql_stage, scoped_layout, env, rel_write);
        });
        mv3::apply_v3_write_plan(sql_stage, plan);

        SqliteWriteOptions opts;
        opts.on_step = [fault_step](SqliteWriteStep step) {
            if (step == fault_step) throw std::runtime_error("injected relation rollback");
        };
        EXPECT_THROW((void)commit_sqlite_stage(sqlite_db.db, sql_stage, opts), std::runtime_error);
        EXPECT_EQ(sqlite_db.count_rows("run"), 1);
        EXPECT_EQ(sqlite_db.count_rows("relation_segment"), 0);
        EXPECT_EQ(sqlite_db.count_rows("relation_ref"), 0);
        EXPECT_EQ(sqlite_db.count_rows("child_index"), 0);
        EXPECT_EQ(sql_source.next_ordinal(mv3::OrdinalSpace::Run), 2u);
    }

    // CAS mismatch + stale read_ref expectation parity against MemoryV3Layout.
    {
        SqliteStage sql_stage(sqlite_db.db);
        sql_stage.expect_run_ref(1, mv3::RefTuple{99, std::uint64_t{7}, "wrong-head"});
        sql_stage.expect_relation_ref(mv3::RelationSubject{1}, mv3::RefTuple{1, std::nullopt, "absent"});
        const auto s_res = commit_sqlite_stage(sqlite_db.db, sql_stage);

        mv3::Stage                mem_raw = mem_layout.begin_stage();
        mv3::MemoryV3StageAdapter mem_stage(mem_raw);
        mem_stage.expect_run_ref(1, mv3::RefTuple{99, std::uint64_t{7}, "wrong-head"});
        mem_stage.expect_relation_ref(mv3::RelationSubject{1}, mv3::RefTuple{1, std::nullopt, "absent"});
        const auto m_verdict = mem_raw.check();

        EXPECT_EQ(s_res.verdict.kind, m_verdict.kind);
        ASSERT_EQ(s_res.verdict.refs.size(), m_verdict.refs.size());
        for (std::size_t i = 0; i < m_verdict.refs.size(); ++i) {
            EXPECT_EQ(s_res.verdict.refs[i].kind, m_verdict.refs[i].kind);
            EXPECT_EQ(s_res.verdict.refs[i].subject, m_verdict.refs[i].subject);
            EXPECT_EQ(s_res.verdict.refs[i].expected, m_verdict.refs[i].expected);
            EXPECT_EQ(s_res.verdict.refs[i].actual, m_verdict.refs[i].actual);
            EXPECT_EQ(s_res.verdict.refs[i].presence_differs, m_verdict.refs[i].presence_differs);
            EXPECT_EQ(s_res.verdict.refs[i].sequence_differs, m_verdict.refs[i].sequence_differs);
            EXPECT_EQ(s_res.verdict.refs[i].fence_differs, m_verdict.refs[i].fence_differs);
            EXPECT_EQ(s_res.verdict.refs[i].head_id_differs, m_verdict.refs[i].head_id_differs);
        }
    }
}

TEST(SqliteV3Layout, DifferentialScriptPlannersKeepReadRefsDisjointFromMovedRefs) {
    enum class PlanKind { Publication, Takeover, Relation };
    struct PlanCounters {
        std::size_t publication_plans = 0;
        std::size_t takeover_plans = 0;
        std::size_t relation_plans = 0;
        std::size_t plans_with_read_refs = 0;
    };

    std::mutex               mu;
    PlanCounters             mem_counts;
    PlanCounters             sql_counts;
    PlanCounters             direct_counts;
    std::vector<std::string> overlaps;

    const auto classify_plan = [](const mv3::WritePlan& plan) -> PlanKind {
        if (plan.run_moves.empty()) {
            return PlanKind::Relation;
        }
        for (const mv3::PlannedSegment& seg : plan.segments) {
            if (seg.key.kind != rv3::StreamKind::Run) continue;
            for (const rv3::SegmentEntry& entry : seg.entries) {
                const rv3::FormatEntry* fmt = rv3::find_format_code(static_cast<std::uint32_t>(entry.format_code));
                if (fmt != nullptr && fmt->transaction_root) {
                    return PlanKind::Publication;
                }
            }
        }
        return PlanKind::Takeover;
    };

    const auto record_plan = [&](std::string_view source_tag, PlanCounters& counts, const mv3::WritePlan& plan) {
        const PlanKind kind = classify_plan(plan);
        std::lock_guard lock(mu);
        switch (kind) {
            case PlanKind::Publication: ++counts.publication_plans; break;
            case PlanKind::Takeover: ++counts.takeover_plans; break;
            case PlanKind::Relation: ++counts.relation_plans; break;
        }
        if (!plan.read_refs.empty()) {
            ++counts.plans_with_read_refs;
        }
        std::set<mv3::StreamId> moved;
        for (const auto& move : plan.run_moves) {
            moved.insert(mv3::StreamId{rv3::StreamKind::Run, move.run});
        }
        for (const auto& move : plan.relation_moves) {
            moved.insert(mv3::StreamId{rv3::StreamKind::Relation, move.subject.ordinal});
        }
        for (const auto& move : plan.lineage_moves) {
            moved.insert(mv3::StreamId{rv3::StreamKind::Lineage, move.lineage});
        }
        for (const auto& read : plan.read_refs) {
            const mv3::StreamId id{read.kind, read.subject};
            if (moved.count(id) != 0) {
                overlaps.push_back(std::string(source_tag) + " kind=" + std::to_string(static_cast<int>(kind)) +
                                   " stream_kind=" + std::to_string(static_cast<int>(read.kind)) +
                                   " subject=" + std::to_string(read.subject));
            }
        }
    };

    // 1. Differential scripts through InMemoryStoreShadowAccess plan hook.
    {
        struct BothHooksGuard {
            mv3::BothHooks saved;
            explicit BothHooksGuard(ShadowPlanHook hook) : saved(mv3::both_hooks()) {
                mv3::both_hooks().on_store_plan = std::move(hook);
            }
            ~BothHooksGuard() { mv3::both_hooks() = std::move(saved); }
        };

        const BothHooksGuard guard([&](const mv3::WritePlan& plan) { record_plan("memory", mem_counts, plan); });
        for (const std::uint64_t frame_k : {1ULL, 2ULL, 8ULL}) {
            for (const mv3::DifferentialScript& script : mv3::differential_scripts()) {
                SCOPED_TRACE(std::string(script.name) + " (k=" + std::to_string(frame_k) + ")");
                std::unique_ptr<mv3::ScopedSimulatedClock> clock;
                if (script.needs_simulated_clock) {
                    clock = std::make_unique<mv3::ScopedSimulatedClock>();
                }
                script.run(frame_k);
            }
        }
    }
    EXPECT_GT(mem_counts.publication_plans, 0u);
    EXPECT_GT(mem_counts.takeover_plans, 0u);
    EXPECT_GT(mem_counts.relation_plans, 0u);
    EXPECT_GT(mem_counts.plans_with_read_refs, 0u);

    // 2. SQLite v3 store through SqliteStoreShadowAccess::set_next_write_plan_hook.
    {
        neograph::graph::test_support::UniqueTempDir dir("sqlite-v3-plan-hook");
        SQLiteProgramTransitionStore::Options        opts;
        opts.write_format = 3;
        SQLiteProgramTransitionStore sql_store(dir.file("store.sqlite"), opts);

        const auto arm_sql_hook = [&] {
            SqliteStoreShadowAccess::set_next_write_plan_hook(
                sql_store, [&](const mv3::WritePlan& plan) { record_plan("sqlite", sql_counts, plan); });
        };

        auto pub1 = mv3::first_pub("sql-run", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(pub1);
        arm_sql_hook();
        ASSERT_EQ(sql_store.compare_publish_sync(mv3::kOwner, {}, 1, pub1),
                  ProgramTransitionPublishResult::Published);

        arm_sql_hook();
        const auto rel = sql_store.insert_child_relation_sync(
            mv3::kOwner, "sql-run", 1,
            mv3::child_record("sql-child", mv3::leaf_grant(), "sql-run", 1, ProgramChildState::Publishing));
        ASSERT_EQ(rel.status, ProgramChildRelationStatus::Applied);

        auto pub2 = mv3::next_pub(pub1, 20);
        mv3::attach_same_generation_lineage(pub2, *pub1.run_lineage);
        arm_sql_hook();
        ASSERT_EQ(sql_store.compare_publish_sync(mv3::kOwner, pub1.journal_record.id, 1, pub2),
                  ProgramTransitionPublishResult::Published);

        arm_sql_hook();
        ASSERT_EQ(sql_store.compare_publish_takeover_sync(mv3::kOwner, "sql-run", pub2.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
    }
    EXPECT_EQ(sql_counts.publication_plans, 2u);
    EXPECT_EQ(sql_counts.relation_plans, 1u);
    EXPECT_EQ(sql_counts.takeover_plans, 1u);
    EXPECT_GE(sql_counts.plans_with_read_refs, 2u);

    // 3. Direct planner calls across both layout sources (initial pub, relation, takeover before terminal, closing pub).
    {
        MemorySqliteDb     sqlite_db;
        const auto         config = config_with_k(3);
        mv3::MemoryV3Codec codec(config, mv3::KeptScopeOptions{0});
        mv3::V3CodecEnv    env = mv3::make_v3_codec_env(codec);
        mv3::MemoryV3Layout mem_layout(mv3::LayoutOptions{3});
        SqliteLayoutSource  sql_source(sqlite_db.db);

        const auto run_both_plans = [&](auto&& make_plan) {
            mv3::Stage                 mem_raw = mem_layout.begin_stage();
            mv3::MemoryV3StageAdapter  mem_stage(mem_raw);
            mv3::MemoryV3LayoutAdapter mem_adapter(mem_layout);
            SqliteStage                sql_stage(sqlite_db.db);

            const mv3::WritePlan m_plan = make_plan(mem_stage, mem_adapter);
            const mv3::WritePlan s_plan = make_plan(sql_stage, sql_source);
            record_plan("direct-mem", direct_counts, m_plan);
            record_plan("direct-sql", direct_counts, s_plan);

            mv3::apply_v3_write_plan(mem_stage, m_plan);
            mv3::apply_v3_write_plan(sql_stage, s_plan);
            ASSERT_TRUE(mem_raw.check().ok() && mem_raw.commit());
            ASSERT_TRUE(commit_sqlite_stage(sqlite_db.db, sql_stage).ok());
        };

        auto pub1 = mv3::first_pub("direct-run", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(pub1);
        const auto bytes1 =
            transition::prepare_transition(mv3::kOwner, {}, 1, pub1, nullptr, nullptr, nullptr, nullptr);
        ASSERT_TRUE(bytes1.has_value());
        const transition::TransitionRequest req1{
            mv3::kOwner, {}, 1, pub1, *bytes1, nullptr, nullptr, nullptr, nullptr, true};
        transition::TransitionPlan tplan1;
        tplan1.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
        const mv3::PublicationWrite write1{req1, tplan1, std::nullopt, std::nullopt};
        run_both_plans([&](mv3::V3OrdinalStage& stage, const mv3::V3LayoutSource& source) {
            return mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) {
                return mv3::plan_v3_publication(stage, scoped_layout, env, write1);
            });
        });

        const auto child_rec =
            mv3::child_record("direct-child", mv3::leaf_grant(), "direct-run", 1, ProgramChildState::Cancelled);
        const auto rel_row = ProgramChildRelation::create(
            ProgramChildRelationData{std::string(mv3::kOwner), "direct-run", 0, child_rec, 1});
        auto rel_head1_data             = ProgramChildRelationHead::empty(mv3::kOwner, "direct-run").data();
        rel_head1_data.epoch            = 1;
        rel_head1_data.count            = 1;
        rel_head1_data.open_count       = 0;
        const auto res_budget           = transition::child_permanent_reservation(mv3::leaf_grant());
        ASSERT_TRUE(res_budget.has_value());
        rel_head1_data.committed_budget = *res_budget;
        const auto rel_head1            = ProgramChildRelationHead::create(std::move(rel_head1_data));
        const transition::RunRefRead parent_read{
            "direct-run", pub1.journal_record.sequence, pub1.run_record.continuation().fence, pub1.journal_record.id};
        const mv3::RelationWrite rel_write{mv3::kOwner, rel_row, rel_head1, std::nullopt, parent_read};
        run_both_plans([&](mv3::V3OrdinalStage& stage, const mv3::V3LayoutSource& source) {
            return mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) {
                return mv3::plan_v3_relation(stage, scoped_layout, env, rel_write);
            });
        });

        const auto takeover = transition::prepare_takeover(
            mv3::kOwner, "direct-run", pub1.journal_record.id, 1,
            pub1.run_record, pub1.journal_record, pub1.run_lineage);
        ASSERT_TRUE(takeover.has_value());
        const mv3::TakeoverWrite tk_write{mv3::kOwner, pub1.journal_record.id, 1, *takeover, nullptr};
        run_both_plans([&](mv3::V3OrdinalStage& stage, const mv3::V3LayoutSource& source) {
            return mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) {
                return mv3::plan_v3_takeover(stage, scoped_layout, env, tk_write);
            });
        });

        ProgramTransitionPublication taken_pub{takeover->run_record, takeover->journal_record, {}, {}};
        taken_pub.run_lineage            = takeover->run_lineage;
        const auto&        prev_run      = taken_pub.run_record;
        const auto&        prev_journal  = taken_pub.journal_record;
        const std::int64_t close_time =
            std::max<std::int64_t>({40, prev_run.updated_at_ms() + 10, prev_journal.timestamp_ms + 10});
        const CoreCheckpointIdentity close_cp{
            "main", hex_digest('4'), program_root_core_thread_id(prev_run.run_id(), hex_digest('4')),
            "checkpoint-1", 1};
        auto next_cont  = prev_run.continuation();
        next_cont.state = ContinuationState::Completed;
        auto close_journal = ProgramJournalRecord::create({
            prev_journal.id,
            prev_run.run_id(),
            prev_run.program_version_id(),
            prev_run.bundle_id(),
            prev_journal.sequence + 1,
            next_cont,
            prev_run.remaining_budget(),
            prev_journal.inflight_reservation,
            close_cp,
            close_time,
        });
        ProgramResultData res_data;
        res_data.status             = ProgramTerminalStatus::Completed;
        res_data.run_id             = prev_run.run_id();
        res_data.program_version_id = prev_run.program_version_id();
        res_data.bundle_id          = prev_run.bundle_id();
        res_data.attempt            = 1;
        res_data.output             = {{"ok", true}};
        res_data.remaining_budget   = prev_run.remaining_budget();
        res_data.checkpoint         = close_cp;

        auto close_data             = copy_run_data(prev_run);
        close_data.continuation     = close_journal.continuation;
        close_data.exact_checkpoint = close_cp;
        close_data.terminal_result  = ProgramResult::create(std::move(res_data));
        close_data.journal_head     = close_journal.id;
        close_data.event_sequence   = prev_run.event_sequence() + 1;
        close_data.updated_at_ms    = close_time;
        const auto close_ev_seq     = close_data.event_sequence;
        ProgramTransitionPublication close_pub{
            ProgramRunRecord::create(std::move(close_data)),
            std::move(close_journal),
            {make_event(prev_run.run_id(), close_ev_seq, ProgramEventKind::Terminal,
                        ProgramTerminalEvent{ProgramTerminalStatus::Completed}, close_time)},
            {},
        };
        if (takeover->run_lineage) {
            mv3::attach_same_generation_lineage(close_pub, *takeover->run_lineage);
        }
        auto closed_head_data       = rel_head1.data();
        closed_head_data.epoch      = 2;
        closed_head_data.open_count = 0;
        closed_head_data.closed     = true;
        closed_head_data.closed_by  = close_pub.journal_record.id;
        transition::TransitionPlan close_tplan;
        close_tplan.run_lineage_recorded = true;
        close_tplan.lineage_head_exists  = true;
        close_tplan.closed_relation_head = ProgramChildRelationHead::create(std::move(closed_head_data));
        close_tplan.own_relation_read    = transition::TransitionPlan::RelationHeadRead{rel_head1};
        const auto close_bytes = transition::prepare_transition(
            mv3::kOwner, prev_journal.id, prev_run.continuation().fence, close_pub, nullptr, nullptr, nullptr,
            nullptr);
        ASSERT_TRUE(close_bytes.has_value());
        const transition::TransitionRequest close_req{
            mv3::kOwner, prev_journal.id, prev_run.continuation().fence, close_pub, *close_bytes,
            nullptr,     nullptr,         nullptr,                       nullptr,   true};
        const mv3::PublicationWrite close_write{close_req, close_tplan, std::nullopt, rel_head1};
        run_both_plans([&](mv3::V3OrdinalStage& stage, const mv3::V3LayoutSource& source) {
            return mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) {
                return mv3::plan_v3_publication(stage, scoped_layout, env, close_write);
            });
        });
    }
    EXPECT_EQ(direct_counts.publication_plans, 4u);
    EXPECT_EQ(direct_counts.relation_plans, 2u);
    EXPECT_EQ(direct_counts.takeover_plans, 2u);
    EXPECT_GE(direct_counts.plans_with_read_refs, 2u);

    EXPECT_TRUE(overlaps.empty()) << overlaps.front();
}

TEST(SqliteV3Layout, StageCommitsSameExpectedTupleOnMovedRefsAndStillChecksUnmovedReadRefs) {
    MemorySqliteDb sqlite_db;
    const auto     config = config_with_k(3);
    mv3::MemoryV3Codec codec(config, mv3::KeptScopeOptions{static_cast<std::size_t>(config.kept_scopes_budget_bytes)});
    mv3::V3CodecEnv    env = mv3::make_v3_codec_env(codec);

    mv3::MemoryV3Layout mem_layout(mv3::LayoutOptions{3});
    SqliteLayoutSource  sql_source(sqlite_db.db);

    const auto append_moved_expectations = [](mv3::WritePlan& plan, bool twice_on_run) {
        for (const auto& move : plan.run_moves) {
            plan.read_refs.push_back(mv3::PlannedReadRef{rv3::StreamKind::Run, move.run, move.expected});
            if (twice_on_run) {
                plan.read_refs.push_back(mv3::PlannedReadRef{rv3::StreamKind::Run, move.run, move.expected});
            }
        }
        for (const auto& move : plan.lineage_moves) {
            plan.read_refs.push_back(mv3::PlannedReadRef{rv3::StreamKind::Lineage, move.lineage, move.expected});
        }
        for (const auto& move : plan.relation_moves) {
            plan.read_refs.push_back(
                mv3::PlannedReadRef{rv3::StreamKind::Relation, move.subject.ordinal, move.expected});
        }
    };

    const auto run_both_pub = [&](const mv3::PublicationWrite& pub, bool duplicate_moved) {
        mv3::Stage                 mem_raw = mem_layout.begin_stage();
        mv3::MemoryV3StageAdapter  mem_stage(mem_raw);
        mv3::MemoryV3LayoutAdapter mem_adapter(mem_layout);
        SqliteStage                sql_stage(sqlite_db.db);

        mv3::WritePlan m_plan = mv3::with_v3_read_scope(mem_adapter, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(mem_stage, scoped_layout, env, pub);
        });
        mv3::WritePlan s_plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(sql_stage, scoped_layout, env, pub);
        });
        if (duplicate_moved) {
            append_moved_expectations(m_plan, true);
            append_moved_expectations(s_plan, true);
        }
        mv3::apply_v3_write_plan(mem_stage, m_plan);
        mv3::apply_v3_write_plan(sql_stage, s_plan);

        const auto m_verdict = mem_raw.check();
        ASSERT_TRUE(m_verdict.ok()) << m_verdict.detail;
        ASSERT_TRUE(mem_raw.commit());
        const auto s_res = commit_sqlite_stage(sqlite_db.db, sql_stage);
        ASSERT_TRUE(s_res.ok()) << s_res.verdict.detail;
    };

    const auto run_both_rel = [&](const mv3::RelationWrite& rel) {
        mv3::Stage                 mem_raw = mem_layout.begin_stage();
        mv3::MemoryV3StageAdapter  mem_stage(mem_raw);
        mv3::MemoryV3LayoutAdapter mem_adapter(mem_layout);
        SqliteStage                sql_stage(sqlite_db.db);

        mv3::WritePlan m_plan = mv3::with_v3_read_scope(mem_adapter, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(mem_stage, scoped_layout, env, rel);
        });
        mv3::WritePlan s_plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(sql_stage, scoped_layout, env, rel);
        });
        append_moved_expectations(m_plan, false);
        append_moved_expectations(s_plan, false);
        mv3::apply_v3_write_plan(mem_stage, m_plan);
        mv3::apply_v3_write_plan(sql_stage, s_plan);

        const auto m_verdict = mem_raw.check();
        ASSERT_TRUE(m_verdict.ok()) << m_verdict.detail;
        ASSERT_TRUE(mem_raw.commit());
        const auto s_res = commit_sqlite_stage(sqlite_db.db, sql_stage);
        ASSERT_TRUE(s_res.ok()) << s_res.verdict.detail;
    };

    // 1. Create run + lineage refs from nullopt alongside matching nullopt read expectations.
    auto pub1 = make_first_pub(kOwnerA, "run-a", 10);
    attach_initial_lineage(pub1);
    const auto bytes1 = transition::prepare_transition(kOwnerA, {}, 1, pub1, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(bytes1.has_value());
    {
        const transition::TransitionRequest req{
            kOwnerA, {}, 1, pub1, *bytes1, nullptr, nullptr, nullptr, nullptr, true};
        transition::TransitionPlan tx;
        tx.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
        run_both_pub({req, tx, std::nullopt, std::nullopt}, true);
    }

    // 2. Create relation ref from nullopt alongside matching nullopt read expectation and unmoved parent read ref.
    const auto res_budget = transition::child_permanent_reservation(child_grant());
    ASSERT_TRUE(res_budget.has_value());
    const auto child_publishing =
        ProgramChildRecord{"child-1", hex_digest('7'), "link-1",
                           ProgramPersistedInvocation{{{"child", 1}}, child_grant(), "trace-c1", "run-a", 1},
                           ProgramChildState::Publishing};
    const auto rel_row1 = ProgramChildRelation::create(
        ProgramChildRelationData{std::string(kOwnerA), "run-a", 0, child_publishing, 1});
    auto rel_head1_data             = ProgramChildRelationHead::empty(kOwnerA, "run-a").data();
    rel_head1_data.epoch            = 1;
    rel_head1_data.count            = 1;
    rel_head1_data.open_count       = 1;
    rel_head1_data.committed_budget = *res_budget;
    const auto rel_head1            = ProgramChildRelationHead::create(std::move(rel_head1_data));
    {
        const transition::RunRefRead parent_read{
            "run-a", pub1.journal_record.sequence, pub1.run_record.continuation().fence, pub1.journal_record.id};
        run_both_rel({kOwnerA, rel_row1, rel_head1, std::nullopt, parent_read});
    }

    // 3. Update run + lineage refs alongside matching RefTuple read expectations (run expected twice).
    auto pub2 = make_next_pub(pub1, 20);
    attach_same_generation_lineage(pub2, *pub1.run_lineage);
    const auto bytes2 = transition::prepare_transition(
        kOwnerA, pub1.journal_record.id, 1, pub2, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(bytes2.has_value());
    {
        const transition::TransitionRequest req{
            kOwnerA, pub1.journal_record.id, 1, pub2, *bytes2, nullptr, nullptr, nullptr, nullptr, true};
        transition::TransitionPlan tx;
        tx.run_lineage_recorded = true;
        tx.lineage_head_exists  = true;
        tx.own_relation_read    = transition::TransitionPlan::RelationHeadRead{rel_head1};
        run_both_pub({req, tx, std::nullopt, rel_head1}, true);
    }

    // 4. Update relation ref alongside matching RefTuple read expectation and unmoved parent read ref.
    auto child_dispatched  = child_publishing;
    child_dispatched.state = ProgramChildState::Dispatched;
    const auto rel_row2    = ProgramChildRelation::create(
        ProgramChildRelationData{std::string(kOwnerA), "run-a", 0, child_dispatched, 2});
    auto rel_head2_data             = rel_head1.data();
    rel_head2_data.epoch            = 2;
    const auto rel_head2            = ProgramChildRelationHead::create(std::move(rel_head2_data));
    {
        const transition::RunRefRead parent_read{
            "run-a", pub2.journal_record.sequence, pub2.run_record.continuation().fence, pub2.journal_record.id};
        run_both_rel({kOwnerA, rel_row2, rel_head2, rel_head1, parent_read});
    }

    // 5. Publish a second run so an unmoved run ref can be expected and mutated right before read-set check.
    const auto pub_b  = make_first_pub(kOwnerA, "run-b", 15);
    const auto bytes_b = transition::prepare_transition(kOwnerA, {}, 1, pub_b, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(bytes_b.has_value());
    {
        const transition::TransitionRequest req{
            kOwnerA, {}, 1, pub_b, *bytes_b, nullptr, nullptr, nullptr, nullptr, true};
        transition::TransitionPlan tx;
        tx.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
        run_both_pub({req, tx, std::nullopt, std::nullopt}, false);
    }

    const mv3::MemoryV3LayoutAdapter    mem_adapter(mem_layout);
    const std::vector<std::string_view> owners{kOwnerA};
    const std::vector<std::string_view> runs{"run-a", "run-b", "child-1"};
    const std::string lineage_owned = program_run_lineage_id(kOwnerA, "run-a");
    const std::vector<std::string_view> lineages{lineage_owned};
    expect_layout_sources_equal(mem_adapter, sql_source, owners, runs, lineages, {});
    expect_store_reads_equal(env, mem_adapter, sql_source, kOwnerA, runs,
                             program_run_lineage_id(kOwnerA, "run-a"), "child-1", {});

    // 6. Unmoved read expectation is still checked after moved refs advance.
    const auto sql_owner = sql_source.find_owner(kOwnerA);
    ASSERT_TRUE(sql_owner.has_value());
    const auto sql_run_b = sql_source.find_run(*sql_owner, "run-b");
    ASSERT_TRUE(sql_run_b.has_value());

    auto pub3 = make_next_pub(pub2, 30);
    attach_same_generation_lineage(pub3, *pub2.run_lineage);
    const auto bytes3 = transition::prepare_transition(
        kOwnerA, pub2.journal_record.id, 1, pub3, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(bytes3.has_value());
    {
        const transition::TransitionRequest req{
            kOwnerA, pub2.journal_record.id, 1, pub3, *bytes3, nullptr, nullptr, nullptr, nullptr, true};
        transition::TransitionPlan tx;
        tx.run_lineage_recorded = true;
        tx.lineage_head_exists  = true;
        tx.own_relation_read    = transition::TransitionPlan::RelationHeadRead{rel_head2};

        SqliteStage    sql_stage(sqlite_db.db);
        mv3::WritePlan s_plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(
                sql_stage, scoped_layout, env, mv3::PublicationWrite{req, tx, std::nullopt, rel_head2});
        });
        append_moved_expectations(s_plan, true);
        s_plan.read_refs.push_back(
            mv3::PlannedReadRef{rv3::StreamKind::Run, *sql_run_b,
                                mv3::RefTuple{1, std::uint64_t{1}, pub_b.journal_record.id}});
        mv3::apply_v3_write_plan(sql_stage, s_plan);

        SqliteWriteOptions write_opts;
        write_opts.manage_transaction    = true;
        write_opts.before_read_set_check = [&](sqlite3* tx_db) {
            const std::string sql =
                "UPDATE run_ref SET fence = fence + 1 WHERE run_ordinal = " + std::to_string(*sql_run_b) + ";";
            char* err = nullptr;
            ASSERT_EQ(sqlite3_exec(tx_db, sql.c_str(), nullptr, nullptr, &err), SQLITE_OK) << (err ? err : "");
            sqlite3_free(err);
        };
        const auto res = commit_sqlite_stage(sqlite_db.db, sql_stage, write_opts);
        EXPECT_FALSE(res.ok());
        EXPECT_EQ(res.verdict.kind, mv3::VerdictKind::RefMismatch);
        ASSERT_EQ(res.verdict.refs.size(), 1U);
        EXPECT_EQ(res.verdict.refs[0].kind, rv3::StreamKind::Run);
        EXPECT_EQ(res.verdict.refs[0].subject, *sql_run_b);
        EXPECT_TRUE(res.verdict.refs[0].fence_differs);
        EXPECT_NE(sqlite3_get_autocommit(sqlite_db.db), 0);
        EXPECT_FALSE(sql_stage.committed());
    }
    expect_layout_sources_equal(mem_adapter, sql_source, owners, runs, lineages, {});
}

TEST(SqliteV3Layout, ValidateV3StageRefusesConflictingRefExpectationsBeforeAnySourceReadOrSqlStatement) {
    struct CountingLayoutSource final : public mv3::V3LayoutSource {
        mutable std::size_t calls = 0;

        [[nodiscard]] std::uint64_t serial() const noexcept override {
            ++calls;
            return 0;
        }
        [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t, std::string_view) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t, std::string_view) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] bool has_owner(std::uint64_t) const override {
            ++calls;
            return false;
        }
        [[nodiscard]] std::uint64_t next_ordinal(mv3::OrdinalSpace) const override {
            ++calls;
            return 0;
        }
        [[nodiscard]] std::optional<mv3::RunRef> run_ref(std::uint64_t) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::optional<mv3::RelationRef> relation_ref(mv3::RelationSubject) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::optional<mv3::LineageRef> lineage_ref(std::uint64_t) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t, std::uint64_t,
                                                                     std::string_view) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::optional<std::uint64_t> capsule_segment(std::uint64_t, std::uint64_t,
                                                                   std::string_view) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(std::uint64_t, std::uint64_t,
                                                                          std::string_view) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::optional<mv3::GenerationLocator> generation(std::uint64_t, std::uint64_t,
                                                                       std::uint64_t) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t, mv3::RelationSubject,
                                                                 std::uint64_t) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] bool has_child_row(std::uint64_t, mv3::RelationSubject, std::uint64_t,
                                         std::uint64_t) const override {
            ++calls;
            return false;
        }
        [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> children_of(
            std::uint64_t, mv3::RelationSubject) const override {
            ++calls;
            return {};
        }
        [[nodiscard]] std::optional<mv3::StoredSegmentColumns> segment_columns(
            const rv3::SegmentKey&) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::optional<std::uint64_t> head_sequence(rv3::StreamKind, std::uint64_t) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::optional<rv3::StreamHead> head(rv3::StreamKind, std::uint64_t) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] std::unique_ptr<rv3::SegmentSource> open_write_source(
            std::span<const mv3::StreamId>) const override {
            ++calls;
            throw std::logic_error("unexpected open_write_source");
        }
        [[nodiscard]] std::unique_ptr<rv3::SegmentSource> open_point_read_source(
            const rv3::SegmentKey&) const override {
            ++calls;
            throw std::logic_error("unexpected open_point_read_source");
        }
        [[nodiscard]] std::optional<mv3::SharedBlobRow> find_shared_blob(std::uint64_t,
                                                                         std::string_view) const override {
            ++calls;
            return std::nullopt;
        }
        [[nodiscard]] bool has_segment_blob_edge(std::uint64_t, rv3::StreamKind, std::uint64_t, std::uint64_t,
                                                 std::string_view) const override {
            ++calls;
            return false;
        }
    };

    struct SqlTraceGuard {
        sqlite3* db         = nullptr;
        int      stmt_count = 0;

        static int on_trace(unsigned, void* ctx, void*, void*) {
            ++(*static_cast<int*>(ctx));
            return 0;
        }

        explicit SqlTraceGuard(sqlite3* handle) : db(handle) {
            sqlite3_trace_v2(db, SQLITE_TRACE_STMT, &on_trace, &stmt_count);
        }
        ~SqlTraceGuard() { sqlite3_trace_v2(db, 0, nullptr, nullptr); }
    };

    MemorySqliteDb sqlite_db;
    const auto     config = config_with_k(3);
    mv3::MemoryV3Codec codec(config, mv3::KeptScopeOptions{static_cast<std::size_t>(config.kept_scopes_budget_bytes)});
    mv3::V3CodecEnv    env = mv3::make_v3_codec_env(codec);

    mv3::MemoryV3Layout mem_layout(mv3::LayoutOptions{3});
    SqliteLayoutSource  sql_source(sqlite_db.db);

    std::atomic<int> mem_commits{0};
    std::atomic<int> sql_commits{0};
    const auto       mem_action = std::make_shared<RecordingCommitAction>(mem_commits);
    const auto       sql_action = std::make_shared<RecordingCommitAction>(sql_commits);

    const auto verify_conflicting_pub = [&](std::string_view label, const mv3::PublicationWrite& pub,
                                            auto&& mutate_plan) {
        SCOPED_TRACE(label);
        mv3::Stage                 mem_raw = mem_layout.begin_stage();
        mv3::MemoryV3StageAdapter  mem_stage(mem_raw);
        mv3::MemoryV3LayoutAdapter mem_adapter(mem_layout);
        SqliteStage                sql_stage(sqlite_db.db);

        mv3::WritePlan m_plan = mv3::with_v3_read_scope(mem_adapter, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(mem_stage, scoped_layout, env, pub);
        });
        mv3::WritePlan s_plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(sql_stage, scoped_layout, env, pub);
        });
        mutate_plan(m_plan);
        mutate_plan(s_plan);
        mv3::apply_v3_write_plan(mem_stage, m_plan);
        mv3::apply_v3_write_plan(sql_stage, s_plan);
        mem_raw.after_commit(mem_action);
        sql_stage.after_commit(sql_action);

        CountingLayoutSource counting;
        const auto           shared_verdict = mv3::validate_v3_stage(counting, sql_stage.state().staged);
        EXPECT_FALSE(shared_verdict.ok());
        EXPECT_EQ(shared_verdict.kind, mv3::VerdictKind::ConflictingRefExpectation);
        EXPECT_FALSE(shared_verdict.detail.empty());
        EXPECT_EQ(counting.calls, 0U);

        const auto mem_before_actions = mem_commits.load();
        const auto m_verdict          = mem_raw.check();
        EXPECT_FALSE(m_verdict.ok());
        EXPECT_EQ(m_verdict.kind, mv3::VerdictKind::ConflictingRefExpectation);
        EXPECT_FALSE(m_verdict.detail.empty());
        EXPECT_FALSE(mem_raw.commit());
        EXPECT_EQ(mem_commits.load(), mem_before_actions);

        const auto    sql_before_actions = sql_commits.load();
        SqlTraceGuard trace(sqlite_db.db);
        const auto    s_check = sql_stage.check();
        EXPECT_FALSE(s_check.ok());
        EXPECT_EQ(s_check.kind, mv3::VerdictKind::ConflictingRefExpectation);
        EXPECT_FALSE(s_check.detail.empty());
        EXPECT_EQ(trace.stmt_count, 0);

        const auto s_commit = commit_sqlite_stage(sqlite_db.db, sql_stage);
        EXPECT_FALSE(s_commit.ok());
        EXPECT_EQ(s_commit.verdict.kind, mv3::VerdictKind::ConflictingRefExpectation);
        EXPECT_FALSE(s_commit.verdict.detail.empty());
        EXPECT_EQ(trace.stmt_count, 0);
        EXPECT_FALSE(sql_stage.committed());
        EXPECT_NE(sqlite3_get_autocommit(sqlite_db.db), 0);
        EXPECT_EQ(sql_commits.load(), sql_before_actions);
    };

    const auto verify_conflicting_rel = [&](std::string_view label, const mv3::RelationWrite& rel,
                                            auto&& mutate_plan) {
        SCOPED_TRACE(label);
        mv3::Stage                 mem_raw = mem_layout.begin_stage();
        mv3::MemoryV3StageAdapter  mem_stage(mem_raw);
        mv3::MemoryV3LayoutAdapter mem_adapter(mem_layout);
        SqliteStage                sql_stage(sqlite_db.db);

        mv3::WritePlan m_plan = mv3::with_v3_read_scope(mem_adapter, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(mem_stage, scoped_layout, env, rel);
        });
        mv3::WritePlan s_plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(sql_stage, scoped_layout, env, rel);
        });
        mutate_plan(m_plan);
        mutate_plan(s_plan);
        mv3::apply_v3_write_plan(mem_stage, m_plan);
        mv3::apply_v3_write_plan(sql_stage, s_plan);
        mem_raw.after_commit(mem_action);
        sql_stage.after_commit(sql_action);

        CountingLayoutSource counting;
        const auto           shared_verdict = mv3::validate_v3_stage(counting, sql_stage.state().staged);
        EXPECT_FALSE(shared_verdict.ok());
        EXPECT_EQ(shared_verdict.kind, mv3::VerdictKind::ConflictingRefExpectation);
        EXPECT_FALSE(shared_verdict.detail.empty());
        EXPECT_EQ(counting.calls, 0U);

        const auto mem_before_actions = mem_commits.load();
        const auto m_verdict          = mem_raw.check();
        EXPECT_FALSE(m_verdict.ok());
        EXPECT_EQ(m_verdict.kind, mv3::VerdictKind::ConflictingRefExpectation);
        EXPECT_FALSE(m_verdict.detail.empty());
        EXPECT_FALSE(mem_raw.commit());
        EXPECT_EQ(mem_commits.load(), mem_before_actions);

        const auto    sql_before_actions = sql_commits.load();
        SqlTraceGuard trace(sqlite_db.db);
        const auto    s_check = sql_stage.check();
        EXPECT_FALSE(s_check.ok());
        EXPECT_EQ(s_check.kind, mv3::VerdictKind::ConflictingRefExpectation);
        EXPECT_FALSE(s_check.detail.empty());
        EXPECT_EQ(trace.stmt_count, 0);

        const auto s_commit = commit_sqlite_stage(sqlite_db.db, sql_stage);
        EXPECT_FALSE(s_commit.ok());
        EXPECT_EQ(s_commit.verdict.kind, mv3::VerdictKind::ConflictingRefExpectation);
        EXPECT_FALSE(s_commit.verdict.detail.empty());
        EXPECT_EQ(trace.stmt_count, 0);
        EXPECT_FALSE(sql_stage.committed());
        EXPECT_NE(sqlite3_get_autocommit(sqlite_db.db), 0);
        EXPECT_EQ(sql_commits.load(), sql_before_actions);
    };

    // 1. Create-path conflicts (move expects nullopt, expectation asserts a tuple).
    auto pub1 = make_first_pub(kOwnerA, "run-seed", 10);
    attach_initial_lineage(pub1);
    const auto bytes1 = transition::prepare_transition(kOwnerA, {}, 1, pub1, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(bytes1.has_value());
    const transition::TransitionRequest req1{
        kOwnerA, {}, 1, pub1, *bytes1, nullptr, nullptr, nullptr, nullptr, true};
    transition::TransitionPlan tx1;
    tx1.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
    const mv3::PublicationWrite pub1_write{req1, tx1, std::nullopt, std::nullopt};

    verify_conflicting_pub("run create vs present expectation", pub1_write, [](mv3::WritePlan& plan) {
        ASSERT_EQ(plan.run_moves.size(), 1U);
        plan.read_refs.push_back(
            mv3::PlannedReadRef{rv3::StreamKind::Run, plan.run_moves[0].run,
                                mv3::RefTuple{1, std::uint64_t{1}, hex_digest('e')}});
    });
    verify_conflicting_pub("lineage create vs present expectation", pub1_write, [](mv3::WritePlan& plan) {
        ASSERT_EQ(plan.lineage_moves.size(), 1U);
        plan.read_refs.push_back(
            mv3::PlannedReadRef{rv3::StreamKind::Lineage, plan.lineage_moves[0].lineage,
                                mv3::RefTuple{1, std::nullopt, hex_digest('e')}});
    });

    const auto res_budget = transition::child_permanent_reservation(child_grant());
    ASSERT_TRUE(res_budget.has_value());
    const auto child1 =
        ProgramChildRecord{"child-seed", hex_digest('7'), "link-seed",
                           ProgramPersistedInvocation{{{"child", 1}}, child_grant(), "trace-s", "run-seed", 1},
                           ProgramChildState::Publishing};
    const auto rel_row1 = ProgramChildRelation::create(
        ProgramChildRelationData{std::string(kOwnerA), "run-seed", 0, child1, 1});
    auto rel_head1_data             = ProgramChildRelationHead::empty(kOwnerA, "run-seed").data();
    rel_head1_data.epoch            = 1;
    rel_head1_data.count            = 1;
    rel_head1_data.open_count       = 1;
    rel_head1_data.committed_budget = *res_budget;
    const auto rel_head1            = ProgramChildRelationHead::create(std::move(rel_head1_data));
    verify_conflicting_rel(
        "relation create vs present expectation",
        mv3::RelationWrite{kOwnerA, rel_row1, rel_head1, std::nullopt, std::nullopt},
        [](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.relation_moves.size(), 1U);
            plan.read_refs.push_back(
                mv3::PlannedReadRef{rv3::StreamKind::Relation, plan.relation_moves[0].subject.ordinal,
                                    mv3::RefTuple{1, std::nullopt, hex_digest('e')}});
        });
    EXPECT_EQ(sqlite_db.count_rows("run"), 0);
    EXPECT_EQ(sqlite_db.count_rows("run_segment"), 0);

    // Commit seed publication and seed relation.
    {
        mv3::Stage                 mem_raw = mem_layout.begin_stage();
        mv3::MemoryV3StageAdapter  mem_stage(mem_raw);
        mv3::MemoryV3LayoutAdapter mem_adapter(mem_layout);
        SqliteStage                sql_stage(sqlite_db.db);
        mv3::apply_v3_write_plan(mem_stage, mv3::with_v3_read_scope(mem_adapter, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(mem_stage, scoped_layout, env, pub1_write);
        }));
        mv3::apply_v3_write_plan(sql_stage, mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(sql_stage, scoped_layout, env, pub1_write);
        }));
        ASSERT_TRUE(mem_raw.check().ok() && mem_raw.commit());
        ASSERT_TRUE(commit_sqlite_stage(sqlite_db.db, sql_stage).ok());
    }
    {
        const mv3::RelationWrite rel1_write{
            kOwnerA, rel_row1, rel_head1, std::nullopt,
            transition::RunRefRead{"run-seed", pub1.journal_record.sequence, 1, pub1.journal_record.id}};
        mv3::Stage                 mem_raw = mem_layout.begin_stage();
        mv3::MemoryV3StageAdapter  mem_stage(mem_raw);
        mv3::MemoryV3LayoutAdapter mem_adapter(mem_layout);
        SqliteStage                sql_stage(sqlite_db.db);
        mv3::apply_v3_write_plan(mem_stage, mv3::with_v3_read_scope(mem_adapter, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(mem_stage, scoped_layout, env, rel1_write);
        }));
        mv3::apply_v3_write_plan(sql_stage, mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(sql_stage, scoped_layout, env, rel1_write);
        }));
        ASSERT_TRUE(mem_raw.check().ok() && mem_raw.commit());
        ASSERT_TRUE(commit_sqlite_stage(sqlite_db.db, sql_stage).ok());
    }

    // 2. Update-path conflicts across Run (nullopt, sequence, fence, head_id, repeated-then-conflicting), Lineage, Relation.
    auto pub2 = make_next_pub(pub1, 20);
    attach_same_generation_lineage(pub2, *pub1.run_lineage);
    const auto bytes2 = transition::prepare_transition(
        kOwnerA, pub1.journal_record.id, 1, pub2, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(bytes2.has_value());
    const transition::TransitionRequest req2{
        kOwnerA, pub1.journal_record.id, 1, pub2, *bytes2, nullptr, nullptr, nullptr, nullptr, true};
    transition::TransitionPlan tx2;
    tx2.run_lineage_recorded = true;
    tx2.lineage_head_exists  = true;
    tx2.own_relation_read    = transition::TransitionPlan::RelationHeadRead{rel_head1};
    const mv3::PublicationWrite pub2_write{req2, tx2, std::nullopt, rel_head1};

    verify_conflicting_pub("run update vs nullopt expectation", pub2_write, [](mv3::WritePlan& plan) {
        ASSERT_EQ(plan.run_moves.size(), 1U);
        plan.read_refs.push_back(mv3::PlannedReadRef{rv3::StreamKind::Run, plan.run_moves[0].run, std::nullopt});
    });
    verify_conflicting_pub("run update vs sequence mismatch", pub2_write, [](mv3::WritePlan& plan) {
        ASSERT_EQ(plan.run_moves.size(), 1U);
        ASSERT_TRUE(plan.run_moves[0].expected.has_value());
        mv3::RefTuple wrong = *plan.run_moves[0].expected;
        wrong.sequence += 1;
        plan.read_refs.push_back(mv3::PlannedReadRef{rv3::StreamKind::Run, plan.run_moves[0].run, wrong});
    });
    verify_conflicting_pub("run update vs fence mismatch", pub2_write, [](mv3::WritePlan& plan) {
        ASSERT_EQ(plan.run_moves.size(), 1U);
        ASSERT_TRUE(plan.run_moves[0].expected.has_value());
        mv3::RefTuple wrong = *plan.run_moves[0].expected;
        wrong.fence = *wrong.fence + 1;
        plan.read_refs.push_back(mv3::PlannedReadRef{rv3::StreamKind::Run, plan.run_moves[0].run, wrong});
    });
    verify_conflicting_pub("run update vs head_id mismatch", pub2_write, [](mv3::WritePlan& plan) {
        ASSERT_EQ(plan.run_moves.size(), 1U);
        ASSERT_TRUE(plan.run_moves[0].expected.has_value());
        mv3::RefTuple wrong = *plan.run_moves[0].expected;
        wrong.head_id       = hex_digest('e');
        plan.read_refs.push_back(mv3::PlannedReadRef{rv3::StreamKind::Run, plan.run_moves[0].run, wrong});
    });
    verify_conflicting_pub("run update repeated match then conflicting", pub2_write, [](mv3::WritePlan& plan) {
        ASSERT_EQ(plan.run_moves.size(), 1U);
        ASSERT_TRUE(plan.run_moves[0].expected.has_value());
        plan.read_refs.push_back(
            mv3::PlannedReadRef{rv3::StreamKind::Run, plan.run_moves[0].run, plan.run_moves[0].expected});
        mv3::RefTuple wrong = *plan.run_moves[0].expected;
        wrong.head_id       = hex_digest('e');
        plan.read_refs.push_back(mv3::PlannedReadRef{rv3::StreamKind::Run, plan.run_moves[0].run, wrong});
    });
    verify_conflicting_pub("lineage update vs nullopt expectation", pub2_write, [](mv3::WritePlan& plan) {
        ASSERT_EQ(plan.lineage_moves.size(), 1U);
        plan.read_refs.push_back(
            mv3::PlannedReadRef{rv3::StreamKind::Lineage, plan.lineage_moves[0].lineage, std::nullopt});
    });
    verify_conflicting_pub("lineage update vs head_id mismatch", pub2_write, [](mv3::WritePlan& plan) {
        ASSERT_EQ(plan.lineage_moves.size(), 1U);
        ASSERT_TRUE(plan.lineage_moves[0].expected.has_value());
        mv3::RefTuple wrong = *plan.lineage_moves[0].expected;
        wrong.head_id       = hex_digest('e');
        plan.read_refs.push_back(mv3::PlannedReadRef{rv3::StreamKind::Lineage, plan.lineage_moves[0].lineage, wrong});
    });

    auto child2       = child1;
    child2.state      = ProgramChildState::Dispatched;
    const auto row2   = ProgramChildRelation::create(
        ProgramChildRelationData{std::string(kOwnerA), "run-seed", 0, child2, 2});
    auto head2_data   = rel_head1.data();
    head2_data.epoch  = 2;
    const auto head2  = ProgramChildRelationHead::create(std::move(head2_data));
    const mv3::RelationWrite rel2_write{
        kOwnerA, row2, head2, rel_head1,
        transition::RunRefRead{"run-seed", pub1.journal_record.sequence, 1, pub1.journal_record.id}};

    verify_conflicting_rel("relation update vs nullopt expectation", rel2_write, [](mv3::WritePlan& plan) {
        ASSERT_EQ(plan.relation_moves.size(), 1U);
        plan.read_refs.push_back(
            mv3::PlannedReadRef{rv3::StreamKind::Relation, plan.relation_moves[0].subject.ordinal, std::nullopt});
    });
    verify_conflicting_rel("relation update vs sequence mismatch", rel2_write, [](mv3::WritePlan& plan) {
        ASSERT_EQ(plan.relation_moves.size(), 1U);
        ASSERT_TRUE(plan.relation_moves[0].expected.has_value());
        mv3::RefTuple wrong = *plan.relation_moves[0].expected;
        wrong.sequence += 1;
        plan.read_refs.push_back(
            mv3::PlannedReadRef{rv3::StreamKind::Relation, plan.relation_moves[0].subject.ordinal, wrong});
    });

    EXPECT_EQ(sqlite_db.count_rows("run_segment"), 1);
    EXPECT_EQ(sqlite_db.count_rows("lineage_segment"), 1);
    EXPECT_EQ(sqlite_db.count_rows("relation_segment"), 1);
    const mv3::MemoryV3LayoutAdapter    mem_adapter(mem_layout);
    const std::vector<std::string_view> owners{kOwnerA};
    const std::vector<std::string_view> runs{"run-seed", "child-seed"};
    const std::string lineage_owned = program_run_lineage_id(kOwnerA, "run-seed");
    const std::vector<std::string_view> lineages{lineage_owned};
    expect_layout_sources_equal(mem_adapter, sql_source, owners, runs, lineages, {});
}

}  // namespace
}  // namespace neograph::program::detail::sqlite_v3

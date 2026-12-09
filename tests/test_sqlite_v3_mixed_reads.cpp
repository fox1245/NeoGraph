#include "fixtures/memory_store_shadow.h"
#include "fixtures/memory_v3_reads_fixtures.h"

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_store_shadow.h"
#include "sqlite_v3_writer.h"
#include "transition_validator.h"

#include <neograph/hook.h>
#include <neograph/hook_outbox.h>
#include <neograph/program/sqlite_transition_store.h>
#include <neograph/program/transition_store.h>

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3 {
namespace {

namespace fs  = std::filesystem;
namespace mv3 = neograph::program::detail::memory_v3;
namespace rv3 = neograph::program::detail::record_v3;

constexpr std::string_view kOwner = "owner-a";

struct TempDir {
    fs::path path;

    TempDir() {
        static std::atomic<std::uint64_t> counter{0};
        const auto id  = counter.fetch_add(1, std::memory_order_relaxed);
        const auto now = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        path           = fs::temp_directory_path() /
               ("neograph-sqlite-mixed-reads-" + std::to_string(static_cast<unsigned long>(::getpid())) + "-" +
                std::to_string(now) + "-" + std::to_string(id));
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }

    TempDir(const TempDir&)            = delete;
    TempDir& operator=(const TempDir&) = delete;
};

void exec_sql(sqlite3* db, std::string_view sql) {
    char* error = nullptr;
    if (sqlite3_exec(db, std::string(sql).c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
        const std::string msg = error ? error : sqlite3_errmsg(db);
        sqlite3_free(error);
        throw std::runtime_error("exec_sql failed: " + msg);
    }
}

void exec_sql_with_blob(sqlite3* db, std::string_view sql, std::string_view blob) {
    sqlite3_stmt* stmt = nullptr;
    const std::string copy(sql);
    if (sqlite3_prepare_v2(db, copy.c_str(), static_cast<int>(copy.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const char* ptr = blob.empty() ? "" : blob.data();
    if (sqlite3_bind_blob(stmt, 1, ptr, static_cast<int>(blob.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

void exec_sql_insert_v2_lease(sqlite3*                     db,
                              std::string_view             owner_scope,
                              std::string_view             run_id,
                              const ProgramExecutionLease& lease) {
    static constexpr std::string_view kSql =
        "INSERT INTO program_execution_leases_v1(owner_scope, run_id, lease_id, lease_bytes) VALUES(?1, ?2, ?3, ?4);";
    sqlite3_stmt*     stmt = nullptr;
    const std::string sql(kSql);
    if (sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const std::string bytes = lease.serialize_canonical();
    const int b1 = sqlite3_bind_text(stmt, 1, owner_scope.data(), static_cast<int>(owner_scope.size()), SQLITE_TRANSIENT);
    const int b2 = sqlite3_bind_text(stmt, 2, run_id.data(), static_cast<int>(run_id.size()), SQLITE_TRANSIENT);
    const int b3 = sqlite3_bind_text(stmt, 3, lease.id().data(), static_cast<int>(lease.id().size()), SQLITE_TRANSIENT);
    const int b4 = sqlite3_bind_blob(stmt, 4, bytes.empty() ? "" : bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT);
    if (b1 != SQLITE_OK || b2 != SQLITE_OK || b3 != SQLITE_OK || b4 != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

std::int64_t query_i64(sqlite3* db, std::string_view sql) {
    sqlite3_stmt* stmt = nullptr;
    const std::string copy(sql);
    if (sqlite3_prepare_v2(db, copy.c_str(), static_cast<int>(copy.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const std::int64_t val = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return val;
}

RunBudget large_parent_budget() { return {100000, 10000, 10000, 100, 1000, 1000, 20, 10, 20}; }

RunBudget permanent_only(RunBudget b) {
    b.max_concurrency  = 0;
    b.max_child_depth  = 0;
    b.max_node_retries = std::nullopt;
    return b;
}

ProgramContextPublication make_context_pub(const std::string&         run_id,
                                           std::uint64_t              sequence,
                                           std::optional<std::string> predecessor_id = std::nullopt) {
    neograph::ContextArtifactData ad;
    ad.kind          = neograph::ContextArtifactKind::RequiredSkill;
    ad.producer_id   = "skill-loader";
    ad.source_digest = mv3::digest('1');
    ad.media_type    = "text/markdown";
    ad.placement     = neograph::ContextPlacement::BeforeHistory;
    ad.priority      = 100;
    ad.required      = true;
    ad.content       = neograph::json{{"skill", "review"}, {"text", "check"}};
    const auto art   = neograph::ContextArtifact::create(std::move(ad));

    neograph::ContextEpochData ed;
    ed.run_id               = run_id;
    ed.sequence             = sequence;
    ed.predecessor_id       = std::move(predecessor_id);
    ed.feed_id              = "feed-main";
    ed.raw_from_sequence    = 1;
    ed.raw_through_sequence = sequence;
    ed.raw_window_digest    = mv3::digest('5');
    ed.artifact_ids      = {art.id()};
    const auto epoch     = neograph::ContextEpoch::create(std::move(ed));

    neograph::ContextAssemblyReceiptData rd;
    rd.context_epoch_id            = epoch.id();
    rd.normalized_request_digest   = mv3::digest('a');
    rd.message_window_digest       = mv3::digest('b');
    rd.artifact_ids                = epoch.artifact_ids();
    rd.required_skill_artifact_ids = {art.id()};
    rd.raw_from_sequence           = epoch.raw_from_sequence();
    rd.raw_through_sequence        = epoch.raw_through_sequence();
    rd.estimated_input_tokens      = 1500;
    rd.mandatory_input_tokens      = 120;
    const auto receipt             = neograph::ContextAssemblyReceipt::create(std::move(rd), epoch, {art});
    return ProgramContextPublication{epoch, {art}, receipt};
}

HookOutboxEntry make_hook_entry(std::string_view owner_scope, std::string_view run_id, std::string_view) {
    const auto event = neograph::RuntimeEvent::create(
        {{}, 1, neograph::HookPhase::BeforeTerminalPublication, "program_terminal",
         std::string(owner_scope), std::string(run_id), json{{"step", 1}}});
    const auto invocation = neograph::HookInvocation::create(
        {{}, mv3::digest('f'), event.id(), "audit", neograph::HookPhase::BeforeTerminalPublication,
         neograph::HookDelivery::BlockingMandatory, neograph::HookFailureMode::FailClosed,
         neograph::HookIdempotency::NonIdempotent, neograph::ToolEffectClass::ExternalWrite, {}, {}, json::object()});
    neograph::InMemoryHookJournal journal;
    return journal.enqueue(invocation, event, 2,
                           std::chrono::system_clock::time_point(std::chrono::milliseconds(1000000)));
}

MigrationPlan make_migration_plan(std::string_view owner_scope) {
    MigrationPlanData data;
    data.source_version_id = mv3::digest('a');
    data.target_version_id = mv3::digest('1');
    data.owner_scope       = std::string(owner_scope);
    data.compatibility     = MigrationCompatibility::ForkCompatible;
    data.mappings.push_back(MigrationMapping{
        MigrationDimension::Channels, "exact_channel_reducer_and_presence",
        json{{"channel", "counter"}}, json{{"channel", "counter"}, {"presence", "required"}}});
    return MigrationPlan::create(std::move(data));
}

void attach_fork_migration(ProgramTransitionPublication& publication) {
    auto data                           = mv3::copy_run_record_data(publication.run_record);
    data.fork_source_run_id             = "run-source";
    data.fork_source_program_version_id = mv3::digest('a');
    data.fork_source_checkpoint_id      = "checkpoint-1";
    data.fork_receipt =
        ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
            data.owner_scope, *data.fork_source_run_id, *data.fork_source_program_version_id,
            *data.fork_source_checkpoint_id, data.program_version_id, ForkCompatibilityStatus::Compatible, {}})
            .with_initial_resume_binding(std::nullopt, json::object());
    publication.run_record     = ProgramRunRecord::create(std::move(data));
    publication.migration_plan = make_migration_plan(publication.run_record.owner_scope());
}

ProgramTransitionPublication first_pub_for_owner(std::string_view   owner,
                                                 const std::string& run_id,
                                                 const RunBudget&   granted,
                                                 std::int64_t       time) {
    return mv3::with_run_data(mv3::first_pub(run_id, granted, time), [&](ProgramRunRecordData& d) {
        d.owner_scope            = std::string(owner);
        d.invocation.owner_scope = std::string(owner);
    });
}

void attach_successor_lineage_with_receipt(ProgramTransitionPublication&       target,
                                           const ProgramTransitionPublication& source_pub) {
    const auto& prev_lineage = *source_pub.run_lineage;
    const auto& prev_run     = source_pub.run_record;
    const auto& run          = target.run_record;
    const auto  next_gen     = prev_lineage.active_generation() + 1;
    ProgramReplacementReceipt rep(ProgramReplacementReceiptData{
        run.owner_scope(), prev_lineage.lineage_id(), prev_lineage.active_generation(),
        prev_lineage.active_generation_id(), prev_lineage.id(), prev_run.run_id(), prev_run.id(),
        source_pub.journal_record.id, prev_run.program_version_id(), prev_run.bundle_id(), mv3::digest('3'),
        mv3::digest('5'), mv3::digest('a'), next_gen, run.run_id(), run.program_version_id(), run.bundle_id(),
        mv3::digest('7'), mv3::digest('8'), run.binding_fingerprint(), run.id(), target.journal_record.id});
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), prev_lineage.lineage_id(), next_gen, run.run_id(), run.program_version_id(),
        run.bundle_id(), run.id(), target.journal_record.id, prev_lineage.active_generation_id(), run.created_at_ms(),
        run.child_depth(), rep});
    target.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        prev_lineage.owner_scope(), prev_lineage.lineage_id(), prev_lineage.root_run_id(), generation.generation(),
        generation.id(), run.id(), target.journal_record.id, target.journal_record.remaining_budget,
        target.journal_record.inflight_reservation, prev_lineage.id(), prev_lineage.created_at_ms(),
        run.updated_at_ms()});
    target.run_generation = std::move(generation);
}

ProgramChildRecord make_cancelled_child(const std::string& child_id,
                                        const RunBudget&   grant,
                                        const std::string& parent_id,
                                        std::uint32_t      depth) {
    auto rec            = mv3::child_record(child_id, grant, parent_id, depth, ProgramChildState::Cancelled);
    rec.terminal_result = record_v3_cases::relation_child_result(child_id, ProgramTerminalStatus::Cancelled);
    return rec;
}

void write_v3_pub_to_sql(sqlite3*                                   db,
                         const SqliteV3Codec&                       codec,
                         const SqliteLayoutSource&                  source,
                         std::string_view                           owner_scope,
                         const ProgramTransitionPublication&        pub,
                         const ProgramExecutionLease*               expected_lease = nullptr,
                         const ProgramExecutionLease*               next_lease     = nullptr,
                         const GraphMigrationCapsule*               capsule        = nullptr,
                         const std::optional<transition::TransitionPlan>& explicit_plan = std::nullopt,
                         const std::optional<ProgramChildRelationHead>& parent_rel_before = std::nullopt,
                         const std::optional<ProgramChildRelationHead>& own_rel_before    = std::nullopt) {
    const mv3::V3Reader reader(codec.env(), source);
    const auto          latest        = reader.latest(owner_scope, pub.run_record.run_id());
    const std::string   expected_head = latest ? latest->id : std::string();
    const std::string   bytes         = pub.serialize_canonical();
    const transition::TransitionRequest req{owner_scope,
                                            expected_head,
                                            pub.run_record.continuation().fence,
                                            pub,
                                            bytes,
                                            nullptr,
                                            capsule,
                                            expected_lease,
                                            next_lease,
                                            true};
    transition::TransitionPlan default_plan;
    if (!expected_head.empty() && pub.run_lineage) {
        default_plan.run_lineage_recorded = true;
        default_plan.lineage_head_exists  = true;
    } else if (expected_head.empty() && pub.run_lineage && pub.run_lineage->predecessor_head_id().has_value()) {
        default_plan.lineage_head_exists = true;
    }
    default_plan.own_relation_read = transition::TransitionPlan::RelationHeadRead{own_rel_before};
    const transition::TransitionPlan plan = explicit_plan.value_or(default_plan);
    const mv3::PublicationWrite      pw{req, plan, parent_rel_before, own_rel_before};

    SqliteStage          stage(db);
    const mv3::WritePlan wp = mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) {
        return mv3::plan_v3_publication(stage, scoped_layout, codec.env(), pw);
    });
    mv3::apply_v3_write_plan(stage, wp);
    const auto res = commit_sqlite_stage(db, stage);
    ASSERT_TRUE(res.ok()) << res.verdict.detail;
}

void write_v3_pub_to_both(mv3::MemoryV3Storage&                        mem,
                          sqlite3*                                     db,
                          const SqliteV3Codec&                         codec,
                          const SqliteLayoutSource&                    source,
                          std::string_view                             owner_scope,
                          const ProgramTransitionPublication&          pub,
                          const ProgramExecutionLease*                 expected_lease    = nullptr,
                          const ProgramExecutionLease*                 next_lease        = nullptr,
                          const GraphMigrationCapsule*                 capsule           = nullptr,
                          const std::optional<transition::TransitionPlan>& explicit_plan  = std::nullopt,
                          const std::optional<ProgramChildRelationHead>& parent_rel_before = std::nullopt,
                          const std::optional<ProgramChildRelationHead>& own_rel_before    = std::nullopt) {
    const mv3::MemoryV3Reader m_reader(mem);
    const auto                latest        = m_reader.latest(owner_scope, pub.run_record.run_id());
    const std::string         expected_head = latest ? latest->id : std::string();
    const std::string         bytes         = pub.serialize_canonical();
    const transition::TransitionRequest req{owner_scope,
                                            expected_head,
                                            pub.run_record.continuation().fence,
                                            pub,
                                            bytes,
                                            nullptr,
                                            capsule,
                                            expected_lease,
                                            next_lease,
                                            true};
    transition::TransitionPlan default_plan;
    if (!expected_head.empty() && pub.run_lineage) {
        default_plan.run_lineage_recorded = true;
        default_plan.lineage_head_exists  = true;
    } else if (expected_head.empty() && pub.run_lineage && pub.run_lineage->predecessor_head_id().has_value()) {
        default_plan.lineage_head_exists = true;
    }
    default_plan.own_relation_read = transition::TransitionPlan::RelationHeadRead{own_rel_before};
    const transition::TransitionPlan plan = explicit_plan.value_or(default_plan);
    const mv3::PublicationWrite      pw{req, plan, parent_rel_before, own_rel_before};

    {
        mv3::Stage                 m_stage_raw = mem.layout().begin_stage();
        mv3::MemoryV3StageAdapter  m_stage(m_stage_raw);
        mv3::MemoryV3LayoutAdapter m_layout(mem.layout());
        const mv3::WritePlan       wp = mv3::with_v3_read_scope(m_layout, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(m_stage, scoped_layout, mv3::make_v3_codec_env(mem.codec()), pw);
        });
        mv3::apply_v3_write_plan(m_stage, wp);
        ASSERT_TRUE(m_stage_raw.check().ok());
        ASSERT_TRUE(m_stage_raw.commit());
    }
    write_v3_pub_to_sql(db, codec, source, owner_scope, pub, expected_lease, next_lease, capsule, explicit_plan,
                        parent_rel_before, own_rel_before);
}

void write_v3_takeover_to_both(mv3::MemoryV3Storage&        mem,
                               sqlite3*                     db,
                               const SqliteV3Codec&         codec,
                               const SqliteLayoutSource&    source,
                               std::string_view             owner_scope,
                               std::string_view             run_id,
                               const ProgramExecutionLease* expected_lease = nullptr) {
    const mv3::MemoryV3Reader m_reader(mem);
    const auto                run     = m_reader.run(owner_scope, run_id);
    const auto                journal = m_reader.latest(owner_scope, run_id);
    ASSERT_TRUE(run.has_value() && journal.has_value());
    const auto lineage = m_reader.run_lineage(owner_scope, run_id);
    const auto tk = transition::prepare_takeover(owner_scope, run_id, journal->id, run->continuation().fence, *run,
                                                 *journal, lineage);
    ASSERT_TRUE(tk.has_value());
    const mv3::TakeoverWrite tw{owner_scope, journal->id, run->continuation().fence, *tk, expected_lease};

    {
        mv3::Stage                 m_stage_raw = mem.layout().begin_stage();
        mv3::MemoryV3StageAdapter  m_stage(m_stage_raw);
        mv3::MemoryV3LayoutAdapter m_layout(mem.layout());
        const mv3::WritePlan       wp = mv3::with_v3_read_scope(m_layout, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_takeover(m_stage, scoped_layout, mv3::make_v3_codec_env(mem.codec()), tw);
        });
        mv3::apply_v3_write_plan(m_stage, wp);
        ASSERT_TRUE(m_stage_raw.check().ok());
        ASSERT_TRUE(m_stage_raw.commit());
    }
    {
        SqliteStage          s_stage(db);
        const mv3::WritePlan wp = mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_takeover(s_stage, scoped_layout, codec.env(), tw);
        });
        mv3::apply_v3_write_plan(s_stage, wp);
        const auto res = commit_sqlite_stage(db, s_stage);
        ASSERT_TRUE(res.ok()) << res.verdict.detail;
    }
}

void write_v3_relation_to_sql(sqlite3*                                       db,
                              const SqliteV3Codec&                           codec,
                              const SqliteLayoutSource&                      source,
                              std::string_view                               owner_scope,
                              const ProgramChildRelation&                    row,
                              const ProgramChildRelationHead&                head,
                              const std::optional<transition::RunRefRead>&   parent_run = std::nullopt) {
    const mv3::V3Reader reader(codec.env(), source);
    const auto          head_before = reader.child_relation_head(owner_scope, row.parent_run_id());
    const mv3::RelationWrite rw{owner_scope, row, head, head_before, parent_run};
    SqliteStage          s_stage(db);
    const mv3::WritePlan wp = mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) {
        return mv3::plan_v3_relation(s_stage, scoped_layout, codec.env(), rw);
    });
    mv3::apply_v3_write_plan(s_stage, wp);
    const auto res = commit_sqlite_stage(db, s_stage);
    ASSERT_TRUE(res.ok()) << res.verdict.detail;
}

void write_v3_relation_to_both(mv3::MemoryV3Storage&        mem,
                               sqlite3*                     db,
                               const SqliteV3Codec&         codec,
                               const SqliteLayoutSource&    source,
                               std::string_view             owner_scope,
                               const ProgramChildRelation&  row,
                               const ProgramChildRelationHead& head) {
    const mv3::MemoryV3Reader m_reader(mem);
    const auto                head_before = m_reader.child_relation_head(owner_scope, row.parent_run_id());
    std::optional<transition::RunRefRead> parent_ref;
    if (const auto r = m_reader.run(owner_scope, row.parent_run_id())) {
        const auto j = m_reader.latest(owner_scope, row.parent_run_id());
        if (j) parent_ref = transition::RunRefRead{r->run_id(), j->sequence, r->continuation().fence, j->id};
    }
    const mv3::RelationWrite rw{owner_scope, row, head, head_before, parent_ref};
    {
        mv3::Stage                 m_stage_raw = mem.layout().begin_stage();
        mv3::MemoryV3StageAdapter  m_stage(m_stage_raw);
        mv3::MemoryV3LayoutAdapter m_layout(mem.layout());
        const mv3::WritePlan       wp = mv3::with_v3_read_scope(m_layout, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(m_stage, scoped_layout, mv3::make_v3_codec_env(mem.codec()), rw);
        });
        mv3::apply_v3_write_plan(m_stage, wp);
        ASSERT_TRUE(m_stage_raw.check().ok());
        ASSERT_TRUE(m_stage_raw.commit());
    }
    write_v3_relation_to_sql(db, codec, source, owner_scope, row, head, parent_ref);
}

template <typename Fn>
void expect_dual_stream_throw(Fn&& fn, std::string_view stream_name, std::string_view what) {
    SCOPED_TRACE(std::string(what));
    try {
        (void)fn();
        ADD_FAILURE() << what << ": expected SqliteV3Error(DualStreamLayout), succeeded instead";
    } catch (const SqliteV3Error& e) {
        EXPECT_EQ(e.reason(), SqliteV3ErrorReason::DualStreamLayout) << what << ": message=" << e.what();
        EXPECT_NE(std::string_view(e.what()).find(stream_name), std::string_view::npos)
            << what << ": error message must name stream '" << stream_name << "', got: " << e.what();
    } catch (const std::exception& e) {
        ADD_FAILURE() << what << ": expected SqliteV3Error, got std::exception: " << e.what();
    }
}

template <typename Fn>
void expect_dual_stream_void_throw(Fn&& fn, std::string_view stream_name, std::string_view what) {
    expect_dual_stream_throw(
        [&] {
            fn();
            return 0;
        },
        stream_name, what);
}

struct CompareSubjects {
    std::string                                        owner;
    std::vector<std::string>                           runs;
    std::vector<std::string>                           lineages;
    std::map<std::string, std::vector<std::string>>    lineage_heads;
    std::vector<std::string>                           parents;
    std::vector<std::string>                           children;
    std::vector<std::string>                           effect_ids;
    std::vector<std::pair<std::string, std::string>>   capsules;  // (run_id, source_lineage_head_id)
};

template <typename A, typename B>
void expect_eq_text(const A& actual, const B& expected, std::string_view label) {
    EXPECT_EQ(test_support::text(actual), test_support::text(expected)) << label;
}

void expect_eq_pub_head(const std::optional<ProgramRunPublicationHead>& actual,
                        const std::optional<ProgramRunPublicationHead>& expected,
                        std::string_view                                label) {
    EXPECT_EQ(actual.has_value(), expected.has_value()) << label;
    if (actual && expected) {
        expect_eq_text(std::optional<ProgramRunRecord>(actual->run_record),
                       std::optional<ProgramRunRecord>(expected->run_record), std::string(label) + ".run_record");
        expect_eq_text(std::optional<ProgramJournalRecord>(actual->journal_record),
                       std::optional<ProgramJournalRecord>(expected->journal_record),
                       std::string(label) + ".journal_record");
    }
}

void expect_eq_cmd_head(const std::optional<ProgramCommandPublicationHead>& actual,
                        const std::optional<ProgramCommandPublicationHead>& expected,
                        std::string_view                                    label) {
    EXPECT_EQ(actual.has_value(), expected.has_value()) << label;
    if (actual && expected) {
        expect_eq_text(std::optional<ProgramRunRecord>(actual->run_record),
                       std::optional<ProgramRunRecord>(expected->run_record), std::string(label) + ".run_record");
        expect_eq_text(std::optional<ProgramJournalRecord>(actual->journal_record),
                       std::optional<ProgramJournalRecord>(expected->journal_record),
                       std::string(label) + ".journal_record");
        expect_eq_text(actual->latest_command, expected->latest_command, std::string(label) + ".latest_command");
    }
}

template <typename OracleReadsFn>
void compare_public_and_validator(const SQLiteProgramTransitionStore& store,
                                  const SyncProgramTransitionStore&   public_oracle,
                                  OracleReadsFn&&                     make_oracle_reads,
                                  const CompareSubjects&              s,
                                  std::string_view                    tag) {
    SCOPED_TRACE(std::string(tag));
    const auto sql_reads    = SqliteStoreShadowAccess::make_transition_reads(store, s.owner);
    const auto oracle_reads = make_oracle_reads();

    for (const auto& run_id : s.runs) {
        const std::string ctx = std::string(tag) + " run=" + run_id;
        expect_eq_pub_head(store.load_run_publication_head_sync(s.owner, run_id),
                           public_oracle.load_run_publication_head_sync(s.owner, run_id), ctx + " pub_head");
        expect_eq_cmd_head(store.load_command_publication_head_sync(s.owner, run_id),
                           public_oracle.load_command_publication_head_sync(s.owner, run_id), ctx + " cmd_head");
        expect_eq_text(store.load_sync(s.owner, run_id), public_oracle.load_sync(s.owner, run_id), ctx + " load_sync");
        expect_eq_text(store.latest_sync(s.owner, run_id), public_oracle.latest_sync(s.owner, run_id),
                       ctx + " latest_sync");
        for (const std::uint64_t after : {0ULL, 1ULL, 2ULL, 100ULL}) {
            expect_eq_text(store.load_events_sync(s.owner, run_id, after),
                           public_oracle.load_events_sync(s.owner, run_id, after),
                           ctx + " events@" + std::to_string(after));
            expect_eq_text(store.load_effects_sync(s.owner, run_id, after),
                           public_oracle.load_effects_sync(s.owner, run_id, after),
                           ctx + " effects@" + std::to_string(after));
            expect_eq_text(store.load_javascript_commands_sync(s.owner, run_id, after),
                           public_oracle.load_javascript_commands_sync(s.owner, run_id, after),
                           ctx + " cmds@" + std::to_string(after));
            expect_eq_text(store.load_context_publications_sync(s.owner, run_id, after),
                           public_oracle.load_context_publications_sync(s.owner, run_id, after),
                           ctx + " ctx@" + std::to_string(after));
        }
        expect_eq_text(store.load_hook_outbox_entries_sync(s.owner, run_id),
                       public_oracle.load_hook_outbox_entries_sync(s.owner, run_id), ctx + " hooks");
        EXPECT_NO_THROW(store.verify_stored_history_sync(s.owner, run_id)) << ctx;
        expect_eq_text(store.load_child_syntheses_sync(s.owner, run_id),
                       public_oracle.load_child_syntheses_sync(s.owner, run_id), ctx + " syntheses");
        expect_eq_text(store.load_migration_plan_sync(s.owner, run_id),
                       public_oracle.load_migration_plan_sync(s.owner, run_id), ctx + " migration_plan");
        expect_eq_text(store.load_run_lineage_sync(s.owner, run_id),
                       public_oracle.load_run_lineage_sync(s.owner, run_id), ctx + " run_lineage");
        expect_eq_text(store.load_execution_lease_sync(s.owner, run_id),
                       public_oracle.load_execution_lease_sync(s.owner, run_id), ctx + " lease");

        // TransitionReads run-scoped methods
        for (const auto lock : {transition::TransitionReads::Lock::None, transition::TransitionReads::Lock::Update}) {
            expect_eq_text(sql_reads->run_record(run_id, lock), oracle_reads->run_record(run_id, lock),
                           ctx + " tr.run_record");
            expect_eq_text(sql_reads->journal_record(run_id, lock), oracle_reads->journal_record(run_id, lock),
                           ctx + " tr.journal_record");
        }
        expect_eq_text(sql_reads->command_log(run_id).get(), oracle_reads->command_log(run_id).get(),
                       ctx + " tr.command_log");
        expect_eq_text(sql_reads->latest_command(run_id), oracle_reads->latest_command(run_id),
                       ctx + " tr.latest_command");
        EXPECT_EQ(sql_reads->run_lineage_id(run_id), oracle_reads->run_lineage_id(run_id)) << ctx << " tr.run_lineage_id";
        const auto sql_ctx    = sql_reads->context_history(run_id);
        const auto oracle_ctx = oracle_reads->context_history(run_id);
        expect_eq_text(sql_ctx.get(), oracle_ctx.get(), ctx + " tr.context_history");
        {
            const auto sql_latest_ctx    = sql_reads->latest_context_publication(run_id);
            const auto oracle_latest_ctx = oracle_reads->latest_context_publication(run_id);
            EXPECT_EQ(sql_latest_ctx.intact, oracle_latest_ctx.intact)
                << ctx << " tr.latest_context_publication.intact";
            expect_eq_text(sql_latest_ctx.latest, oracle_latest_ctx.latest,
                           ctx + " tr.latest_context_publication");
        }
        EXPECT_EQ(sql_reads->context_history_is_intact(sql_ctx.get()),
                  oracle_reads->context_history_is_intact(oracle_ctx.get()))
            << ctx << " tr.context_history_is_intact";
        expect_eq_text(sql_reads->synthesis_heads(run_id).get(), oracle_reads->synthesis_heads(run_id).get(),
                       ctx + " tr.synthesis_heads");
        if (const auto rec = store.load_sync(s.owner, run_id)) {
            const auto oracle_hooks = oracle_reads->hook_heads(run_id, *rec);
            expect_eq_text(sql_reads->hook_heads(run_id, *rec).get(), oracle_hooks.get(), ctx + " tr.hook_heads");
            for (const auto& hook : oracle_hooks.get()) {
                const auto inv_id = hook.data().invocation.id();
                expect_eq_text(sql_reads->hook_head_for_invocation(run_id, inv_id, *rec),
                               oracle_reads->hook_head_for_invocation(run_id, inv_id, *rec),
                               ctx + " tr.hook_head_for_invocation(" + inv_id + ")");
            }
            expect_eq_text(sql_reads->hook_head_for_invocation(run_id, "missing-invocation", *rec),
                           oracle_reads->hook_head_for_invocation(run_id, "missing-invocation", *rec),
                           ctx + " tr.hook_head_for_invocation(missing)");
        }
        for (const auto& ef_id : s.effect_ids) {
            EXPECT_EQ(sql_reads->effect_id_published(run_id, ef_id), oracle_reads->effect_id_published(run_id, ef_id))
                << ctx << " tr.effect_id=" << ef_id;
        }
    }

    for (const auto& lin_id : s.lineages) {
        const std::string ctx = std::string(tag) + " lin=" + lin_id;
        expect_eq_text(store.load_lineage_sync(s.owner, lin_id), public_oracle.load_lineage_sync(s.owner, lin_id),
                       ctx + " load_lineage");
        for (const std::uint64_t g : {0ULL, 1ULL, 2ULL, 3ULL}) {
            expect_eq_text(store.load_generation_sync(s.owner, lin_id, g),
                           public_oracle.load_generation_sync(s.owner, lin_id, g),
                           ctx + " gen@" + std::to_string(g));
            expect_eq_text(store.load_generation_initial_publication_sync(s.owner, lin_id, g),
                           public_oracle.load_generation_initial_publication_sync(s.owner, lin_id, g),
                           ctx + " gen_init@" + std::to_string(g));
            expect_eq_text(sql_reads->generation(lin_id, g), oracle_reads->generation(lin_id, g),
                           ctx + " tr.gen@" + std::to_string(g));
        }
        for (const auto lock : {transition::TransitionReads::Lock::None, transition::TransitionReads::Lock::Update}) {
            expect_eq_text(sql_reads->lineage_head(lin_id, lock), oracle_reads->lineage_head(lin_id, lock),
                           ctx + " tr.lineage_head");
        }
        if (const auto it = s.lineage_heads.find(lin_id); it != s.lineage_heads.end()) {
            for (const auto& hid : it->second) {
                expect_eq_text(store.load_lineage_head_sync(s.owner, lin_id, hid),
                               public_oracle.load_lineage_head_sync(s.owner, lin_id, hid), ctx + " head=" + hid);
            }
        }
        expect_eq_text(store.load_lineage_head_sync(s.owner, lin_id, "sha256:unknown-head"),
                       public_oracle.load_lineage_head_sync(s.owner, lin_id, "sha256:unknown-head"), ctx + " head=unknown");
    }

    for (const auto& [run_id, head_id] : s.capsules) {
        const std::string ctx = std::string(tag) + " cap=" + run_id + "/" + head_id;
        expect_eq_text(store.load_graph_migration_capsule_sync(s.owner, run_id, head_id),
                       public_oracle.load_graph_migration_capsule_sync(s.owner, run_id, head_id), ctx + " load");
        expect_eq_text(sql_reads->graph_migration_capsule(run_id, head_id),
                       oracle_reads->graph_migration_capsule(run_id, head_id), ctx + " tr.capsule");
    }

    for (const auto& parent_id : s.parents) {
        const std::string ctx = std::string(tag) + " parent=" + parent_id;
        expect_eq_text(store.load_child_relation_head_sync(s.owner, parent_id),
                       public_oracle.load_child_relation_head_sync(s.owner, parent_id), ctx + " rel_head");
        expect_eq_text(store.load_child_relations_sync(s.owner, parent_id, false),
                       public_oracle.load_child_relations_sync(s.owner, parent_id, false), ctx + " rels(all)");
        expect_eq_text(store.load_child_relations_sync(s.owner, parent_id, true),
                       public_oracle.load_child_relations_sync(s.owner, parent_id, true), ctx + " rels(open)");
        for (const auto lock : {transition::TransitionReads::Lock::None, transition::TransitionReads::Lock::Update}) {
            expect_eq_text(sql_reads->relation_head(parent_id, lock), oracle_reads->relation_head(parent_id, lock),
                           ctx + " tr.rel_head");
        }
        for (const auto& child_id : s.children) {
            expect_eq_text(store.load_child_relation_sync(s.owner, parent_id, child_id),
                           public_oracle.load_child_relation_sync(s.owner, parent_id, child_id),
                           ctx + " rel=" + child_id);
            for (const auto lock :
                 {transition::TransitionReads::Lock::None, transition::TransitionReads::Lock::Update}) {
                expect_eq_text(sql_reads->relation_row(parent_id, child_id, lock),
                               oracle_reads->relation_row(parent_id, child_id, lock), ctx + " tr.rel=" + child_id);
            }
        }
    }
}

void compare_v3_side(const SQLiteProgramTransitionStore& store,
                     const mv3::MemoryV3Storage&         mem,
                     const CompareSubjects&              s,
                     std::string_view                    tag) {
    SCOPED_TRACE(std::string(tag));
    const mv3::MemoryV3Reader reader(mem);
    mv3::MemoryV3Reads        mem_reads(mem, s.owner);
    const auto                sql_reads = SqliteStoreShadowAccess::make_transition_reads(store, s.owner);

    for (const auto& run_id : s.runs) {
        const std::string ctx = std::string(tag) + " run=" + run_id;
        expect_eq_pub_head(store.load_run_publication_head_sync(s.owner, run_id),
                           reader.run_publication_head(s.owner, run_id), ctx + " pub_head");
        expect_eq_cmd_head(store.load_command_publication_head_sync(s.owner, run_id),
                           reader.command_publication_head(s.owner, run_id), ctx + " cmd_head");
        expect_eq_text(store.load_sync(s.owner, run_id), reader.run(s.owner, run_id), ctx + " load_sync");
        expect_eq_text(store.latest_sync(s.owner, run_id), reader.latest(s.owner, run_id), ctx + " latest_sync");
        for (const std::uint64_t after : {0ULL, 1ULL, 2ULL, 100ULL}) {
            expect_eq_text(store.load_events_sync(s.owner, run_id, after), reader.events(s.owner, run_id, after),
                           ctx + " events@" + std::to_string(after));
            expect_eq_text(store.load_effects_sync(s.owner, run_id, after), reader.effects(s.owner, run_id, after),
                           ctx + " effects@" + std::to_string(after));
            expect_eq_text(store.load_javascript_commands_sync(s.owner, run_id, after),
                           reader.javascript_commands(s.owner, run_id, after), ctx + " cmds@" + std::to_string(after));
            expect_eq_text(store.load_context_publications_sync(s.owner, run_id, after),
                           reader.context_publications(s.owner, run_id, after), ctx + " ctx@" + std::to_string(after));
        }
        expect_eq_text(store.load_hook_outbox_entries_sync(s.owner, run_id),
                       reader.hook_outbox_entries(s.owner, run_id), ctx + " hooks");
        EXPECT_NO_THROW(store.verify_stored_history_sync(s.owner, run_id)) << ctx;
        expect_eq_text(store.load_child_syntheses_sync(s.owner, run_id), reader.child_syntheses(s.owner, run_id),
                       ctx + " syntheses");
        expect_eq_text(store.load_migration_plan_sync(s.owner, run_id), reader.migration_plan(s.owner, run_id),
                       ctx + " migration_plan");
        expect_eq_text(store.load_run_lineage_sync(s.owner, run_id), reader.run_lineage(s.owner, run_id),
                       ctx + " run_lineage");
        expect_eq_text(store.load_execution_lease_sync(s.owner, run_id), reader.execution_lease(s.owner, run_id),
                       ctx + " lease");

        for (const auto lock : {transition::TransitionReads::Lock::None, transition::TransitionReads::Lock::Update}) {
            expect_eq_text(sql_reads->run_record(run_id, lock), mem_reads.run_record(run_id, lock),
                           ctx + " tr.run_record");
            expect_eq_text(sql_reads->journal_record(run_id, lock), mem_reads.journal_record(run_id, lock),
                           ctx + " tr.journal_record");
        }
        expect_eq_text(sql_reads->command_log(run_id).get(), mem_reads.command_log(run_id).get(),
                       ctx + " tr.command_log");
        expect_eq_text(sql_reads->latest_command(run_id), mem_reads.latest_command(run_id), ctx + " tr.latest_command");
        EXPECT_EQ(sql_reads->run_lineage_id(run_id), mem_reads.run_lineage_id(run_id)) << ctx << " tr.run_lineage_id";
        const auto sql_ctx = sql_reads->context_history(run_id);
        const auto mem_ctx = mem_reads.context_history(run_id);
        expect_eq_text(sql_ctx.get(), mem_ctx.get(), ctx + " tr.context_history");
        {
            const auto sql_latest_ctx = sql_reads->latest_context_publication(run_id);
            const auto mem_latest_ctx = mem_reads.latest_context_publication(run_id);
            EXPECT_EQ(sql_latest_ctx.intact, mem_latest_ctx.intact)
                << ctx << " tr.latest_context_publication.intact";
            expect_eq_text(sql_latest_ctx.latest, mem_latest_ctx.latest,
                           ctx + " tr.latest_context_publication");
        }
        EXPECT_EQ(sql_reads->context_history_is_intact(sql_ctx.get()), mem_reads.context_history_is_intact(mem_ctx.get()))
            << ctx << " tr.context_history_is_intact";
        expect_eq_text(sql_reads->synthesis_heads(run_id).get(), mem_reads.synthesis_heads(run_id).get(),
                       ctx + " tr.synthesis_heads");
        if (const auto rec = reader.run(s.owner, run_id)) {
            const auto mem_hooks = mem_reads.hook_heads(run_id, *rec);
            expect_eq_text(sql_reads->hook_heads(run_id, *rec).get(), mem_hooks.get(), ctx + " tr.hook_heads");
            for (const auto& hook : mem_hooks.get()) {
                const auto inv_id = hook.data().invocation.id();
                expect_eq_text(sql_reads->hook_head_for_invocation(run_id, inv_id, *rec),
                               mem_reads.hook_head_for_invocation(run_id, inv_id, *rec),
                               ctx + " tr.hook_head_for_invocation(" + inv_id + ")");
            }
            expect_eq_text(sql_reads->hook_head_for_invocation(run_id, "missing-invocation", *rec),
                           mem_reads.hook_head_for_invocation(run_id, "missing-invocation", *rec),
                           ctx + " tr.hook_head_for_invocation(missing)");
        }
        for (const auto& ef_id : s.effect_ids) {
            EXPECT_EQ(sql_reads->effect_id_published(run_id, ef_id), mem_reads.effect_id_published(run_id, ef_id))
                << ctx << " tr.effect_id=" << ef_id;
        }
    }

    for (const auto& lin_id : s.lineages) {
        const std::string ctx = std::string(tag) + " lin=" + lin_id;
        expect_eq_text(store.load_lineage_sync(s.owner, lin_id), reader.lineage(s.owner, lin_id), ctx + " load_lineage");
        for (const std::uint64_t g : {0ULL, 1ULL, 2ULL, 3ULL}) {
            expect_eq_text(store.load_generation_sync(s.owner, lin_id, g), reader.generation(s.owner, lin_id, g),
                           ctx + " gen@" + std::to_string(g));
            expect_eq_text(store.load_generation_initial_publication_sync(s.owner, lin_id, g),
                           reader.generation_initial_publication(s.owner, lin_id, g),
                           ctx + " gen_init@" + std::to_string(g));
            expect_eq_text(sql_reads->generation(lin_id, g), mem_reads.generation(lin_id, g),
                           ctx + " tr.gen@" + std::to_string(g));
        }
        for (const auto lock : {transition::TransitionReads::Lock::None, transition::TransitionReads::Lock::Update}) {
            expect_eq_text(sql_reads->lineage_head(lin_id, lock), mem_reads.lineage_head(lin_id, lock),
                           ctx + " tr.lineage_head");
        }
        if (const auto it = s.lineage_heads.find(lin_id); it != s.lineage_heads.end()) {
            for (const auto& hid : it->second) {
                expect_eq_text(store.load_lineage_head_sync(s.owner, lin_id, hid),
                               reader.lineage_head(s.owner, lin_id, hid), ctx + " head=" + hid);
            }
        }
        expect_eq_text(store.load_lineage_head_sync(s.owner, lin_id, "sha256:unknown-head"),
                       reader.lineage_head(s.owner, lin_id, "sha256:unknown-head"), ctx + " head=unknown");
    }

    for (const auto& [run_id, head_id] : s.capsules) {
        const std::string ctx = std::string(tag) + " cap=" + run_id + "/" + head_id;
        expect_eq_text(store.load_graph_migration_capsule_sync(s.owner, run_id, head_id),
                       reader.graph_migration_capsule(s.owner, run_id, head_id), ctx + " load");
        expect_eq_text(sql_reads->graph_migration_capsule(run_id, head_id),
                       mem_reads.graph_migration_capsule(run_id, head_id), ctx + " tr.capsule");
    }

    for (const auto& parent_id : s.parents) {
        const std::string ctx = std::string(tag) + " parent=" + parent_id;
        expect_eq_text(store.load_child_relation_head_sync(s.owner, parent_id),
                       reader.child_relation_head(s.owner, parent_id), ctx + " rel_head");
        expect_eq_text(store.load_child_relations_sync(s.owner, parent_id, false),
                       reader.child_relations(s.owner, parent_id, false), ctx + " rels(all)");
        expect_eq_text(store.load_child_relations_sync(s.owner, parent_id, true),
                       reader.child_relations(s.owner, parent_id, true), ctx + " rels(open)");
        for (const auto lock : {transition::TransitionReads::Lock::None, transition::TransitionReads::Lock::Update}) {
            expect_eq_text(sql_reads->relation_head(parent_id, lock), mem_reads.relation_head(parent_id, lock),
                           ctx + " tr.rel_head");
        }
        for (const auto& child_id : s.children) {
            expect_eq_text(store.load_child_relation_sync(s.owner, parent_id, child_id),
                           reader.child_relation(s.owner, parent_id, child_id), ctx + " rel=" + child_id);
            for (const auto lock :
                 {transition::TransitionReads::Lock::None, transition::TransitionReads::Lock::Update}) {
                expect_eq_text(sql_reads->relation_row(parent_id, child_id, lock),
                               mem_reads.relation_row(parent_id, child_id, lock), ctx + " tr.rel=" + child_id);
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// 1. Children-by-parent union across v2 and v3 (deduplication, version precedence, open_only filter, ordinal order)
// ---------------------------------------------------------------------------------------------------------------------

SQLiteProgramTransitionStore::Options v2_store_options() {
    SQLiteProgramTransitionStore::Options options;
    options.write_format = 2;
    return options;
}

SQLiteProgramTransitionStore::Options v3_store_options() {
    SQLiteProgramTransitionStore::Options options;
    options.write_format = 3;
    return options;
}

TEST(SqliteV3MixedReads, ChildrenByParentUnionsV2AndV3DeduplicatesFiltersAndOrders) {
    TempDir                      dir;
    SQLiteProgramTransitionStore store((dir.path / "mixed-children.db").string(), v2_store_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);

    auto par_pub = mv3::first_pub("parent-mixed", large_parent_budget(), 10);
    mv3::attach_initial_lineage(par_pub);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, par_pub), ProgramTransitionPublishResult::Published);

    // Insert 6 v2 children on "parent-mixed" -> ordinals 0..5.
    const auto v2_closed_0 = mv3::child_record("child-v2-closed-0", mv3::leaf_grant(), "parent-mixed", 1,
                                               ProgramChildState::Dispatched);
    ASSERT_EQ(store.insert_child_relation_sync(kOwner, "parent-mixed", 1, v2_closed_0).status,
              ProgramChildRelationStatus::Applied);
    ASSERT_EQ(store.update_child_relation_sync(
                  kOwner, "parent-mixed", 1, std::nullopt,
                  make_cancelled_child("child-v2-closed-0", mv3::leaf_grant(), "parent-mixed", 1))
                  .status,
              ProgramChildRelationStatus::Applied);

    ASSERT_EQ(store.insert_child_relation_sync(
                  kOwner, "parent-mixed", 1,
                  mv3::child_record("child-shared", mv3::leaf_grant(), "parent-mixed", 1,
                                    ProgramChildState::Dispatched))
                  .status,
              ProgramChildRelationStatus::Applied);

    const auto v2_closed_2 = mv3::child_record("child-v2-closed-2", mv3::leaf_grant(), "parent-mixed", 1,
                                               ProgramChildState::Dispatched);
    ASSERT_EQ(store.insert_child_relation_sync(kOwner, "parent-mixed", 1, v2_closed_2).status,
              ProgramChildRelationStatus::Applied);
    ASSERT_EQ(store.update_child_relation_sync(
                  kOwner, "parent-mixed", 1, std::nullopt,
                  make_cancelled_child("child-v2-closed-2", mv3::leaf_grant(), "parent-mixed", 1))
                  .status,
              ProgramChildRelationStatus::Applied);

    ASSERT_EQ(store.insert_child_relation_sync(
                  kOwner, "parent-mixed", 1,
                  mv3::child_record("child-v2-open-3", mv3::leaf_grant(), "parent-mixed", 1,
                                    ProgramChildState::Dispatched))
                  .status,
              ProgramChildRelationStatus::Applied);

    ASSERT_EQ(store.insert_child_relation_sync(
                  kOwner, "parent-mixed", 1,
                  mv3::child_record("child-shared-tie", mv3::leaf_grant(), "parent-mixed", 1,
                                    ProgramChildState::Dispatched))
                  .status,
              ProgramChildRelationStatus::Applied);

    ASSERT_EQ(store.insert_child_relation_sync(
                  kOwner, "parent-mixed", 1,
                  mv3::child_record("child-tie-b", mv3::leaf_grant(), "parent-mixed", 1,
                                    ProgramChildState::Dispatched))
                  .status,
              ProgramChildRelationStatus::Applied);

    // Write v3 children on the same parent directly into v3 tables.
    SqliteV3Codec      codec(db, mv3::config_with_k(2), true);
    SqliteLayoutSource source(db);

    const auto make_v3_head = [](std::uint64_t epoch, std::uint64_t count, std::uint64_t open_count) {
        return ProgramChildRelationHead::create(ProgramChildRelationHeadData{
            std::string(kOwner), "parent-mixed", epoch, count, open_count, permanent_only(mv3::leaf_grant()), false,
            ""});
    };

    // 1) "child-shared": higher row_version (2) and closed in v3 -> overrides open v2 row_version (1).
    write_v3_relation_to_sql(
        db, codec, source, kOwner,
        ProgramChildRelation::create(
            {std::string(kOwner), "parent-mixed", 1,
             make_cancelled_child("child-shared", mv3::leaf_grant(), "parent-mixed", 1), 2}),
        make_v3_head(1, 1, 0));

    // 2) "child-v3-open-2": ordinal 2 (same ordinal as v2 closed row "child-v2-closed-2"; child_run_id tie-breaks).
    write_v3_relation_to_sql(
        db, codec, source, kOwner,
        ProgramChildRelation::create(
            {std::string(kOwner), "parent-mixed", 2,
             mv3::child_record("child-v3-open-2", mv3::leaf_grant(), "parent-mixed", 1,
                               ProgramChildState::Dispatched),
             1}),
        make_v3_head(2, 2, 1));

    // 3) "child-shared-tie": equal row_version (1) and closed in v3 -> v3 wins tie over open v2 row.
    write_v3_relation_to_sql(
        db, codec, source, kOwner,
        ProgramChildRelation::create(
            {std::string(kOwner), "parent-mixed", 4,
             make_cancelled_child("child-shared-tie", mv3::leaf_grant(), "parent-mixed", 1), 1}),
        make_v3_head(3, 3, 1));

    // 4) "child-tie-a": ordinal 5 (shared with v2 "child-tie-b") -> sorts before "child-tie-b".
    write_v3_relation_to_sql(
        db, codec, source, kOwner,
        ProgramChildRelation::create(
            {std::string(kOwner), "parent-mixed", 5,
             mv3::child_record("child-tie-a", mv3::leaf_grant(), "parent-mixed", 1,
                               ProgramChildState::Publishing),
             1}),
        make_v3_head(4, 4, 2));

    const auto all_rows = store.load_child_relations_sync(kOwner, "parent-mixed", false);
    std::vector<std::string> all_ids;
    for (const auto& row : all_rows) all_ids.push_back(row.child_run_id());
    const std::vector<std::string> expected_all{
        "child-v2-closed-0", "child-shared", "child-v2-closed-2", "child-v3-open-2",
        "child-v2-open-3",   "child-shared-tie", "child-tie-a",   "child-tie-b",
    };
    EXPECT_EQ(all_ids, expected_all);

    // Verify deduplicated winning states for shared children.
    ASSERT_EQ(all_rows.size(), expected_all.size());
    EXPECT_EQ(all_rows[1].child_run_id(), "child-shared");
    EXPECT_EQ(all_rows[1].row_version(), 2U);
    EXPECT_FALSE(all_rows[1].is_open());
    EXPECT_EQ(all_rows[5].child_run_id(), "child-shared-tie");
    EXPECT_EQ(all_rows[5].row_version(), 1U);
    EXPECT_FALSE(all_rows[5].is_open());

    const auto open_rows = store.load_child_relations_sync(kOwner, "parent-mixed", true);
    std::vector<std::string> open_ids;
    for (const auto& row : open_rows) open_ids.push_back(row.child_run_id());
    const std::vector<std::string> expected_open{"child-v3-open-2", "child-v2-open-3", "child-tie-a", "child-tie-b"};
    EXPECT_EQ(open_ids, expected_open);
}

// ---------------------------------------------------------------------------------------------------------------------
// 2. Single mixed SQLite file answers every public read and TransitionReads identically to pure v2 and pure v3 stores
// ---------------------------------------------------------------------------------------------------------------------

TEST(SqliteV3MixedReads, MixedFileLoadsV2AndV3StreamsIdenticallyToSingleLayoutStores) {
    mv3::ScopedSimulatedClock clock;
    TempDir                   dir;

    SQLiteProgramTransitionStore v2_only((dir.path / "v2-only.db").string());
    mv3::MemoryV3Storage         v3_mem(mv3::config_with_k(2), mv3::LayoutOptions{3}, mv3::kFixtureKeptScopes);
    SQLiteProgramTransitionStore mixed((dir.path / "mixed.db").string());

    sqlite3*           mixed_db = SqliteStoreShadowAccess::database_handle(mixed);
    SqliteV3Codec      sql_codec(mixed_db, mv3::config_with_k(2), true);
    SqliteLayoutSource sql_source(mixed_db);

    // --- Populate v2 streams identically into v2_only and mixed ---
    CompareSubjects v2_subj{std::string(kOwner)};
    auto v2_run1 = mv3::with_run_data(mv3::first_pub("run-v2", large_parent_budget(), 10), [](ProgramRunRecordData& d) {
        d.recorded_binding_set_fingerprint = mv3::digest('4');
    });
    mv3::attach_initial_lineage(v2_run1);
    const auto v2_lease = mv3::lease_for(v2_run1, mv3::digest('6'));

    auto v2_run2                = mv3::next_pub(v2_run1, 20);
    v2_run2.commands            = {mv3::command_for("run-v2", 1)};
    v2_run2.context_publication = make_context_pub("run-v2", 1);
    mv3::attach_same_generation_lineage(v2_run2, *v2_run1.run_lineage);

    auto v2_run3 = mv3::interrupted_effect_pub(v2_run2);
    mv3::attach_same_generation_lineage(v2_run3, *v2_run2.run_lineage);

    auto v2_tk_run = mv3::first_pub("run-v2-tk", mv3::solo_budget(), 15);
    mv3::attach_initial_lineage(v2_tk_run);

    const auto v2_kid1 = mv3::child_record("child-v2-1", mv3::leaf_grant(), "run-v2", 1, ProgramChildState::Dispatched);
    const auto v2_kid2 = mv3::child_record("child-v2-2", mv3::leaf_grant(), "run-v2", 1, ProgramChildState::Publishing);

    for (SQLiteProgramTransitionStore* dst : {&v2_only, &mixed}) {
        ASSERT_EQ(dst->compare_publish_execution_sync(kOwner, "", 1, v2_run1, std::nullopt, v2_lease),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(dst->compare_publish_execution_sync(kOwner, v2_run1.journal_record.id, 1, v2_run2, v2_lease, v2_lease),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(dst->insert_child_relation_sync(kOwner, "run-v2", 1, v2_kid1).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(dst->insert_child_relation_sync(kOwner, "run-v2", 1, v2_kid2).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(dst->update_child_relation_sync(kOwner, "run-v2", 1, std::nullopt,
                                                  make_cancelled_child("child-v2-1", mv3::leaf_grant(), "run-v2", 1))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(dst->compare_publish_execution_sync(kOwner, v2_run2.journal_record.id, 1, v2_run3, v2_lease, std::nullopt),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(dst->compare_publish_sync(kOwner, "", 1, v2_tk_run), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(dst->compare_publish_takeover_sync(kOwner, "run-v2-tk", v2_tk_run.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
    }

    v2_subj.runs = {"run-v2", "run-v2-tk", "run-v2-absent"};
    v2_subj.lineages = {v2_run1.run_lineage->lineage_id(), v2_tk_run.run_lineage->lineage_id(), "lin-v2-absent"};
    v2_subj.lineage_heads[v2_run1.run_lineage->lineage_id()] = {
        v2_run1.run_lineage->id(), v2_run2.run_lineage->id(), v2_run3.run_lineage->id()};
    v2_subj.parents    = {"run-v2", "parent-v2-absent"};
    v2_subj.children   = {"child-v2-1", "child-v2-2", "child-absent"};
    v2_subj.effect_ids = {"effect-one", "effect-absent"};

    // --- Populate v3 streams identically into v3_mem and mixed SQLite v3 tables ---
    CompareSubjects v3_subj{std::string(kOwner)};
    auto            v3_run1 = mv3::first_pub("run-v3", large_parent_budget(), 10);
    attach_fork_migration(v3_run1);
    mv3::attach_initial_lineage(v3_run1);
    const auto v3_lease1 = mv3::lease_for(v3_run1, mv3::digest('6'));
    write_v3_pub_to_both(v3_mem, mixed_db, sql_codec, sql_source, kOwner, v3_run1, nullptr, &v3_lease1);

    auto v3_run2                = mv3::next_pub(v3_run1, 20);
    v3_run2.commands            = {mv3::command_for("run-v3", 1)};
    v3_run2.context_publication = make_context_pub("run-v3", 1);
    v3_run2.hook_outbox_entries = {make_hook_entry(kOwner, "run-v3", "1")};
    mv3::attach_same_generation_lineage(v3_run2, *v3_run1.run_lineage);
    write_v3_pub_to_both(v3_mem, mixed_db, sql_codec, sql_source, kOwner, v3_run2, &v3_lease1, &v3_lease1);

    auto v3_run3                = mv3::interrupted_effect_pub(v3_run2);
    v3_run3.commands            = {mv3::await_for(2)};
    v3_run3.context_publication = make_context_pub("run-v3", 2, v3_run2.context_publication->epoch.id());
    mv3::attach_same_generation_lineage(v3_run3, *v3_run2.run_lineage);
    write_v3_pub_to_both(v3_mem, mixed_db, sql_codec, sql_source, kOwner, v3_run3, &v3_lease1, nullptr);

    // Takeover on a separate v3 run + successor generation on run-v3 lineage
    auto v3_tk_run = mv3::first_pub("run-v3-tk", mv3::solo_budget(), 15);
    mv3::attach_initial_lineage(v3_tk_run);
    write_v3_pub_to_both(v3_mem, mixed_db, sql_codec, sql_source, kOwner, v3_tk_run);
    write_v3_takeover_to_both(v3_mem, mixed_db, sql_codec, sql_source, kOwner, "run-v3-tk");

    auto v3_succ = mv3::first_pub("run-v3-succ", mv3::solo_budget(), 40);
    attach_successor_lineage_with_receipt(v3_succ, v3_run3);
    write_v3_pub_to_both(v3_mem, mixed_db, sql_codec, sql_source, kOwner, v3_succ);

    // Relation rows in v3 for "run-v3"
    const auto v3_kid1 = mv3::child_record("child-v3-1", mv3::leaf_grant(), "run-v3", 1, ProgramChildState::Dispatched);
    const auto v3_kid2 = make_cancelled_child("child-v3-1", mv3::leaf_grant(), "run-v3", 1);
    const auto v3_kid3 = mv3::child_record("child-v3-2", mv3::leaf_grant(), "run-v3", 1, ProgramChildState::Publishing);
    const auto rel_h1 = ProgramChildRelationHead::create(
        {std::string(kOwner), "run-v3", 1, 1, 1, permanent_only(mv3::leaf_grant()), false, ""});
    const auto rel_h2 = ProgramChildRelationHead::create(
        {std::string(kOwner), "run-v3", 2, 1, 0, permanent_only(mv3::leaf_grant()), false, ""});
    const auto rel_h3 = ProgramChildRelationHead::create(
        {std::string(kOwner), "run-v3", 3, 2, 1, permanent_only(mv3::leaf_grant()), false, ""});
    write_v3_relation_to_both(
        v3_mem, mixed_db, sql_codec, sql_source, kOwner,
        ProgramChildRelation::create({std::string(kOwner), "run-v3", 0, v3_kid1, 1}), rel_h1);
    write_v3_relation_to_both(
        v3_mem, mixed_db, sql_codec, sql_source, kOwner,
        ProgramChildRelation::create({std::string(kOwner), "run-v3", 0, v3_kid2, 2}), rel_h2);
    write_v3_relation_to_both(
        v3_mem, mixed_db, sql_codec, sql_source, kOwner,
        ProgramChildRelation::create({std::string(kOwner), "run-v3", 1, v3_kid3, 1}), rel_h3);

    v3_subj.runs = {"run-v3", "run-v3-tk", "run-v3-succ", "run-v3-absent"};
    v3_subj.lineages = {v3_run1.run_lineage->lineage_id(), v3_tk_run.run_lineage->lineage_id(), "lin-v3-absent"};
    v3_subj.lineage_heads[v3_run1.run_lineage->lineage_id()] = {
        v3_run1.run_lineage->id(), v3_run2.run_lineage->id(), v3_run3.run_lineage->id(), v3_succ.run_lineage->id()};
    v3_subj.parents    = {"run-v3", "parent-v3-absent"};
    v3_subj.children   = {"child-v3-1", "child-v3-2", "child-absent"};
    v3_subj.effect_ids = {"effect-one", "effect-absent"};

    // Stage graph_migration_capsule under its bound owner ("capsule-owner") and run ("capsule-run").
    mv3::MemoryV3Storage v3_cap_mem(mv3::config_with_k(2), mv3::LayoutOptions{3}, mv3::kFixtureKeptScopes);
    const auto&          capsule   = record_v3_cases::graph_migration_capsule();
    const auto           cap_start = first_pub_for_owner("capsule-owner", "capsule-run", large_parent_budget(), 10);
    const auto           cap_lease = mv3::lease_for(cap_start, mv3::digest('7'));
    write_v3_pub_to_both(v3_cap_mem, mixed_db, sql_codec, sql_source, "capsule-owner", cap_start, nullptr, &cap_lease);
    const auto cap_next = mv3::next_pub(cap_start, 20);
    write_v3_pub_to_both(v3_cap_mem, mixed_db, sql_codec, sql_source, "capsule-owner", cap_next, &cap_lease, nullptr,
                         &capsule);
    CompareSubjects cap_subj{"capsule-owner"};
    cap_subj.runs     = {"capsule-run"};
    cap_subj.capsules = {{"capsule-run", capsule.source_lineage_head_id()}, {"capsule-run", "sha256:missing"}};

    // Also include child_synthesis_publication under "owner-golden".
    mv3::MemoryV3Storage v3_golden_mem(mv3::config_with_k(2), mv3::LayoutOptions{3}, mv3::kFixtureKeptScopes);
    auto                 synth_pub = record_v3_cases::child_synthesis_publication(false);
    {
        ProgramEvent started;
        started.sequence           = 1;
        started.timestamp_ms       = synth_pub.run_record.created_at_ms();
        started.run_id             = synth_pub.run_record.run_id();
        started.program_version_id = synth_pub.run_record.program_version_id();
        started.bundle_id          = synth_pub.run_record.bundle_id();
        started.operation_id       = synth_pub.run_record.continuation().operation_id;
        started.core_generation_id = mv3::digest('4');
        started.core_run_id        = program_root_core_thread_id(synth_pub.run_record.run_id(), mv3::digest('4'));
        started.trace_id           = "trace-golden";
        started.kind               = ProgramEventKind::Started;
        started.payload            = ProgramStartedEvent{synth_pub.run_record.remaining_budget()};
        started.attempt            = synth_pub.run_record.continuation().attempt;
        synth_pub.events           = {ProgramEvent::create(std::move(started))};
    }
    write_v3_pub_to_both(v3_golden_mem, mixed_db, sql_codec, sql_source, synth_pub.run_record.owner_scope(), synth_pub);
    CompareSubjects golden_subj{synth_pub.run_record.owner_scope()};
    golden_subj.runs     = {synth_pub.run_record.run_id()};
    golden_subj.lineages = {synth_pub.run_lineage->lineage_id()};
    golden_subj.lineage_heads[synth_pub.run_lineage->lineage_id()] = {synth_pub.run_lineage->id()};

    // Compare mixed store vs v2_only and vs v3_mem across all owners and every read method.
    compare_public_and_validator(
        mixed, v2_only, [&] { return SqliteStoreShadowAccess::make_transition_reads(v2_only, kOwner); }, v2_subj,
        "mixed vs v2_only");
    compare_v3_side(mixed, v3_mem, v3_subj, "mixed vs v3_mem");
    compare_v3_side(mixed, v3_cap_mem, cap_subj, "mixed vs v3_cap");
    compare_v3_side(mixed, v3_golden_mem, golden_subj, "mixed vs v3_golden");
}

// ---------------------------------------------------------------------------------------------------------------------
// 3. DualStreamLayout refusal when both v2 head and v3 ref exist for run, lineage, or single-stream relation
// ---------------------------------------------------------------------------------------------------------------------

TEST(SqliteV3MixedReads, DualStreamLayoutRefusesRunLineageAndRelationWithStreamName) {
    TempDir                      dir;
    SQLiteProgramTransitionStore store((dir.path / "dual-stream.db").string(), v2_store_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);

    // 1. Run with both v2 head and v3 run_ref ("dual-run") + lineage with both ("dual-lin")
    auto dual_v2 = mv3::first_pub("dual-run", large_parent_budget(), 10);
    mv3::attach_initial_lineage(dual_v2);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, dual_v2), ProgramTransitionPublishResult::Published);
    const std::string dual_lin_id = dual_v2.run_lineage->lineage_id();

    // 2. Clean v2 relation parent ("dual-parent") in v2 tables
    auto par_v2 = mv3::first_pub("dual-parent", large_parent_budget(), 12);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, par_v2), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.insert_child_relation_sync(
                  kOwner, "dual-parent", 1,
                  mv3::child_record("kid-v2", mv3::leaf_grant(), "dual-parent", 1, ProgramChildState::Dispatched))
                  .status,
              ProgramChildRelationStatus::Applied);

    // Now write matching v3 run_ref + lineage_ref for dual-run / dual-lin, and relation_ref for dual-parent.
    SqliteV3Codec      codec(db, mv3::config_with_k(2), true);
    SqliteLayoutSource source(db);
    write_v3_pub_to_sql(db, codec, source, kOwner, dual_v2);
    write_v3_relation_to_sql(
        db, codec, source, kOwner,
        ProgramChildRelation::create(
            {std::string(kOwner), "dual-parent", 0,
             mv3::child_record("kid-v3", mv3::leaf_grant(), "dual-parent", 1, ProgramChildState::Dispatched), 1}),
        ProgramChildRelationHead::create(
            {std::string(kOwner), "dual-parent", 1, 1, 1, permanent_only(mv3::leaf_grant()), false, ""}));

    const auto reads = SqliteStoreShadowAccess::make_transition_reads(store, kOwner);
    const auto hook_dummy_run = dual_v2.run_record;

    // Run-routed public reads & TransitionReads must refuse with DualStreamLayout naming "dual-run".
    expect_dual_stream_throw([&] { return store.load_sync(kOwner, "dual-run"); }, "dual-run", "load_sync");
    expect_dual_stream_throw([&] { return store.latest_sync(kOwner, "dual-run"); }, "dual-run", "latest_sync");
    expect_dual_stream_throw([&] { return store.load_run_publication_head_sync(kOwner, "dual-run"); }, "dual-run",
                             "load_run_publication_head_sync");
    expect_dual_stream_throw([&] { return store.load_command_publication_head_sync(kOwner, "dual-run"); }, "dual-run",
                             "load_command_publication_head_sync");
    expect_dual_stream_throw([&] { return store.load_events_sync(kOwner, "dual-run", 0); }, "dual-run",
                             "load_events_sync");
    expect_dual_stream_throw([&] { return store.load_effects_sync(kOwner, "dual-run", 0); }, "dual-run",
                             "load_effects_sync");
    expect_dual_stream_throw([&] { return store.load_javascript_commands_sync(kOwner, "dual-run", 0); }, "dual-run",
                             "load_javascript_commands_sync");
    expect_dual_stream_throw([&] { return store.load_context_publications_sync(kOwner, "dual-run", 0); }, "dual-run",
                             "load_context_publications_sync");
    expect_dual_stream_throw([&] { return store.load_hook_outbox_entries_sync(kOwner, "dual-run"); }, "dual-run",
                             "load_hook_outbox_entries_sync");
    expect_dual_stream_void_throw([&] { store.verify_stored_history_sync(kOwner, "dual-run"); }, "dual-run",
                                  "verify_stored_history_sync");
    expect_dual_stream_throw([&] { return store.load_child_syntheses_sync(kOwner, "dual-run"); }, "dual-run",
                             "load_child_syntheses_sync");
    expect_dual_stream_throw([&] { return store.load_migration_plan_sync(kOwner, "dual-run"); }, "dual-run",
                             "load_migration_plan_sync");
    expect_dual_stream_throw([&] { return store.load_run_lineage_sync(kOwner, "dual-run"); }, "dual-run",
                             "load_run_lineage_sync");
    expect_dual_stream_throw([&] { return store.load_execution_lease_sync(kOwner, "dual-run"); }, "dual-run",
                             "load_execution_lease_sync");
    expect_dual_stream_throw([&] { return store.load_graph_migration_capsule_sync(kOwner, "dual-run", mv3::digest('a')); },
                             "dual-run", "load_graph_migration_capsule_sync");

    expect_dual_stream_throw([&] { return reads->run_record("dual-run", transition::TransitionReads::Lock::None); },
                             "dual-run", "tr.run_record");
    expect_dual_stream_throw([&] { return reads->journal_record("dual-run", transition::TransitionReads::Lock::None); },
                             "dual-run", "tr.journal_record");
    expect_dual_stream_throw([&] { return reads->effect_id_published("dual-run", "ef"); }, "dual-run",
                             "tr.effect_id_published");
    expect_dual_stream_throw([&] { return reads->command_log("dual-run"); }, "dual-run", "tr.command_log");
    expect_dual_stream_throw([&] { return reads->latest_command("dual-run"); }, "dual-run", "tr.latest_command");
    expect_dual_stream_throw([&] { return reads->run_lineage_id("dual-run"); }, "dual-run", "tr.run_lineage_id");
    expect_dual_stream_throw([&] { return reads->context_history("dual-run"); }, "dual-run", "tr.context_history");
    expect_dual_stream_throw([&] { return reads->latest_context_publication("dual-run"); }, "dual-run",
                             "tr.latest_context_publication");
    expect_dual_stream_throw([&] { return reads->synthesis_heads("dual-run"); }, "dual-run", "tr.synthesis_heads");
    expect_dual_stream_throw([&] { return reads->hook_heads("dual-run", hook_dummy_run); }, "dual-run",
                             "tr.hook_heads");
    expect_dual_stream_throw([&] { return reads->hook_head_for_invocation("dual-run", "h1", hook_dummy_run); },
                             "dual-run", "tr.hook_head_for_invocation");
    expect_dual_stream_throw([&] { return reads->graph_migration_capsule("dual-run", mv3::digest('a')); }, "dual-run",
                             "tr.graph_migration_capsule");

    // Lineage-routed reads must refuse with DualStreamLayout naming dual_lin_id.
    expect_dual_stream_throw([&] { return store.load_lineage_sync(kOwner, dual_lin_id); }, dual_lin_id,
                             "load_lineage_sync");
    expect_dual_stream_throw([&] { return store.load_lineage_head_sync(kOwner, dual_lin_id, dual_v2.run_lineage->id()); },
                             dual_lin_id, "load_lineage_head_sync");
    expect_dual_stream_throw([&] { return store.load_generation_sync(kOwner, dual_lin_id, 1); }, dual_lin_id,
                             "load_generation_sync");
    expect_dual_stream_throw([&] { return store.load_generation_initial_publication_sync(kOwner, dual_lin_id, 1); },
                             dual_lin_id, "load_generation_initial_publication_sync");
    expect_dual_stream_throw([&] { return reads->lineage_head(dual_lin_id, transition::TransitionReads::Lock::None); },
                             dual_lin_id, "tr.lineage_head");
    expect_dual_stream_throw([&] { return reads->generation(dual_lin_id, 1); }, dual_lin_id, "tr.generation");

    // Single-stream relation reads must refuse with DualStreamLayout naming "dual-parent", while union succeeds.
    expect_dual_stream_throw([&] { return store.load_child_relation_head_sync(kOwner, "dual-parent"); }, "dual-parent",
                             "load_child_relation_head_sync");
    expect_dual_stream_throw([&] { return store.load_child_relation_sync(kOwner, "dual-parent", "kid-v2"); },
                             "dual-parent", "load_child_relation_sync");
    expect_dual_stream_throw(
        [&] { return reads->relation_head("dual-parent", transition::TransitionReads::Lock::None); }, "dual-parent",
        "tr.relation_head");
    expect_dual_stream_throw(
        [&] { return reads->relation_row("dual-parent", "kid-v2", transition::TransitionReads::Lock::None); },
        "dual-parent", "tr.relation_row");
    EXPECT_NO_THROW((void)store.load_child_relations_sync(kOwner, "dual-parent", false));
}

// ---------------------------------------------------------------------------------------------------------------------
// 4. V3 errors never silently fall back to v2, and stored codec_profile rows are reloaded without inserting on read
// ---------------------------------------------------------------------------------------------------------------------

TEST(SqliteV3MixedReads, V3StreamNeverSilentlyFallsBackToV2AndHonorsStoredCodecProfiles) {
    TempDir dir;

    // Subtest A: corrupt v3 stream must throw rather than falling back to orphan v2 rows or returning empty.
    {
        const fs::path               corrupt_path = dir.path / "corrupt-v3.db";
        SQLiteProgramTransitionStore store(corrupt_path.string());
        sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);
        SqliteV3Codec                codec(db, mv3::config_with_k(2), true);
        SqliteLayoutSource           source(db);

        auto pub = mv3::with_run_data(mv3::first_pub("run-v3-bad", mv3::solo_budget(), 10), [](ProgramRunRecordData& d) {
            d.recorded_binding_set_fingerprint = mv3::digest('4');
        });
        const auto lease1 = mv3::lease_for(pub, mv3::digest('6'));
        write_v3_pub_to_sql(db, codec, source, kOwner, pub, nullptr, &lease1);

        // Add an orphaned v2 lease row without any v2 run head row (program_execution_leases_v1 has no run_head FK).
        exec_sql_insert_v2_lease(db, kOwner, "run-v3-bad", lease1);

        // Corrupt the stored v3 segment body.
        exec_sql_with_blob(db, "UPDATE run_segment SET body = ?1 WHERE owner_ordinal = 1 AND run_ordinal = 1 AND sequence = 1;",
                           "not-a-valid-frame");

        const auto reads = SqliteStoreShadowAccess::make_transition_reads(store, kOwner);
        EXPECT_THROW((void)store.load_sync(kOwner, "run-v3-bad"), std::invalid_argument);
        EXPECT_THROW((void)store.load_execution_lease_sync(kOwner, "run-v3-bad"), std::invalid_argument);
        EXPECT_THROW(store.verify_stored_history_sync(kOwner, "run-v3-bad"), std::invalid_argument);
        EXPECT_THROW((void)reads->run_record("run-v3-bad", transition::TransitionReads::Lock::None), std::invalid_argument);
    }

    // Subtest B: stored codec_profile rows (e.g. restart_frame_k = 1) are reloaded live and on reopen without inserts.
    {
        const fs::path               profiles_path = dir.path / "profiles.db";
        SQLiteProgramTransitionStore live_reader(profiles_path.string());
        sqlite3*                     db = SqliteStoreShadowAccess::database_handle(live_reader);

        SqliteV3Codec      writer_k1(db, mv3::config_with_k(1), true);
        SqliteLayoutSource src(db);

        const auto p1 = mv3::first_pub("run-k1", mv3::solo_budget(), 10);
        write_v3_pub_to_sql(db, writer_k1, src, kOwner, p1);

        auto p2     = mv3::next_pub(p1, 20);
        p2.commands = {mv3::command_for("run-k1", 1)};
        write_v3_pub_to_sql(db, writer_k1, src, kOwner, p2);

        auto p3     = mv3::next_pub(p2, 30);
        p3.commands = {mv3::await_for(2)};
        write_v3_pub_to_sql(db, writer_k1, src, kOwner, p3);

        const auto p4 = mv3::interrupted_effect_pub(p3);
        write_v3_pub_to_sql(db, writer_k1, src, kOwner, p4);

        const std::int64_t count_before = query_i64(db, "SELECT COUNT(*) FROM codec_profile;");
        ASSERT_GE(count_before, 2);

        const mv3::V3Reader oracle(writer_k1.env(), src);
        expect_eq_text(live_reader.load_sync(kOwner, "run-k1"), oracle.run(kOwner, "run-k1"), "live load_sync");
        expect_eq_text(live_reader.load_events_sync(kOwner, "run-k1", 0), oracle.events(kOwner, "run-k1", 0),
                       "live events");
        expect_eq_text(live_reader.load_effects_sync(kOwner, "run-k1", 0), oracle.effects(kOwner, "run-k1", 0),
                       "live effects");
        expect_eq_text(live_reader.load_javascript_commands_sync(kOwner, "run-k1", 0),
                       oracle.javascript_commands(kOwner, "run-k1", 0), "live commands");
        EXPECT_NO_THROW(live_reader.verify_stored_history_sync(kOwner, "run-k1"));
        {
            const auto live_reads = SqliteStoreShadowAccess::make_transition_reads(live_reader, kOwner);
            expect_eq_text(live_reads->run_record("run-k1", transition::TransitionReads::Lock::None),
                           oracle.run(kOwner, "run-k1"), "live tr.run_record");
            expect_eq_text(live_reads->command_log("run-k1").get(), oracle.javascript_commands(kOwner, "run-k1", 0),
                           "live tr.command_log");
            expect_eq_text(live_reads->context_history("run-k1").get(), oracle.context_publications(kOwner, "run-k1", 0),
                           "live tr.context_history");
        }
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM codec_profile;"), count_before);

        // Fresh store opened with default configuration (k = 8) reads k = 1 frames and never writes codec_profile.
        SQLiteProgramTransitionStore reopened(profiles_path.string());
        sqlite3*                     reopened_db = SqliteStoreShadowAccess::database_handle(reopened);
        EXPECT_EQ(query_i64(reopened_db, "SELECT COUNT(*) FROM codec_profile;"), count_before);
        expect_eq_text(reopened.load_sync(kOwner, "run-k1"), std::optional<ProgramRunRecord>(p4.run_record),
                       "reopened load_sync");
        expect_eq_text(reopened.load_events_sync(kOwner, "run-k1", 0), oracle.events(kOwner, "run-k1", 0),
                       "reopened events");
        expect_eq_text(reopened.load_effects_sync(kOwner, "run-k1", 0), oracle.effects(kOwner, "run-k1", 0),
                       "reopened effects");
        expect_eq_text(reopened.load_javascript_commands_sync(kOwner, "run-k1", 0),
                       oracle.javascript_commands(kOwner, "run-k1", 0), "reopened commands");
        EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, "run-k1"));
        EXPECT_EQ(query_i64(reopened_db, "SELECT COUNT(*) FROM codec_profile;"), count_before);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// 5. Run ordinal created by a parent's v3 relation without a run_ref routes to v2 cleanly (or empty if no v2 head)
// ---------------------------------------------------------------------------------------------------------------------

TEST(SqliteV3MixedReads, RunOrdinalWithoutRunRefRoutesToV2Cleanly) {
    TempDir                      dir;
    SQLiteProgramTransitionStore store((dir.path / "orphan-run-ordinal.db").string(), v2_store_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);

    // 1. Publish "child-only-v2" in v2.
    const auto child_v2_pub = mv3::first_pub("child-only-v2", mv3::child_grant(), 10);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, child_v2_pub), ProgramTransitionPublishResult::Published);

    // 2. Publish "parent-v3" in v3 and write v3 relations naming both "child-only-v2" and "orphan-no-v2".
    SqliteV3Codec      codec(db, mv3::config_with_k(2), true);
    SqliteLayoutSource source(db);
    write_v3_pub_to_sql(db, codec, source, kOwner, mv3::first_pub("parent-v3", large_parent_budget(), 20));

    write_v3_relation_to_sql(
        db, codec, source, kOwner,
        ProgramChildRelation::create(
            {std::string(kOwner), "parent-v3", 0,
             mv3::child_record("child-only-v2", mv3::leaf_grant(), "parent-v3", 1, ProgramChildState::Dispatched), 1}),
        ProgramChildRelationHead::create(
            {std::string(kOwner), "parent-v3", 1, 1, 1, permanent_only(mv3::leaf_grant()), false, ""}));
    write_v3_relation_to_sql(
        db, codec, source, kOwner,
        ProgramChildRelation::create(
            {std::string(kOwner), "parent-v3", 1,
             mv3::child_record("orphan-no-v2", mv3::leaf_grant(), "parent-v3", 1, ProgramChildState::Publishing), 1}),
        ProgramChildRelationHead::create(
            {std::string(kOwner), "parent-v3", 2, 2, 2, permanent_only(mv3::leaf_grant()), false, ""}));

    // Confirm both child run ids exist in the v3 `run` table without a `run_ref`.
    const auto owner_ord = source.find_owner(kOwner);
    ASSERT_TRUE(owner_ord.has_value());
    const auto child_v2_ord = source.find_run(*owner_ord, "child-only-v2");
    const auto orphan_ord   = source.find_run(*owner_ord, "orphan-no-v2");
    ASSERT_TRUE(child_v2_ord.has_value());
    ASSERT_TRUE(orphan_ord.has_value());
    EXPECT_FALSE(source.run_ref(*child_v2_ord).has_value());
    EXPECT_FALSE(source.run_ref(*orphan_ord).has_value());

    const auto reads = SqliteStoreShadowAccess::make_transition_reads(store, kOwner);

    // "child-only-v2" must route cleanly to v2 without throwing DualStreamLayout or returning absent.
    expect_eq_text(store.load_sync(kOwner, "child-only-v2"), std::optional<ProgramRunRecord>(child_v2_pub.run_record),
                   "child-only-v2 load_sync");
    expect_eq_text(store.latest_sync(kOwner, "child-only-v2"),
                   std::optional<ProgramJournalRecord>(child_v2_pub.journal_record), "child-only-v2 latest_sync");
    expect_eq_text(store.load_events_sync(kOwner, "child-only-v2", 0), child_v2_pub.events, "child-only-v2 events");
    expect_eq_text(reads->run_record("child-only-v2", transition::TransitionReads::Lock::None),
                   std::optional<ProgramRunRecord>(child_v2_pub.run_record), "child-only-v2 tr.run_record");

    // "orphan-no-v2" has neither a v2 head nor a v3 run_ref -> absent / empty without throwing.
    EXPECT_FALSE(store.load_sync(kOwner, "orphan-no-v2").has_value());
    EXPECT_FALSE(store.latest_sync(kOwner, "orphan-no-v2").has_value());
    EXPECT_TRUE(store.load_events_sync(kOwner, "orphan-no-v2", 0).empty());
    EXPECT_FALSE(reads->run_record("orphan-no-v2", transition::TransitionReads::Lock::None).has_value());
}

std::vector<ProgramChildRelation> query_v2_relation_rows_sql(const fs::path&  db_path,
                                                             std::string_view owner_scope,
                                                             std::string_view parent_run_id,
                                                             bool             open_only) {
    struct DbGuard {
        sqlite3* db = nullptr;
        ~DbGuard() {
            if (db) sqlite3_close(db);
        }
    } ro;
    if (sqlite3_open_v2(db_path.c_str(), &ro.db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        throw std::runtime_error(ro.db ? sqlite3_errmsg(ro.db) : "sqlite3_open_v2 failed");
    }
    const char* sql = open_only
                          ? "SELECT row_bytes FROM program_child_relations_v1 "
                            "WHERE owner_scope = ?1 AND parent_run_id = ?2 AND open = 1 ORDER BY ordinal"
                          : "SELECT row_bytes FROM program_child_relations_v1 "
                            "WHERE owner_scope = ?1 AND parent_run_id = ?2 ORDER BY ordinal";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(ro.db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(ro.db));
    }
    struct StmtGuard {
        sqlite3_stmt* s = nullptr;
        ~StmtGuard() {
            if (s) sqlite3_finalize(s);
        }
    } sg{stmt};

    if (sqlite3_bind_text(stmt, 1, owner_scope.data(), static_cast<int>(owner_scope.size()), SQLITE_TRANSIENT) !=
            SQLITE_OK ||
        sqlite3_bind_text(stmt, 2, parent_run_id.data(), static_cast<int>(parent_run_id.size()), SQLITE_TRANSIENT) !=
            SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(ro.db));
    }

    std::vector<ProgramChildRelation> rows;
    while (true) {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) throw std::runtime_error(sqlite3_errmsg(ro.db));
        const auto* bytes = static_cast<const char*>(sqlite3_column_blob(stmt, 0));
        const int   size  = sqlite3_column_bytes(stmt, 0);
        rows.push_back(ProgramChildRelation::parse(
            std::string_view(bytes ? bytes : "", size > 0 ? static_cast<std::size_t>(size) : 0U)));
    }
    return rows;
}

void exec_sql_insert_v2_capsule(sqlite3* db, const GraphMigrationCapsule& capsule) {
    static constexpr std::string_view kSql =
        "INSERT INTO program_graph_migration_capsules_v1"
        "(owner_scope, source_run_id, source_lineage_head_id, capsule_id, capsule_bytes) "
        "VALUES(?1, ?2, ?3, ?4, ?5);";
    sqlite3_stmt*     stmt = nullptr;
    const std::string sql(kSql);
    if (sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    struct StmtGuard {
        sqlite3_stmt* s = nullptr;
        ~StmtGuard() {
            if (s) sqlite3_finalize(s);
        }
    } sg{stmt};

    const std::string owner = capsule.owner_scope();
    const std::string run   = capsule.source_run_id();
    const std::string head  = capsule.source_lineage_head_id();
    const std::string cid   = capsule.id();
    const std::string bytes = capsule.serialize_canonical();
    if (sqlite3_bind_text(stmt, 1, owner.data(), static_cast<int>(owner.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 2, run.data(), static_cast<int>(run.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 3, head.data(), static_cast<int>(head.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_text(stmt, 4, cid.data(), static_cast<int>(cid.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_blob(stmt, 5, bytes.empty() ? "" : bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT) !=
            SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    if (sqlite3_step(stmt) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

TEST(SqliteV3MixedReads, V2OnlyLoadChildRelationsMatchesOlderLayoutQueryRowsAndOrder) {
    TempDir        dir;
    const fs::path db_path = dir.path / "v2-only-relations.db";
    SQLiteProgramTransitionStore store(db_path.string(), v2_store_options());

    auto par_pub = mv3::first_pub("parent-v2", large_parent_budget(), 10);
    mv3::attach_initial_lineage(par_pub);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, par_pub), ProgramTransitionPublishResult::Published);

    struct ChildSpec {
        const char* id;
        bool        close;
        ProgramChildState state;
    };
    const std::vector<ChildSpec> specs = {
        {"child-z", true, ProgramChildState::Dispatched},
        {"child-m", false, ProgramChildState::Dispatched},
        {"child-a", true, ProgramChildState::Publishing},
        {"child-k", false, ProgramChildState::Publishing},
        {"child-c", true, ProgramChildState::Dispatched},
        {"child-b", false, ProgramChildState::Dispatched},
    };
    for (const auto& s : specs) {
        ASSERT_EQ(store.insert_child_relation_sync(
                      kOwner, "parent-v2", 1,
                      mv3::child_record(s.id, mv3::leaf_grant(), "parent-v2", 1, s.state))
                      .status,
                  ProgramChildRelationStatus::Applied);
        if (s.close) {
            ASSERT_EQ(store.update_child_relation_sync(
                          kOwner, "parent-v2", 1, std::nullopt,
                          make_cancelled_child(s.id, mv3::leaf_grant(), "parent-v2", 1))
                          .status,
                      ProgramChildRelationStatus::Applied);
        }
    }

    for (const bool open_only : {false, true}) {
        const auto actual   = store.load_child_relations_sync(kOwner, "parent-v2", open_only);
        const auto expected = query_v2_relation_rows_sql(db_path, kOwner, "parent-v2", open_only);
        expect_eq_text(actual, expected, open_only ? "parent-v2 open_only=true" : "parent-v2 open_only=false");
        std::vector<std::string> actual_ids;
        for (const auto& row : actual) actual_ids.push_back(row.child_run_id());
        if (open_only) {
            EXPECT_EQ(actual_ids, (std::vector<std::string>{"child-m", "child-k", "child-b"}));
        } else {
            EXPECT_EQ(actual_ids,
                      (std::vector<std::string>{"child-z", "child-m", "child-a", "child-k", "child-c", "child-b"}));
        }
    }

    // Verify SQL ORDER BY ordinal governs order rather than re-sorting in memory by parsed payload ordinal.
    auto par_sql = mv3::first_pub("parent-v2-sql-order", large_parent_budget(), 20);
    mv3::attach_initial_lineage(par_sql);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, par_sql), ProgramTransitionPublishResult::Published);
    const std::vector<ChildSpec> sql_specs = {
        {"child-z", true, ProgramChildState::Dispatched},
        {"child-m", false, ProgramChildState::Dispatched},
        {"child-a", true, ProgramChildState::Publishing},
        {"child-b", false, ProgramChildState::Publishing},
    };
    for (const auto& s : sql_specs) {
        ASSERT_EQ(store.insert_child_relation_sync(
                      kOwner, "parent-v2-sql-order", 1,
                      mv3::child_record(s.id, mv3::leaf_grant(), "parent-v2-sql-order", 1, s.state))
                      .status,
                  ProgramChildRelationStatus::Applied);
        if (s.close) {
            ASSERT_EQ(store.update_child_relation_sync(
                          kOwner, "parent-v2-sql-order", 1, std::nullopt,
                          make_cancelled_child(s.id, mv3::leaf_grant(), "parent-v2-sql-order", 1))
                          .status,
                      ProgramChildRelationStatus::Applied);
        }
    }
    sqlite3* db = SqliteStoreShadowAccess::database_handle(store);
    exec_sql(db,
             "UPDATE program_child_relations_v1 SET ordinal = 100 - ordinal "
             "WHERE owner_scope = 'owner-a' AND parent_run_id = 'parent-v2-sql-order';");

    for (const bool open_only : {false, true}) {
        const auto actual   = store.load_child_relations_sync(kOwner, "parent-v2-sql-order", open_only);
        const auto expected = query_v2_relation_rows_sql(db_path, kOwner, "parent-v2-sql-order", open_only);
        expect_eq_text(actual, expected,
                       open_only ? "parent-v2-sql-order open_only=true" : "parent-v2-sql-order open_only=false");
        std::vector<std::string> actual_ids;
        for (const auto& row : actual) actual_ids.push_back(row.child_run_id());
        if (open_only) {
            EXPECT_EQ(actual_ids, (std::vector<std::string>{"child-b", "child-m"}));
        } else {
            EXPECT_EQ(actual_ids, (std::vector<std::string>{"child-b", "child-a", "child-m", "child-z"}));
        }
    }
}

TEST(SqliteV3MixedReads, V2OnlyPublicLoadsExecutePreFeatureStatementCountsAndSeeCrossConnectionV3Writes) {
    mv3::ScopedSimulatedClock clock;
    TempDir                   dir;
    const fs::path            db_path    = dir.path / "v2-only-counts.db";
    const fs::path            other_path = dir.path / "untouched.db";

    SQLiteProgramTransitionStore untouched_store(other_path.string(), v2_store_options());
    ASSERT_EQ(SqliteStoreShadowAccess::statement_count(untouched_store), 0U);

    auto v2_run1 = mv3::with_run_data(mv3::first_pub("run-v2", large_parent_budget(), 10), [](ProgramRunRecordData& d) {
        d.recorded_binding_set_fingerprint = mv3::digest('4');
    });
    mv3::attach_initial_lineage(v2_run1);
    const auto v2_lease = mv3::lease_for(v2_run1, mv3::digest('6'));

    auto v2_run2                = mv3::next_pub(v2_run1, 20);
    v2_run2.commands            = {mv3::command_for("run-v2", 1)};
    v2_run2.context_publication = make_context_pub("run-v2", 1);
    mv3::attach_same_generation_lineage(v2_run2, *v2_run1.run_lineage);

    auto v2_run3 = mv3::interrupted_effect_pub(v2_run2);
    mv3::attach_same_generation_lineage(v2_run3, *v2_run2.run_lineage);

    const auto leased_pub = mv3::with_run_data(mv3::first_pub("run-v2-leased", mv3::solo_budget(), 15),
                                               [](ProgramRunRecordData& d) {
                                                   d.recorded_binding_set_fingerprint = mv3::digest('4');
                                               });
    const auto leased_lease = mv3::lease_for(leased_pub, mv3::digest('7'));
    const auto& capsule     = record_v3_cases::graph_migration_capsule();

    {
        SQLiteProgramTransitionStore writer(db_path.string(), v2_store_options());
        ASSERT_EQ(writer.compare_publish_execution_sync(kOwner, "", 1, v2_run1, std::nullopt, v2_lease),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer.compare_publish_execution_sync(kOwner, v2_run1.journal_record.id, 1, v2_run2, v2_lease,
                                                        v2_lease),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer.insert_child_relation_sync(
                      kOwner, "run-v2", 1,
                      mv3::child_record("child-v2-1", mv3::leaf_grant(), "run-v2", 1, ProgramChildState::Dispatched))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(writer.update_child_relation_sync(
                      kOwner, "run-v2", 1, std::nullopt,
                      make_cancelled_child("child-v2-1", mv3::leaf_grant(), "run-v2", 1))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(writer.insert_child_relation_sync(
                      kOwner, "run-v2", 1,
                      mv3::child_record("child-v2-2", mv3::leaf_grant(), "run-v2", 1, ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(writer.compare_publish_execution_sync(kOwner, v2_run2.journal_record.id, 1, v2_run3, v2_lease,
                                                        std::nullopt),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer.compare_publish_execution_sync(kOwner, "", 1, leased_pub, std::nullopt, leased_lease),
                  ProgramTransitionPublishResult::Published);
        exec_sql_insert_v2_capsule(SqliteStoreShadowAccess::database_handle(writer), capsule);
    }

    SQLiteProgramTransitionStore store(db_path.string(), v2_store_options());
    ASSERT_EQ(SqliteStoreShadowAccess::statement_count(store), 0U);

    auto measure = [&](auto&& fn) -> std::uint64_t {
        SqliteStoreShadowAccess::reset_statement_count(store);
        fn();
        return SqliteStoreShadowAccess::statement_count(store);
    };

    const std::string lin_id  = v2_run1.run_lineage->lineage_id();
    const std::string head_id = v2_run2.run_lineage->id();

    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.load_run_publication_head_sync(kOwner, "run-v2").has_value()); }), 1U)
        << "load_run_publication_head_sync";
    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.load_command_publication_head_sync(kOwner, "run-v2").has_value()); }), 1U)
        << "load_command_publication_head_sync";
    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.load_sync(kOwner, "run-v2").has_value()); }), 1U) << "load_sync";
    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.latest_sync(kOwner, "run-v2").has_value()); }), 1U) << "latest_sync";
    EXPECT_EQ(measure([&] { EXPECT_FALSE(store.load_events_sync(kOwner, "run-v2", 0).empty()); }), 1U)
        << "load_events_sync";
    EXPECT_EQ(measure([&] { EXPECT_FALSE(store.load_effects_sync(kOwner, "run-v2", 0).empty()); }), 1U)
        << "load_effects_sync";
    EXPECT_EQ(measure([&] { EXPECT_FALSE(store.load_javascript_commands_sync(kOwner, "run-v2", 0).empty()); }), 2U)
        << "load_javascript_commands_sync";
    EXPECT_EQ(measure([&] { EXPECT_FALSE(store.load_context_publications_sync(kOwner, "run-v2", 0).empty()); }), 2U)
        << "load_context_publications_sync";
    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.load_hook_outbox_entries_sync(kOwner, "run-v2").empty()); }), 2U)
        << "load_hook_outbox_entries_sync";
    EXPECT_EQ(measure([&] { EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "run-v2")); }), 4U)
        << "verify_stored_history_sync";
    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.load_child_syntheses_sync(kOwner, "run-v2").empty()); }), 1U)
        << "load_child_syntheses_sync";
    EXPECT_EQ(measure([&] { EXPECT_FALSE(store.load_migration_plan_sync(kOwner, "run-v2").has_value()); }), 1U)
        << "load_migration_plan_sync";
    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.load_lineage_sync(kOwner, lin_id).has_value()); }), 1U)
        << "load_lineage_sync";
    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.load_run_lineage_sync(kOwner, "run-v2").has_value()); }), 1U)
        << "load_run_lineage_sync";
    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.load_lineage_head_sync(kOwner, lin_id, head_id).has_value()); }), 1U)
        << "load_lineage_head_sync";
    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.load_generation_sync(kOwner, lin_id, 1).has_value()); }), 1U)
        << "load_generation_sync(cold)";
    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.load_generation_sync(kOwner, lin_id, 1).has_value()); }), 0U)
        << "load_generation_sync(warm)";
    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.load_generation_initial_publication_sync(kOwner, lin_id, 1).has_value()); }),
              1U)
        << "load_generation_initial_publication_sync";
    EXPECT_EQ(measure([&] {
                  EXPECT_TRUE(
                      store
                          .load_graph_migration_capsule_sync(
                              capsule.owner_scope(), capsule.source_run_id(), capsule.source_lineage_head_id())
                          .has_value());
              }),
              1U)
        << "load_graph_migration_capsule_sync";
    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.load_execution_lease_sync(kOwner, "run-v2-leased").has_value()); }), 1U)
        << "load_execution_lease_sync";
    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.load_child_relation_head_sync(kOwner, "run-v2").has_value()); }), 1U)
        << "load_child_relation_head_sync";
    EXPECT_EQ(measure([&] { EXPECT_TRUE(store.load_child_relation_sync(kOwner, "run-v2", "child-v2-1").has_value()); }),
              1U)
        << "load_child_relation_sync";
    EXPECT_EQ(measure([&] { EXPECT_EQ(store.load_child_relations_sync(kOwner, "run-v2", false).size(), 2U); }), 1U)
        << "load_child_relations_sync(all)";
    EXPECT_EQ(measure([&] { EXPECT_EQ(store.load_child_relations_sync(kOwner, "run-v2", true).size(), 1U); }), 1U)
        << "load_child_relations_sync(open)";

    EXPECT_EQ(SqliteStoreShadowAccess::statement_count(untouched_store), 0U);

    // A separate connection writing a v3 stream on the same file becomes visible immediately without stale flags.
    SQLiteProgramTransitionStore v3_writer(db_path.string(), v3_store_options());
    auto                         v3_live = mv3::first_pub("run-v3-live", large_parent_budget(), 50);
    mv3::attach_initial_lineage(v3_live);
    ASSERT_EQ(v3_writer.compare_publish_sync(kOwner, "", 1, v3_live), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(v3_writer.insert_child_relation_sync(
                  kOwner, "run-v3-live", 1,
                  mv3::child_record("child-v3-live", mv3::leaf_grant(), "run-v3-live", 1,
                                    ProgramChildState::Dispatched))
                  .status,
              ProgramChildRelationStatus::Applied);

    const auto loaded_v3 = store.load_sync(kOwner, "run-v3-live");
    ASSERT_TRUE(loaded_v3.has_value());
    EXPECT_EQ(loaded_v3->id(), v3_live.run_record.id());
    const auto loaded_v3_lin = store.load_run_lineage_sync(kOwner, "run-v3-live");
    ASSERT_TRUE(loaded_v3_lin.has_value());
    EXPECT_EQ(loaded_v3_lin->id(), v3_live.run_lineage->id());
    EXPECT_EQ(store.load_child_relations_sync(kOwner, "run-v3-live", false).size(), 1U);
    const auto loaded_v2 = store.load_sync(kOwner, "run-v2");
    ASSERT_TRUE(loaded_v2.has_value());
    EXPECT_EQ(loaded_v2->id(), v2_run3.run_record.id());
}

void exec_sql_insert_v2_generation(sqlite3*                    db,
                                   const ProgramRunGeneration& generation,
                                   std::string_view            publication_bytes) {
    struct StmtGuard {
        sqlite3_stmt* s = nullptr;
        ~StmtGuard() {
            if (s) sqlite3_finalize(s);
        }
    };
    const auto insert_row = [&](std::string_view sql, std::string_view bytes) {
        sqlite3_stmt*     stmt = nullptr;
        const std::string sql_copy(sql);
        if (sqlite3_prepare_v2(db, sql_copy.c_str(), static_cast<int>(sql_copy.size()), &stmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        StmtGuard sg{stmt};

        const std::string owner  = generation.owner_scope();
        const std::string lin_id = generation.lineage_id();
        const std::string gen_id = generation.id();
        const auto        gen_no = static_cast<sqlite3_int64>(generation.generation());
        if (sqlite3_bind_text(stmt, 1, owner.data(), static_cast<int>(owner.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
            sqlite3_bind_text(stmt, 2, lin_id.data(), static_cast<int>(lin_id.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
            sqlite3_bind_int64(stmt, 3, gen_no) != SQLITE_OK ||
            sqlite3_bind_text(stmt, 4, gen_id.data(), static_cast<int>(gen_id.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
            sqlite3_bind_blob(stmt, 5, bytes.empty() ? "" : bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT) !=
                SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        if (sqlite3_step(stmt) != SQLITE_DONE) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
    };

    insert_row("INSERT INTO program_run_generations_v1"
               "(owner_scope, lineage_id, generation, generation_id, canonical_bytes) "
               "VALUES(?1, ?2, ?3, ?4, ?5);",
               generation.serialize_canonical());
    insert_row("INSERT INTO program_run_generation_publications_v1"
               "(owner_scope, lineage_id, generation, generation_id, canonical_bytes) "
               "VALUES(?1, ?2, ?3, ?4, ?5);",
               publication_bytes);
}

TEST(SqliteV3MixedReads, WarmGenerationCacheAnswersWithZeroStatementsWhileUncachedReadsCheckDualStreamLayout) {
    TempDir        dir;
    const fs::path db_path = dir.path / "warm-generation-cache.db";

    SQLiteProgramTransitionStore store(db_path.string(), v2_store_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);

    auto gen1_pub = mv3::first_pub("dual-cache-run", large_parent_budget(), 10);
    mv3::attach_initial_lineage(gen1_pub);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, gen1_pub), ProgramTransitionPublishResult::Published);
    const std::string          lin_id      = gen1_pub.run_lineage->lineage_id();
    const ProgramRunGeneration stored_gen1 = *gen1_pub.run_generation;

    // Add a second generation row on the same older-layout lineage without warming it in `store`.
    auto gen2_pub = mv3::first_pub("dual-cache-run-2", large_parent_budget(), 20);
    attach_successor_lineage_with_receipt(gen2_pub, gen1_pub);
    const ProgramRunGeneration stored_gen2 = *gen2_pub.run_generation;
    exec_sql_insert_v2_generation(db, stored_gen2, gen2_pub.serialize_canonical());

    {
        SQLiteProgramTransitionStore v2_reader(db_path.string(), v2_store_options());
        const auto                   loaded_gen2 = v2_reader.load_generation_sync(kOwner, lin_id, 2);
        ASSERT_TRUE(loaded_gen2.has_value());
        EXPECT_EQ(loaded_gen2->serialize_canonical(), stored_gen2.serialize_canonical());
    }

    // Warm only generation 1 on `store`.
    SqliteStoreShadowAccess::reset_statement_count(store);
    const auto cold_gen1 = store.load_generation_sync(kOwner, lin_id, 1);
    EXPECT_EQ(SqliteStoreShadowAccess::statement_count(store), 1U);
    ASSERT_TRUE(cold_gen1.has_value());
    EXPECT_EQ(cold_gen1->serialize_canonical(), stored_gen1.serialize_canonical());

    SqliteStoreShadowAccess::reset_statement_count(store);
    const auto warm_gen1 = store.load_generation_sync(kOwner, lin_id, 1);
    EXPECT_EQ(SqliteStoreShadowAccess::statement_count(store), 0U);
    ASSERT_TRUE(warm_gen1.has_value());
    EXPECT_EQ(warm_gen1->serialize_canonical(), stored_gen1.serialize_canonical());

    // Add a v3 lineage ref for `lin_id` through the test access.
    SqliteV3Codec      codec(db, mv3::config_with_k(2), true);
    SqliteLayoutSource source(db);
    write_v3_pub_to_sql(db, codec, source, kOwner, gen1_pub);
    const auto owner_ord = source.find_owner(kOwner);
    ASSERT_TRUE(owner_ord.has_value());
    const auto lin_ord = source.find_lineage(*owner_ord, lin_id);
    ASSERT_TRUE(lin_ord.has_value());
    EXPECT_TRUE(source.lineage_ref(*lin_ord).has_value());

    // Cached generation 1 is immutable once written and continues to answer with zero statements.
    SqliteStoreShadowAccess::reset_statement_count(store);
    const auto cached_after_v3 = store.load_generation_sync(kOwner, lin_id, 1);
    EXPECT_EQ(SqliteStoreShadowAccess::statement_count(store), 0U);
    ASSERT_TRUE(cached_after_v3.has_value());
    EXPECT_EQ(cached_after_v3->id(), stored_gen1.id());
    EXPECT_EQ(cached_after_v3->serialize_canonical(), stored_gen1.serialize_canonical());

    // Uncached generation reads (both an existing uncached ordinal and an absent ordinal) execute SQL and refuse.
    SqliteStoreShadowAccess::reset_statement_count(store);
    expect_dual_stream_throw([&] { return store.load_generation_sync(kOwner, lin_id, 2); }, lin_id,
                             "uncached stored generation");
    EXPECT_GT(SqliteStoreShadowAccess::statement_count(store), 0U);

    SqliteStoreShadowAccess::reset_statement_count(store);
    expect_dual_stream_throw([&] { return store.load_generation_sync(kOwner, lin_id, 3); }, lin_id,
                             "uncached absent generation");
    EXPECT_GT(SqliteStoreShadowAccess::statement_count(store), 0U);

    // An uncached handle refuses generation 1 itself with DualStreamLayout.
    {
        SQLiteProgramTransitionStore uncached_store(db_path.string(), v2_store_options());
        SqliteStoreShadowAccess::reset_statement_count(uncached_store);
        expect_dual_stream_throw([&] { return uncached_store.load_generation_sync(kOwner, lin_id, 1); }, lin_id,
                                 "uncached store generation 1");
        EXPECT_GT(SqliteStoreShadowAccess::statement_count(uncached_store), 0U);
    }

    // Uncached lineage reads, validator reads, and writes on `lin_id` check the layout and refuse.
    expect_dual_stream_throw([&] { return store.load_lineage_sync(kOwner, lin_id); }, lin_id, "load_lineage_sync");
    const auto reads = SqliteStoreShadowAccess::make_transition_reads(store, kOwner);
    expect_dual_stream_throw([&] { return reads->generation(lin_id, 1); }, lin_id, "tr.generation");

    auto next_on_dual = mv3::next_pub(gen1_pub, 30);
    mv3::attach_same_generation_lineage(next_on_dual, *gen1_pub.run_lineage);
    expect_dual_stream_throw(
        [&] { return store.compare_publish_sync(kOwner, gen1_pub.journal_record.id, 1, next_on_dual); }, lin_id,
        "compare_publish_sync");

    SqliteStoreShadowAccess::reset_statement_count(store);
    const auto still_cached = store.load_generation_sync(kOwner, lin_id, 1);
    EXPECT_EQ(SqliteStoreShadowAccess::statement_count(store), 0U);
    ASSERT_TRUE(still_cached.has_value());
    EXPECT_EQ(still_cached->serialize_canonical(), stored_gen1.serialize_canonical());
}

TEST(SqliteV3MixedReads, SeededV2ToV3SeamSplicesAllReadsDetectsSeamCorruptionsAndGuardsWriteFormat2) {
    TempDir        dir;
    const fs::path db_path = dir.path / "seeded-mixed.db";
    const mv3::ScopedSimulatedClock sim_clock;

    const auto interrupted_effect_with_id = [](const ProgramTransitionPublication& prev, std::string effect_id,
                                               std::int64_t time) -> ProgramTransitionPublication {
        const auto& prev_run = prev.run_record;
        const auto  kept     = prev_run.remaining_budget();
        auto        pending  = mv3::pending_effect(std::move(effect_id));
        const auto  cp       = mv3::checkpoint_of(prev_run.run_id());
        auto journal = ProgramJournalRecord::create(
            {prev.journal_record.id, prev_run.run_id(), prev_run.program_version_id(), prev_run.bundle_id(),
             prev.journal_record.sequence + 1,
             {"root", ContinuationState::Interrupted, prev_run.continuation().attempt,
              prev_run.continuation().fence},
             kept, {}, cp, time});
        ProgramResultData result_data;
        result_data.status             = ProgramTerminalStatus::Interrupted;
        result_data.run_id             = prev_run.run_id();
        result_data.program_version_id = prev_run.program_version_id();
        result_data.bundle_id          = prev_run.bundle_id();
        result_data.attempt            = prev_run.continuation().attempt;
        result_data.output             = json::object();
        result_data.remaining_budget   = kept;
        result_data.checkpoint         = cp;
        result_data.interrupt = ProgramInterrupt{"main", pending.core_interrupt_value(), std::nullopt, pending};

        auto data             = mv3::copy_run_record_data(prev_run);
        data.continuation     = journal.continuation;
        data.exact_checkpoint = cp;
        data.pending_effect   = pending;
        data.terminal_result  = ProgramResult::create(std::move(result_data));
        data.journal_head     = journal.id;
        data.event_sequence   = prev_run.event_sequence() + 1;
        data.effect_sequence  = prev_run.effect_sequence() + 1;
        data.updated_at_ms    = time;
        const auto event_seq  = data.event_sequence;
        const auto effect_seq = data.effect_sequence;
        return {ProgramRunRecord::create(std::move(data)), std::move(journal),
                {mv3::make_event(prev_run.run_id(), event_seq, ProgramEventKind::Terminal,
                                 ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, time,
                                 prev_run.continuation().attempt)},
                {{effect_seq, std::move(pending)}}};
    };
    const auto resume_after_effect = [](const ProgramTransitionPublication& interrupted,
                                        std::int64_t time) -> ProgramTransitionPublication {
        const auto& prev = interrupted.run_record;
        const ProgramContinuation cont{"root", ContinuationState::Running, prev.continuation().attempt + 1,
                                       prev.continuation().fence};
        auto journal = ProgramJournalRecord::create(
            {interrupted.journal_record.id, prev.run_id(), prev.program_version_id(), prev.bundle_id(),
             interrupted.journal_record.sequence + 1, cont, prev.remaining_budget(), {}, prev.exact_checkpoint(),
             time});
        auto data             = mv3::copy_run_record_data(prev);
        data.continuation     = journal.continuation;
        data.pending_effect   = std::nullopt;
        data.terminal_result  = std::nullopt;
        data.journal_head     = journal.id;
        data.updated_at_ms    = time;
        return {ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
    };
    const auto checkpoint_entry = [](std::uint64_t sequence, bool completed,
                                     const json& handoff) -> ProgramJavaScriptCommandJournalEntry {
        std::optional<json> result;
        if (completed) {
            result = json{{"status", "completed"},
                          {"output", handoff},
                          {"failure", nullptr},
                          {"execution_trace", json::array()},
                          {"usage", json{{"wall_time_ms", 0},
                                         {"model_tokens", 0},
                                         {"monetary_microunits", 0},
                                         {"program_operations", 0},
                                         {"core_steps", 0},
                                         {"peak_concurrency", 0}}}};
        }
        return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            sequence, mv3::digest('2'), 1,
            JavaScriptCommand::checkpoint("replacement:checkpoint", handoff), mv3::digest('8'),
            std::move(result)});
    };

    // Build v2 history on db_path first.
    auto main1 = mv3::with_run_data(mv3::first_pub("mix-main", large_parent_budget(), 10),
                                    [](ProgramRunRecordData& d) { d.recorded_binding_set_fingerprint = mv3::digest('4'); });
    mv3::attach_initial_lineage(main1);
    const auto main_lease = mv3::lease_for(main1, mv3::digest('6'));

    const auto make_hook_triple = [](std::string_view run_id) {
        struct HookTriple {
            HookOutboxEntry pending;
            HookOutboxEntry dispatched;
            HookOutboxEntry succeeded;
        };
        auto pd  = make_hook_entry(kOwner, run_id, "1").data();
        pd.state = HookExecutionState::Pending;
        auto pending = HookOutboxEntry::create(std::move(pd));

        auto dd            = pending.data();
        dd.state           = HookExecutionState::Dispatched;
        dd.attempt_count   = 1;
        dd.fencing_token   = 1;
        dd.lease_expires_at = dd.deadline;
        auto dispatched    = HookOutboxEntry::create(std::move(dd));

        auto sd            = dispatched.data();
        sd.state           = HookExecutionState::Succeeded;
        sd.lease_expires_at = {};
        sd.receipt         = HookExecutionReceipt::create(
            {sd.invocation.id(), 1, HookExecutionState::Succeeded, {"eff", true, true, {}}, {}});
        auto succeeded     = HookOutboxEntry::create(std::move(sd));
        return HookTriple{std::move(pending), std::move(dispatched), std::move(succeeded)};
    };

    const auto ctx1 = make_context_pub("mix-main", 1);
    const auto [hook1_p, hook1_d, hook1_s] = make_hook_triple("mix-main");

    auto main2                = interrupted_effect_with_id(main1, "eff-v2-1", 20);
    main2.commands            = {mv3::command_for("mix-main", 1)};
    main2.context_publication = ctx1;
    main2.hook_outbox_entries = {hook1_p};
    mv3::attach_same_generation_lineage(main2, *main1.run_lineage);

    const auto kid_v2_closed =
        mv3::child_record("mix-kid-v2-closed", mv3::leaf_grant(), "mix-main", 1, ProgramChildState::Dispatched);
    const auto kid_v2_open =
        mv3::child_record("mix-kid-v2-open", mv3::leaf_grant(), "mix-main", 1, ProgramChildState::Dispatched);

    auto tk1 = mv3::first_pub("mix-tk", mv3::solo_budget(), 15);
    mv3::attach_initial_lineage(tk1);

    auto fork_src1 = mv3::first_pub("mix-fork-src", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(fork_src1);
    auto fork_src2 = mv3::interrupted_effect_pub(fork_src1, 15);
    mv3::attach_same_generation_lineage(fork_src2, *fork_src1.run_lineage);
    auto fork_child1 = mv3::first_pub("mix-fork-child", mv3::solo_budget(), 30);
    {
        auto       data    = mv3::copy_run_record_data(fork_child1.run_record);
        const auto pending = mv3::pending_effect();
        const auto applied = pending.submit(pending.call_id(), pending.effect_id(),
                                            json{{"result", "recorded"}}, 30);
        ASSERT_EQ(applied.disposition, ProgramPendingDisposition::Applied);
        data.pending_effect                 = applied.value;
        data.fork_source_run_id             = "mix-fork-src";
        data.fork_source_program_version_id = mv3::digest('1');
        data.fork_source_checkpoint_id      = "checkpoint-1";
        data.fork_receipt =
            ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                                         std::string(kOwner), "mix-fork-src", mv3::digest('1'), "checkpoint-1",
                                         mv3::digest('1'), ForkCompatibilityStatus::Compatible, {}})
                .with_initial_resume_binding(std::string("effect-call"), json{{"result", "recorded"}});
        fork_child1.run_record     = ProgramRunRecord::create(std::move(data));
        fork_child1.migration_plan = MigrationPlan::create(MigrationPlanData{
            mv3::digest('1'), mv3::digest('1'), std::string(kOwner),
            MigrationCompatibility::ForkCompatible, {}, {}, {}});
        mv3::attach_initial_lineage(fork_child1);
        RunBudget        rem       = fork_src2.run_lineage->remaining_budget();
        const RunBudget& allocated = fork_child1.journal_record.remaining_budget;
        rem.wall_time_ms -= allocated.wall_time_ms;
        rem.model_tokens -= allocated.model_tokens;
        rem.monetary_microunits -= allocated.monetary_microunits;
        rem.max_program_operations -= allocated.max_program_operations;
        rem.max_core_steps -= allocated.max_core_steps;
        rem.max_dynamic_compiles -= allocated.max_dynamic_compiles;
        rem.max_child_depth -= allocated.max_child_depth;
        rem.max_total_children -= allocated.max_total_children;
        const auto& src_lin             = *fork_src2.run_lineage;
        fork_child1.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
            src_lin.owner_scope(), src_lin.lineage_id(), src_lin.root_run_id(), src_lin.active_generation(),
            src_lin.active_generation_id(), src_lin.active_run_record_id(), src_lin.active_journal_head(), rem,
            src_lin.inflight_reservation(), src_lin.id(), src_lin.created_at_ms(),
            fork_child1.run_record.updated_at_ms(), src_lin.committed_descendant_budget()});
    }

    auto gen1_p1 = mv3::first_pub("mix-gen-1", mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(gen1_p1);

    const RegistrySnapshot synth_registry = RegistrySnapshotBuilder{}.build();
    AdmissionProfileBuilder synth_adm_builder;
    synth_adm_builder.id("adm-mix-synth")
        .semantic_version("1.0.0")
        .registry(synth_registry)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(1)
        .allow_source_kind(SourceKind::JavaScript)
        .allow_effect_mode(EffectMode::Brokered);
    const AdmissionProfile synth_adm = std::move(synth_adm_builder).build();
    PolicySnapshotBuilder  synth_pol_builder;
    synth_pol_builder.id("pol-mix-synth")
        .semantic_version("1.0.0")
        .owner_scope(std::string(kOwner))
        .admission_profile(synth_adm)
        .budget_ceiling(BudgetLimits{100000, 1000, 1000, 4, 100, 100, 4, 3, 8});
    const PolicySnapshot synth_pol = std::move(synth_pol_builder).build();
    const ProgramVersion synth_version(ProgramVersionData(
        mv3::digest('b'), synth_adm, synth_pol, {}, std::string(kOwner),
        CoreMaterializationReceipt{"compiler:test", synth_registry.fingerprint(), {CorePlanIdentity{"main", mv3::digest('4')}}}));
    const auto synth_js = ProgramSource::from_javascript("child.js", "export function* main() {}");

    const auto synth_j1 = ProgramJournalRecord::create(
        {{}, "mix-synth", synth_version.id(), synth_version.bundle_id(), 1,
         {"root", ContinuationState::Running, 1}, large_parent_budget(), {}, std::nullopt, 12});
    auto synth_seed = mv3::with_run_data(mv3::first_pub("mix-synth", large_parent_budget(), 12), [&](ProgramRunRecordData& d) {
        d.program_version_id            = synth_version.id();
        d.bundle_id                     = synth_version.bundle_id();
        d.invocation.program_version_id = synth_version.id();
        d.journal_head                  = synth_j1.id;
    });
    synth_seed.journal_record = synth_j1;
    {
        ProgramEvent synth_ev1;
        synth_ev1.sequence           = 1;
        synth_ev1.timestamp_ms       = 12;
        synth_ev1.run_id             = "mix-synth";
        synth_ev1.program_version_id = synth_version.id();
        synth_ev1.bundle_id          = synth_version.bundle_id();
        synth_ev1.operation_id       = "root";
        synth_ev1.core_generation_id = mv3::digest('4');
        synth_ev1.core_run_id        = program_root_core_thread_id("mix-synth", mv3::digest('4'));
        synth_ev1.trace_id           = "trace-mix-synth";
        synth_ev1.kind               = ProgramEventKind::Started;
        synth_ev1.payload            = ProgramStartedEvent{large_parent_budget()};
        synth_ev1.attempt            = 1;
        synth_seed.events            = {ProgramEvent::create(std::move(synth_ev1))};
    }
    mv3::attach_initial_lineage(synth_seed);

    const auto& capsule  = record_v3_cases::graph_migration_capsule();
    auto        cap_seed = first_pub_for_owner(capsule.owner_scope(), capsule.source_run_id(), mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(cap_seed);

    {
        SQLiteProgramTransitionStore v2_store(db_path.string(), v2_store_options());
        ASSERT_EQ(v2_store.compare_publish_execution_sync(kOwner, {}, 1, main1, std::nullopt, main_lease),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.insert_child_relation_sync(kOwner, "mix-main", 1, kid_v2_closed).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v2_store.update_child_relation_sync(
                      kOwner, "mix-main", 1, std::nullopt,
                      make_cancelled_child("mix-kid-v2-closed", mv3::leaf_grant(), "mix-main", 1))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v2_store.insert_child_relation_sync(kOwner, "mix-main", 1, kid_v2_open).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v2_store.compare_publish_execution_sync(kOwner, main1.journal_record.id, 1, main2, main_lease, std::nullopt),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, tk1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, fork_src1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, fork_src1.journal_record.id, 1, fork_src2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, fork_child1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, gen1_p1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, synth_seed), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(capsule.owner_scope(), {}, 1, cap_seed),
                  ProgramTransitionPublishResult::Published);
        exec_sql_insert_v2_capsule(SqliteStoreShadowAccess::database_handle(v2_store), capsule);
    }

    // Reopen under write_format = 3 and seed streams.
    const auto  ctx2 = make_context_pub("mix-main", 2, ctx1.epoch.id());
    auto        main5 = main2;
    std::string main5_head;
    std::string expected_synth_id;
    {
        SQLiteProgramTransitionStore store(db_path.string(), v3_store_options());

        // Seed mix-main without command first -> load_command_publication_head_sync still falls back to v2 command (seq 1).
        auto main3 = mv3::with_run_data(resume_after_effect(main2, 30), [](ProgramRunRecordData& d) {
            d.event_sequence = 3;
        });
        main3.events = {mv3::make_event("mix-main", 3, ProgramEventKind::Started,
                                        ProgramStartedEvent{large_parent_budget()}, 30, 2)};
        mv3::attach_same_generation_lineage(main3, *main2.run_lineage);
        const auto main_lease2 = mv3::lease_for(main3, mv3::digest('6'));
        ASSERT_EQ(store.compare_publish_execution_sync(kOwner, main2.journal_record.id, 1, main3, std::nullopt,
                                                       main_lease2),
                  ProgramTransitionPublishResult::Published);
        const auto v2_cmd_head = store.load_command_publication_head_sync(kOwner, "mix-main");
        ASSERT_TRUE(v2_cmd_head.has_value());
        EXPECT_EQ(v2_cmd_head->run_record.id(), main3.run_record.id());
        EXPECT_EQ(v2_cmd_head->journal_record.id, main3.journal_record.id);
        ASSERT_TRUE(v2_cmd_head->latest_command.has_value());
        EXPECT_EQ(v2_cmd_head->latest_command->sequence(), 1U);

        // Next v3 pub adds command 2, effect 2, context 2, hook Dispatched, releasing lease, event 4.
        auto main4                = interrupted_effect_with_id(main3, "eff-v3-2", 35);
        main4.commands            = {mv3::await_for(2)};
        main4.context_publication = ctx2;
        main4.hook_outbox_entries = {hook1_d};
        mv3::attach_same_generation_lineage(main4, *main3.run_lineage);
        ASSERT_EQ(store.compare_publish_execution_sync(kOwner, main3.journal_record.id, 1, main4, main_lease2,
                                                       std::nullopt),
                  ProgramTransitionPublishResult::Published);

        const auto v3_cmd_head = store.load_command_publication_head_sync(kOwner, "mix-main");
        ASSERT_TRUE(v3_cmd_head.has_value());
        EXPECT_EQ(v3_cmd_head->journal_record.id, main4.journal_record.id);
        ASSERT_TRUE(v3_cmd_head->latest_command.has_value());
        EXPECT_EQ(v3_cmd_head->latest_command->sequence(), 2U);

        // Next v3 pub resumes Running and closes hook to Succeeded without adding events.
        main5                     = resume_after_effect(main4, 40);
        main5.hook_outbox_entries = {hook1_s};
        mv3::attach_same_generation_lineage(main5, *main4.run_lineage);
        ASSERT_EQ(store.compare_publish_sync(kOwner, main4.journal_record.id, 1, main5),
                  ProgramTransitionPublishResult::Published);
        main5_head = main5.journal_record.id;

        // Seed mix-synth with a valid synthesis record.
        RunBudget after_budget = large_parent_budget();
        after_budget.max_dynamic_compiles -= 1;
        const auto synth_j2 = ProgramJournalRecord::create(
            {synth_seed.journal_record.id, "mix-synth", synth_version.id(), synth_version.bundle_id(), 2,
             {"root", ContinuationState::Running, 1}, after_budget, {}, std::nullopt, 22});
        auto synth2_data             = mv3::copy_run_record_data(synth_seed.run_record);
        synth2_data.remaining_budget = after_budget;
        synth2_data.journal_head     = synth_j2.id;
        synth2_data.updated_at_ms    = 22;
        ProgramTransitionPublication synth2{ProgramRunRecord::create(std::move(synth2_data)), synth_j2, {}, {}};
        mv3::attach_same_generation_lineage(synth2, *synth_seed.run_lineage);
        const auto proposal = ProgramSynthesisProposal::create(
            {std::string(kOwner), synth_seed.run_lineage->lineage_id(), "mix-synth", std::nullopt, synth_js, {}, {},
             mv3::child_grant(), 22});
        const auto grant = ProgramChildSynthesisGrant::create(
            {std::string(kOwner), "mix-synth", synth_version.id(), synth_version.policy_snapshot().fingerprint(),
             synth_seed.run_lineage->lineage_id(), synth_seed.run_lineage->id(), mv3::digest('a'),
             program_synthesis_source_identity(synth_js), mv3::digest('b'), mv3::digest('c'), {}, {},
             mv3::child_grant(), ExecutionGuarantee::Strict});
        const auto reservation = ProgramSynthesisReservation::create(
            {proposal.id(), synth_seed.run_lineage->lineage_id(), synth_seed.run_lineage->id(), synth2.run_lineage->id(),
             large_parent_budget(), after_budget});
        const auto synth_rec = ProgramChildSynthesisRecord::create(
            {proposal, grant,
             {synth_version, synth_seed.run_record, *synth_seed.run_lineage, *synth_seed.run_generation, RunBudget{}},
             reservation, "child_0", 1, "", ProgramChildSynthesisState::Reserved, json::object(), ""});
        expected_synth_id           = synth_rec.id();
        synth2.child_synthesis_records = {synth_rec};
        ASSERT_EQ(store.compare_publish_sync(kOwner, synth_seed.journal_record.id, 1, synth2),
                  ProgramTransitionPublishResult::Published);

        // Seed capsule-run under owner-golden so graph_migration_capsule reads from seeded v2 fallback.
        auto cap2 = mv3::next_pub(cap_seed, 25);
        mv3::attach_same_generation_lineage(cap2, *cap_seed.run_lineage);
        ASSERT_EQ(store.compare_publish_sync(capsule.owner_scope(), cap_seed.journal_record.id, 1, cap2),
                  ProgramTransitionPublishResult::Published);

        // Seed mix-fork-child so migration_plan reads back from v2 fallback across seeding.
        auto fork_child2 = mv3::next_pub(fork_child1, 35);
        mv3::attach_same_generation_lineage(fork_child2, *fork_child1.run_lineage);
        ASSERT_EQ(store.compare_publish_sync(kOwner, fork_child1.journal_record.id, 1, fork_child2),
                  ProgramTransitionPublishResult::Published);

        // Seed relation for mix-main: insert mix-kid-v3 and close mix-kid-v2-open across the seam.
        ASSERT_EQ(store.insert_child_relation_sync(
                      kOwner, "mix-main", 1,
                      mv3::child_record("mix-kid-v3", mv3::leaf_grant(), "mix-main", 1, ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(store.update_child_relation_sync(
                      kOwner, "mix-main", 1, std::nullopt,
                      make_cancelled_child("mix-kid-v2-open", mv3::leaf_grant(), "mix-main", 1))
                      .status,
                  ProgramChildRelationStatus::Applied);

        // Seed mix-gen-1 and advance to a replacement successor generation (gen 1 v2 -> gen 2 v3).
        const json handoff{{"step", 1}};
        auto       gen1_p2 = mv3::next_pub(gen1_p1, 20);
        gen1_p2.commands   = {checkpoint_entry(1, false, handoff)};
        mv3::attach_same_generation_lineage(gen1_p2, *gen1_p1.run_lineage);
        ASSERT_EQ(store.compare_publish_sync(kOwner, gen1_p1.journal_record.id, 1, gen1_p2),
                  ProgramTransitionPublishResult::Published);

        const auto ckpt_done = checkpoint_entry(2, true, handoff);
        auto       gen1_p3   = mv3::next_pub(gen1_p2, 25);
        gen1_p3.commands     = {ckpt_done};
        mv3::attach_same_generation_lineage(gen1_p3, *gen1_p2.run_lineage);
        ASSERT_EQ(store.compare_publish_sync(kOwner, gen1_p2.journal_record.id, 1, gen1_p3),
                  ProgramTransitionPublishResult::Published);

        const auto gen2_budget =
            program_replacement_remaining_budget(gen1_p3.run_record, *gen1_p3.run_lineage, 30);
        auto gen2_pub = mv3::with_run_data(mv3::first_pub("mix-gen-2", gen2_budget, 30), [&](ProgramRunRecordData& d) {
            d.invocation.input = json{{"handoff", handoff}, {"previous_run_id", "mix-gen-1"}};
        });
        {
            const auto& prev_lin  = *gen1_p3.run_lineage;
            const auto& prev_gen  = *gen1_p1.run_generation;
            const auto& src_run   = gen1_p3.run_record;
            const auto& tgt_run   = gen2_pub.run_record;
            const auto  next_gen  = prev_lin.active_generation() + 1;
            ProgramReplacementReceipt rep(ProgramReplacementReceiptData{
                src_run.owner_scope(), prev_lin.lineage_id(), prev_gen.generation(), prev_gen.id(),
                prev_lin.id(), src_run.run_id(), src_run.id(), src_run.journal_head(),
                src_run.program_version_id(), src_run.bundle_id(), ckpt_done.coordinate_id(), ckpt_done.id(),
                program_replacement_handoff_identity(handoff), next_gen, tgt_run.run_id(),
                tgt_run.program_version_id(), tgt_run.bundle_id(),
                program_replacement_input_identity(tgt_run.invocation().input),
                tgt_run.invocation().canonical_identity(), tgt_run.binding_fingerprint(), tgt_run.id(),
                gen2_pub.journal_record.id});
            auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
                tgt_run.owner_scope(), prev_lin.lineage_id(), next_gen, tgt_run.run_id(),
                tgt_run.program_version_id(), tgt_run.bundle_id(), tgt_run.id(), gen2_pub.journal_record.id,
                prev_gen.id(), tgt_run.created_at_ms(), tgt_run.child_depth(), std::move(rep)});
            gen2_pub.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
                prev_lin.owner_scope(), prev_lin.lineage_id(), prev_lin.root_run_id(), generation.generation(),
                generation.id(), tgt_run.id(), gen2_pub.journal_record.id, gen2_pub.journal_record.remaining_budget,
                gen2_pub.journal_record.inflight_reservation, prev_lin.id(), prev_lin.created_at_ms(),
                tgt_run.updated_at_ms(), prev_lin.committed_descendant_budget()});
            gen2_pub.run_generation = std::move(generation);
        }
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, gen2_pub), ProgramTransitionPublishResult::Published);

        // Post-0-event takeover on mix-tk.
        ASSERT_EQ(store.compare_publish_takeover_sync(kOwner, "mix-tk", tk1.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);

        // Verify all public reads across the seam.
        EXPECT_EQ(store.load_events_sync(kOwner, "mix-main", 0).size(), 4U);
        EXPECT_EQ(store.load_events_sync(kOwner, "mix-main", 1).size(), 3U);
        EXPECT_EQ(store.load_events_sync(kOwner, "mix-main", 2).size(), 2U);
        EXPECT_EQ(store.load_events_sync(kOwner, "mix-main", 3).size(), 1U);
        EXPECT_TRUE(store.load_events_sync(kOwner, "mix-main", 4).empty());
        EXPECT_EQ(store.load_events_sync(kOwner, "mix-tk", 0).size(), 1U);  // 0-event takeover head

        EXPECT_EQ(store.load_effects_sync(kOwner, "mix-main", 0).size(), 2U);
        EXPECT_EQ(store.load_effects_sync(kOwner, "mix-main", 1).size(), 1U);
        EXPECT_TRUE(store.load_effects_sync(kOwner, "mix-main", 2).empty());

        EXPECT_EQ(store.load_javascript_commands_sync(kOwner, "mix-main", 0).size(), 2U);
        EXPECT_EQ(store.load_javascript_commands_sync(kOwner, "mix-main", 1).size(), 1U);
        EXPECT_TRUE(store.load_javascript_commands_sync(kOwner, "mix-main", 2).empty());

        EXPECT_EQ(store.load_context_publications_sync(kOwner, "mix-main", 0).size(), 2U);
        EXPECT_EQ(store.load_context_publications_sync(kOwner, "mix-main", 1).size(), 1U);
        const auto hooks = store.load_hook_outbox_entries_sync(kOwner, "mix-main");
        ASSERT_EQ(hooks.size(), 1U);
        EXPECT_EQ(hooks[0].id(), hook1_s.id());
        const auto synths = store.load_child_syntheses_sync(kOwner, "mix-synth");
        ASSERT_EQ(synths.size(), 1U);
        EXPECT_EQ(synths[0].id(), expected_synth_id);
        EXPECT_TRUE(store.load_migration_plan_sync(kOwner, "mix-fork-child").has_value());
        ASSERT_TRUE(store.load_run_lineage_sync(kOwner, "mix-gen-1").has_value());
        EXPECT_EQ(store.load_run_lineage_sync(kOwner, "mix-gen-1")->id(), gen2_pub.run_lineage->id());
        const std::string gen_lin_id = gen1_p1.run_lineage->lineage_id();
        EXPECT_TRUE(store.load_generation_sync(kOwner, gen_lin_id, 1).has_value());
        EXPECT_TRUE(store.load_generation_sync(kOwner, gen_lin_id, 2).has_value());
        ASSERT_TRUE(store.load_generation_initial_publication_sync(kOwner, gen_lin_id, 1).has_value());
        EXPECT_EQ(store.load_generation_initial_publication_sync(kOwner, gen_lin_id, 1)->run_record.id(),
                  gen1_p1.run_record.id());
        ASSERT_TRUE(store.load_generation_initial_publication_sync(kOwner, gen_lin_id, 2).has_value());
        EXPECT_EQ(store.load_generation_initial_publication_sync(kOwner, gen_lin_id, 2)->run_record.id(),
                  gen2_pub.run_record.id());
        EXPECT_TRUE(store.load_graph_migration_capsule_sync(capsule.owner_scope(), capsule.source_run_id(),
                                                            capsule.source_lineage_head_id())
                        .has_value());
        EXPECT_EQ(store.load_child_relations_sync(kOwner, "mix-main", false).size(), 3U);
        EXPECT_EQ(store.load_child_relations_sync(kOwner, "mix-main", true).size(), 1U);

        // TransitionReads parity checks across the seam.
        const auto reads        = SqliteStoreShadowAccess::make_transition_reads(store, kOwner);
        const auto reads_golden = SqliteStoreShadowAccess::make_transition_reads(store, capsule.owner_scope());
        EXPECT_EQ(reads->command_log("mix-main").get().size(), 2U);
        EXPECT_EQ(reads->context_history("mix-main").get().size(), 2U);
        EXPECT_EQ(reads->hook_heads("mix-main", main5.run_record).get().size(), 1U);
        ASSERT_EQ(reads->synthesis_heads("mix-synth").get().size(), 1U);
        EXPECT_TRUE(reads->generation(gen_lin_id, 1).has_value());
        EXPECT_TRUE(reads->generation(gen_lin_id, 2).has_value());
        EXPECT_TRUE(reads_golden->graph_migration_capsule(capsule.source_run_id(), capsule.source_lineage_head_id())
                        .has_value());

        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "mix-main"));
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "mix-tk"));
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "mix-fork-src"));
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "mix-fork-child"));
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "mix-gen-1"));
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "mix-gen-2"));
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "mix-synth"));
        EXPECT_NO_THROW(store.verify_stored_history_sync(capsule.owner_scope(), capsule.source_run_id()));
    }

    // Reopen seeded DB under write_format = 2: reads work; writes targeting seeded streams refuse cleanly.
    {
        SQLiteProgramTransitionStore v2_read(db_path.string(), v2_store_options());
        EXPECT_EQ(v2_read.load_events_sync(kOwner, "mix-main", 0).size(), 4U);
        EXPECT_NO_THROW(v2_read.verify_stored_history_sync(kOwner, "mix-main"));

        const auto next_disallowed = mv3::next_pub(main5, 60);
        EXPECT_THROW(
            try {
                (void)v2_read.compare_publish_sync(kOwner, main5_head, 1, next_disallowed);
            } catch (const SqliteV3Error& e) {
                EXPECT_EQ(e.reason(), SqliteV3ErrorReason::V3StreamUnderWriteFormat2);
                throw;
            },
            SqliteV3Error);
        EXPECT_THROW(
            try {
                (void)v2_read.compare_publish_takeover_sync(kOwner, "mix-main", main5_head, 1);
            } catch (const SqliteV3Error& e) {
                EXPECT_EQ(e.reason(), SqliteV3ErrorReason::V3StreamUnderWriteFormat2);
                throw;
            },
            SqliteV3Error);
        EXPECT_THROW(
            try {
                (void)v2_read.insert_child_relation_sync(
                    kOwner, "mix-main", 1,
                    mv3::child_record("mix-kid-v2-after", mv3::leaf_grant(), "mix-main", 1, ProgramChildState::Dispatched));
            } catch (const SqliteV3Error& e) {
                EXPECT_EQ(e.reason(), SqliteV3ErrorReason::V3StreamUnderWriteFormat2);
                throw;
            },
            SqliteV3Error);
    }

    // Seam corruption 1: deleting v2 head rows beneath V3Seeded refs throws DualStreamLayout.
    for (const char* kind : {"run", "lineage", "relation"}) {
        const fs::path cpy = dir.path / (std::string("corrupt-missing-v2-") + kind + ".db");
        fs::copy_file(db_path, cpy, fs::copy_options::overwrite_existing);
        {
            SQLiteProgramTransitionStore st(cpy.string(), v3_store_options());
            sqlite3*                     db = SqliteStoreShadowAccess::database_handle(st);
            if (std::string_view(kind) == "run") {
                exec_sql(db, "DELETE FROM program_transition_run_heads_v2 WHERE run_id = 'mix-main';");
                expect_dual_stream_throw([&] { return st.load_sync(kOwner, "mix-main"); }, "mix-main", "missing v2 run");
            } else if (std::string_view(kind) == "lineage") {
                exec_sql(db,
                         "DELETE FROM program_run_lineage_heads_v1 WHERE owner_scope = 'owner-a';");
                expect_dual_stream_throw([&] { return st.load_lineage_sync(kOwner, main1.run_lineage->lineage_id()); },
                                         main1.run_lineage->lineage_id(), "missing v2 lineage");
            } else {
                exec_sql(db, "DELETE FROM program_child_relation_heads_v1 WHERE parent_run_id = 'mix-main';");
                expect_dual_stream_throw([&] { return st.load_child_relation_head_sync(kOwner, "mix-main"); },
                                         "mix-main", "missing v2 relation head");
                expect_dual_stream_throw([&] { return st.load_child_relations_sync(kOwner, "mix-main", false); },
                                         "mix-main", "missing v2 relations(all)");
                expect_dual_stream_throw([&] { return st.load_child_relations_sync(kOwner, "mix-main", true); },
                                         "mix-main", "missing v2 relations(open)");
            }
        }
    }

    // EmptyV2Cache fast path must still detect missing v2 relation head beneath V3Seeded ref.
    {
        const fs::path ev2_db = dir.path / "corrupt-empty-v2-cache.db";
        fs::copy_file(db_path, ev2_db, fs::copy_options::overwrite_existing);
        {
            SQLiteProgramTransitionStore st(ev2_db.string(), v3_store_options());
            sqlite3*                     db = SqliteStoreShadowAccess::database_handle(st);
            exec_sql(db, "DELETE FROM program_child_relation_heads_v1;");
            exec_sql(db, "DELETE FROM program_run_lineage_heads_v1;");
            exec_sql(db, "DELETE FROM program_transition_run_heads_v2;");
        }
        SQLiteProgramTransitionStore fresh(ev2_db.string(), v3_store_options());
        expect_dual_stream_throw([&] { return fresh.load_child_relations_sync(kOwner, "mix-main", false); },
                                 "mix-main", "empty-v2-cache missing v2 relation head");
    }

    // Seam corruption 2: invalid hook transition across the v2->v3 seam caught by verify_stored_history_sync & SqliteMixedReads.
    {
        const fs::path hook_db = dir.path / "corrupt-hook-seam.db";
        const auto [hp_p, hp_d, hp_s] = make_hook_triple("hook-seam");
        auto hp1                      = mv3::first_pub("hook-seam", large_parent_budget(), 10);
        hp1.hook_outbox_entries       = {hp_p};
        {
            SQLiteProgramTransitionStore v2_st(hook_db.string(), v2_store_options());
            ASSERT_EQ(v2_st.compare_publish_sync(kOwner, {}, 1, hp1), ProgramTransitionPublishResult::Published);
        }
        auto hp2                = mv3::next_pub(hp1, 20);
        hp2.hook_outbox_entries = {hp_d};
        {
            SQLiteProgramTransitionStore v3_st(hook_db.string(), v3_store_options());
            ASSERT_EQ(v3_st.compare_publish_sync(kOwner, hp1.journal_record.id, 1, hp2),
                      ProgramTransitionPublishResult::Published);
            // Overwrite v2 hook entry row to terminal Succeeded while v3 holds Dispatched (invalid transition across seam).
            sqlite3* db = SqliteStoreShadowAccess::database_handle(v3_st);
            exec_sql_with_blob(db,
                               "UPDATE program_transition_hook_outbox_log_v1 SET canonical_bytes = ?1 WHERE run_id = 'hook-seam';",
                               hp_s.serialize_canonical());
            EXPECT_THROW(v3_st.verify_stored_history_sync(kOwner, "hook-seam"), std::invalid_argument);
            const auto reads = SqliteStoreShadowAccess::make_transition_reads(v3_st, kOwner);
            EXPECT_THROW((void)reads->hook_heads("hook-seam", hp2.run_record), std::invalid_argument);
        }
    }

    // Seam corruption 3: count mismatch in v2 run_record beneath V3Seeded ref fails verify_stored_history_sync.
    {
        const fs::path count_db = dir.path / "corrupt-count-seam.db";
        fs::copy_file(db_path, count_db, fs::copy_options::overwrite_existing);
        SQLiteProgramTransitionStore st(count_db.string(), v3_store_options());
        sqlite3*                     db = SqliteStoreShadowAccess::database_handle(st);
        auto bad_v2_run = mv3::with_run_data(main2, [](ProgramRunRecordData& d) { d.event_sequence = 99; }).run_record;
        exec_sql_with_blob(db,
                           "UPDATE program_transition_run_heads_v2 SET run_record_bytes = ?1 WHERE run_id = 'mix-main';",
                           bad_v2_run.serialize_canonical());
        EXPECT_THROW(st.verify_stored_history_sync(kOwner, "mix-main"), mv3::HistoryCorrupt);
    }

    // Seam corruption 4: seeded relation row whose v3 row_version does not exceed legacy v2 row_version fails loudly.
    {
        const fs::path rel_ver_db = dir.path / "corrupt-rel-row-version.db";
        fs::copy_file(db_path, rel_ver_db, fs::copy_options::overwrite_existing);
        SQLiteProgramTransitionStore st(rel_ver_db.string(), v3_store_options());
        sqlite3*                     db = SqliteStoreShadowAccess::database_handle(st);
        const std::uint64_t          ord = static_cast<std::uint64_t>(
            query_i64(db,
                      "SELECT ordinal FROM program_child_relations_v1 "
                      "WHERE owner_scope = 'owner-a' AND parent_run_id = 'mix-main' "
                      "AND child_run_id = 'mix-kid-v2-open';"));
        const auto bad_v2_kid = ProgramChildRelation::create(
            {std::string(kOwner), "mix-main", ord,
             make_cancelled_child("mix-kid-v2-open", mv3::leaf_grant(), "mix-main", 1), 2});
        exec_sql_with_blob(
            db,
            "UPDATE program_child_relations_v1 SET row_bytes = ?1 "
            "WHERE owner_scope = 'owner-a' AND parent_run_id = 'mix-main' AND child_run_id = 'mix-kid-v2-open';",
            bad_v2_kid.serialize_canonical());
        EXPECT_THROW((void)st.load_child_relations_sync(kOwner, "mix-main", false), std::invalid_argument);
    }
}

}  // namespace
}  // namespace neograph::program::detail::sqlite_v3

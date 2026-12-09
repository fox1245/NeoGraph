#include "fixtures/memory_v3_reads_fixtures.h"
#include "fixtures/sqlite_v3_reads_helper.h"

#include "program_expansion_fixture.h"
#include <neograph/program/runtime.h>

#include "fixtures/unique_temp_dir.h"

#include "memory_transition_store_shadow.h"
#include "record_v3_error.h"
#include "record_v3_segment.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_mixed_reads.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_store_shadow.h"
#include "sqlite_v3_writer.h"
#include "transition_validator.h"

#include <neograph/program/sqlite_transition_store.h>
#include <neograph/program/transition_store.h>

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3 {
namespace {

namespace mv3 = neograph::program::detail::memory_v3;
namespace tr  = neograph::program::detail::transition;

constexpr std::string_view kOwner = "owner-a";

struct ShadowHookGuard {
    std::string db_path;
    explicit ShadowHookGuard(std::string path) : db_path(std::move(path)) {}
    ~ShadowHookGuard() {
        SqliteStoreShadowAccess::clear_open_hooks(db_path);
    }
    ShadowHookGuard(const ShadowHookGuard&)            = delete;
    ShadowHookGuard& operator=(const ShadowHookGuard&) = delete;
};

std::int64_t query_i64(sqlite3* db, const std::string& sql) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("expected SQLite row for query: " + sql);
    }
    const std::int64_t val = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return val;
}

void exec_sql(sqlite3* db, const std::string& sql) {
    char* error = nullptr;
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
        const std::string message = error ? error : sqlite3_errmsg(db);
        sqlite3_free(error);
        throw std::runtime_error(message);
    }
}

std::string digest_all_tables(sqlite3* db);

void shift_plan_segments_and_edges(mv3::WritePlan&                      plan,
                                   std::uint64_t                        new_sequence,
                                   std::optional<record_v3::StreamKind> only_kind = std::nullopt) {
    std::vector<std::pair<record_v3::SegmentKey, std::uint64_t>> shifts;
    for (auto& seg : plan.segments) {
        if (!only_kind || seg.key.kind == *only_kind) {
            shifts.emplace_back(seg.key, new_sequence);
            seg.key.sequence = new_sequence;
        }
        for (auto& peer : seg.columns.peers) {
            if (!only_kind || peer.kind == *only_kind) {
                peer.sequence = new_sequence;
            }
        }
    }
    const auto shifted_seq = [&](const record_v3::SegmentKey& key) -> std::optional<std::uint64_t> {
        for (const auto& [old_key, to_seq] : shifts) {
            if (old_key == key) {
                return to_seq;
            }
        }
        return std::nullopt;
    };
    for (auto& edge : plan.edges) {
        if (const auto to_seq = shifted_seq(edge.src)) {
            edge.src.sequence = *to_seq;
        }
        if (edge.kind == mv3::EdgeKind::TransactionPeer) {
            if (const auto to_seq = shifted_seq(edge.dst)) {
                edge.dst.sequence = *to_seq;
            }
        }
    }
}

SQLiteProgramTransitionStore::Options v3_options() {
    SQLiteProgramTransitionStore::Options options;
    options.write_format = 3;
    return options;
}

void attach_initial_lineage_with_depth(ProgramTransitionPublication& publication) {
    const auto& run        = publication.run_record;
    const auto  lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms(), run.child_depth()});
    auto lineage = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(), run.journal_head(),
        publication.journal_record.remaining_budget, publication.journal_record.inflight_reservation, std::nullopt,
        run.created_at_ms(), run.updated_at_ms()});
    publication.run_generation = std::move(generation);
    publication.run_lineage    = std::move(lineage);
}

template <typename Fn>
void expect_sqlite_v3_error(std::string_view label, SqliteV3ErrorReason expected_reason, Fn&& fn) {
    bool caught = false;
    try {
        fn();
        ADD_FAILURE() << label << ": expected SqliteV3Error(" << to_string(expected_reason) << "), succeeded";
    } catch (const SqliteV3Error& err) {
        caught = true;
        EXPECT_EQ(err.reason(), expected_reason) << label << ": " << err.what();
    } catch (const std::exception& err) {
        ADD_FAILURE() << label << ": expected SqliteV3Error(" << to_string(expected_reason)
                      << "), caught: " << err.what();
    }
    EXPECT_TRUE(caught) << label;
}

template <typename Fn>
void expect_sqlite_stage_refused(std::string_view label, mv3::VerdictKind expected_kind, Fn&& fn) {
    bool caught = false;
    try {
        fn();
        ADD_FAILURE() << label << ": expected SqliteStageRefused, succeeded";
    } catch (const SqliteStageRefused& err) {
        caught = true;
        EXPECT_EQ(err.reason(), SqliteV3ErrorReason::StageRefused) << label;
        EXPECT_EQ(err.verdict().kind, expected_kind) << label << ": " << err.verdict().detail;
        EXPECT_FALSE(err.verdict().detail.empty()) << label;
    } catch (const std::exception& err) {
        ADD_FAILURE() << label << ": expected SqliteStageRefused, caught: " << err.what();
    }
    EXPECT_TRUE(caught) << label;
}

TEST(SqliteV3WriterTest, Format3WritesPopulateV3TablesKeepV2EmptyAndRaiseStoreHeader) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("store.db");
    ShadowHookGuard                            guard(db_path);

    // Seed an explicit format-2 header so the first format-3 publish proves the 2 -> 3 raise.
    {
        SQLiteProgramTransitionStore::Options v2_opts;
        v2_opts.write_format = 2;
        SQLiteProgramTransitionStore init_v2(db_path, v2_opts);
    }

    SQLiteProgramTransitionStore store(db_path, v3_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);
    ASSERT_NE(db, nullptr);
    EXPECT_EQ(query_i64(db, "SELECT write_format FROM store_header WHERE id = 1"), 2);

    auto parent = mv3::first_pub("parent", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(parent);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);

    EXPECT_EQ(query_i64(db, "SELECT write_format FROM store_header WHERE id = 1"), 3);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run"), 1);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_ref"), 1);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), 1);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM lineage"), 1);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM lineage_ref"), 1);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM lineage_segment"), 1);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM generation_index"), 1);

    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM program_transition_run_heads_v2"), 0);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM program_run_lineage_heads_v1"), 0);

    const auto inserted = store.insert_child_relation_sync(
        kOwner, "parent", 1, mv3::child_record("child-1", mv3::leaf_grant(), "parent", 1, ProgramChildState::Publishing));
    ASSERT_EQ(inserted.status, ProgramChildRelationStatus::Applied);
    ASSERT_TRUE(inserted.relation.has_value());
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM relation_ref"), 1);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM relation_segment"), 1);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM child_index"), 1);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM program_child_relation_heads_v1"), 0);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM program_child_relations_v1"), 0);

    auto next_child  = inserted.relation->child();
    next_child.state = ProgramChildState::Dispatched;
    const auto updated =
        store.update_child_relation_sync(kOwner, "parent", 1, inserted.relation->row_version(), next_child);
    ASSERT_EQ(updated.status, ProgramChildRelationStatus::Applied);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM relation_segment"), 2);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM child_index"), 2);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(DISTINCT child_run_ordinal) FROM child_index"), 1);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM program_child_relation_heads_v1"), 0);

    ASSERT_EQ(store.compare_publish_takeover_sync(kOwner, "parent", parent.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(query_i64(db, "SELECT fence FROM run_ref"), 2);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), 2);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM lineage_segment"), 2);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM program_transition_run_heads_v2"), 0);

    // A write-format 2 connection still reads v3 streams and refuses writing to one.
    SQLiteProgramTransitionStore::Options v2_opts;
    v2_opts.write_format = 2;
    SQLiteProgramTransitionStore v2_store(db_path, v2_opts);
    const auto                   loaded_parent = v2_store.load_sync(kOwner, "parent");
    ASSERT_TRUE(loaded_parent.has_value());
    EXPECT_EQ(loaded_parent->continuation().fence, 2U);

    const auto latest_parent = store.latest_sync(kOwner, "parent");
    ASSERT_TRUE(latest_parent.has_value());
    const ProgramTransitionPublication taken{*loaded_parent, *latest_parent, {}, {}};
    const auto                         blocked = mv3::next_pub(taken, 30);
    try {
        (void)v2_store.compare_publish_sync(kOwner, loaded_parent->journal_head(), 2, blocked);
        FAIL() << "expected SqliteV3Error when write_format = 2 targets a v3 stream";
    } catch (const SqliteV3Error& err) {
        EXPECT_EQ(err.reason(), SqliteV3ErrorReason::V3StreamUnderWriteFormat2);
    }

    // Fresh stores constructed with default Options{} initialize store_header at write_format = 3 and write v3.
    const std::string            fresh_path = dir.file("fresh-default.db");
    SQLiteProgramTransitionStore fresh_store(fresh_path);
    sqlite3*                     fresh_db = SqliteStoreShadowAccess::database_handle(fresh_store);
    ASSERT_NE(fresh_db, nullptr);
    EXPECT_EQ(query_i64(fresh_db, "SELECT write_format FROM store_header WHERE id = 1"), 3);
    auto fresh_pub = mv3::first_pub("fresh-parent", mv3::parent_budget(), 40);
    mv3::attach_initial_lineage(fresh_pub);
    ASSERT_EQ(fresh_store.compare_publish_sync(kOwner, {}, 1, fresh_pub), ProgramTransitionPublishResult::Published);
    EXPECT_EQ(query_i64(fresh_db, "SELECT COUNT(*) FROM run"), 1);
    EXPECT_EQ(query_i64(fresh_db, "SELECT COUNT(*) FROM program_transition_run_heads_v2"), 0);
}

TEST(SqliteV3WriterTest, BeginImmediateReadsRefsInPlannedLockOrder) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("store.db");
    ShadowHookGuard                            guard(db_path);

    SQLiteProgramTransitionStore store(db_path, v3_options());
    auto                         parent = mv3::first_pub("run-z", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(parent);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_takeover_sync(kOwner, "run-z", parent.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);

    const auto taken_run     = store.load_sync(kOwner, "run-z");
    const auto taken_journal = store.latest_sync(kOwner, "run-z");
    const auto taken_lineage = store.load_run_lineage_sync(kOwner, "run-z");
    ASSERT_TRUE(taken_run.has_value());
    ASSERT_TRUE(taken_journal.has_value());
    ASSERT_TRUE(taken_lineage.has_value());
    ProgramTransitionPublication step3 =
        mv3::next_pub(ProgramTransitionPublication{*taken_run, *taken_journal, {}, {}}, 15);
    mv3::attach_same_generation_lineage(step3, *taken_lineage);
    ASSERT_EQ(store.compare_publish_sync(kOwner, taken_journal->id, 2, step3),
              ProgramTransitionPublishResult::Published);

    const auto inserted = store.insert_child_relation_sync(
        kOwner, "run-z", 2, mv3::child_record("child-a", mv3::leaf_grant(), "run-z", 1, ProgramChildState::Publishing));
    ASSERT_EQ(inserted.status, ProgramChildRelationStatus::Applied);
    ASSERT_TRUE(inserted.head.has_value());

    auto child = mv3::first_pub("child-a", mv3::leaf_grant(), 20, "run-z", 1);
    attach_initial_lineage_with_depth(child);
    const auto child_row = mv3::child_record("child-a", mv3::leaf_grant(), "run-z", 1, ProgramChildState::Dispatched);
    child.child_relations        = ProgramChildRelationPart{};
    child.child_relations->spawn = ProgramChildRelationSpawn{"run-z", 2, child_row};

    using Kind        = SqliteStoreShadowAccess::LockedRefKind;
    using Observation = SqliteStoreShadowAccess::LockedRefObservation;
    std::vector<Observation> observed;
    SqliteStoreShadowAccess::set_lock_order_observer(
        store, [&](const Observation& obs) { observed.push_back(obs); });

    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, child), ProgramTransitionPublishResult::Published);
    SqliteStoreShadowAccess::clear_lock_order_observer(store);

    const std::string lin_a = program_run_lineage_id(kOwner, "child-a");
    const std::string lin_z = program_run_lineage_id(kOwner, "run-z");
    ASSERT_NE(lin_a, lin_z);
    const Observation obs_lin_a{Kind::Lineage, std::string(kOwner), lin_a, {}, std::nullopt, std::nullopt, {}, true};
    const Observation obs_lin_z{
        Kind::Lineage, std::string(kOwner), lin_z, {}, std::uint64_t{3}, std::nullopt, step3.run_lineage->id(), true};
    const std::vector<Observation> expected{
        lin_a < lin_z ? obs_lin_a : obs_lin_z,
        lin_a < lin_z ? obs_lin_z : obs_lin_a,
        Observation{Kind::Run, std::string(kOwner), "child-a", {}, std::nullopt, std::nullopt, {}, true},
        Observation{Kind::Run, std::string(kOwner), "run-z", {}, std::uint64_t{3}, std::uint64_t{2},
                    step3.journal_record.id, true},
        Observation{Kind::RelationParent, std::string(kOwner), "child-a", {}, std::nullopt, std::nullopt, {}, true},
        Observation{Kind::RelationParent, std::string(kOwner), "run-z", {}, std::uint64_t{1}, std::nullopt,
                    inserted.head->id(), true},
        Observation{Kind::RelationRow, std::string(kOwner), "run-z", "child-a", std::uint64_t{1}, std::nullopt, {},
                    true},
    };
    ASSERT_EQ(observed.size(), expected.size());
    for (const auto& entry : observed) {
        EXPECT_TRUE(entry.in_transaction);
    }
    EXPECT_EQ(observed, expected);
}

TEST(SqliteV3WriterTest, UnmovedReadSetIsVerifiedBeforeCommitAndRollsBackOnMismatch) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("store.db");
    ShadowHookGuard                            guard(db_path);

    SQLiteProgramTransitionStore store(db_path, v3_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);
    auto                         parent = mv3::first_pub("parent", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(parent);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);

    // 1. Mutate the unmoved parent run ref right before COMMIT; the pre-commit read-set check catches it, rolls back,
    //    and leaves relation tables untouched.
    SqliteStoreShadowAccess::set_next_before_read_set_check_hook(store, [](sqlite3* tx_db) {
        exec_sql(tx_db, "UPDATE run_ref SET fence = fence + 1 WHERE sequence = 1");
    });
    expect_sqlite_stage_refused("mutated read set before commit", mv3::VerdictKind::RefMismatch, [&] {
        (void)store.insert_child_relation_sync(
            kOwner, "parent", 1, mv3::child_record("child-1", mv3::leaf_grant(), "parent", 1, ProgramChildState::Publishing));
    });

    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM relation_ref"), 0);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM relation_segment"), 0);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM child_index"), 0);
    EXPECT_FALSE(store.load_child_relation_head_sync(kOwner, "parent").has_value());

    // 2. If a concurrent takeover moved the parent run between planning and commit, the read-set check rolls back and
    //    the shared validator re-evaluates to FenceMismatch without persisting any relation row.
    SQLiteProgramTransitionStore second(db_path, v3_options());
    SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(store, [&] {
        EXPECT_EQ(second.compare_publish_takeover_sync(kOwner, "parent", parent.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
    });
    const auto fenced = store.insert_child_relation_sync(
        kOwner, "parent", 1, mv3::child_record("child-1", mv3::leaf_grant(), "parent", 1, ProgramChildState::Publishing));
    EXPECT_EQ(fenced.status, ProgramChildRelationStatus::Refused);
    EXPECT_EQ(fenced.refusal, ProgramChildRelationRefusal::FenceMismatch);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM relation_ref"), 0);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM relation_segment"), 0);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM child_index"), 0);
}

class ZeroRowCasObserver final {
public:
    bool                       before_cas_ran = false;
    std::uint64_t              stmts_before_cas = 0;
    std::optional<int>         run_cas_changes;
    std::optional<int>         lineage_cas_changes;
    std::optional<int>         relation_cas_changes;
    bool                       active = true;

    ZeroRowCasObserver(SQLiteProgramTransitionStore& store, std::function<void(sqlite3*)> on_before_cas)
        : store_(&store), on_before_cas_(std::move(on_before_cas)) {
        SqliteStoreShadowAccess::set_next_stage_hook(store, [this](SqliteStage&) {
            SqliteStoreShadowAccess::reset_statement_count(*store_);
        });
        SqliteStoreShadowAccess::set_next_before_cas_hook(store, [this](sqlite3* tx_db) {
            before_cas_ran   = true;
            stmts_before_cas = SqliteStoreShadowAccess::statement_count(*store_);
            EXPECT_EQ(sqlite3_get_autocommit(tx_db), 0);
            if (on_before_cas_) {
                on_before_cas_(tx_db);
            }
            sqlite3_trace_v2(tx_db, SQLITE_TRACE_PROFILE, &ZeroRowCasObserver::trace_cb, this);
        });
    }

    ~ZeroRowCasObserver() {
        if (store_ != nullptr) {
            SqliteStoreShadowAccess::reset_statement_count(*store_);
        }
    }

private:
    static int trace_cb(unsigned mask, void* ctx, void* p, void*) noexcept {
        if ((mask & SQLITE_TRACE_PROFILE) == 0U || p == nullptr) return 0;
        auto* self = static_cast<ZeroRowCasObserver*>(ctx);
        if (!self->active) return 0;
        auto*       stmt = static_cast<sqlite3_stmt*>(p);
        const char* sql  = sqlite3_sql(stmt);
        if (sql == nullptr) return 0;
        const std::string_view sv(sql);
        if (sv.starts_with("ROLLBACK") || sv.starts_with("COMMIT")) {
            self->active = false;
            return 0;
        }
        const int ch = sqlite3_changes(sqlite3_db_handle(stmt));
        namespace schema = neograph::program::detail::sqlite_v3::schema;
        if (sv == schema::kUpdateRunRefCasSql && !self->run_cas_changes.has_value()) {
            self->run_cas_changes = ch;
        } else if (sv == schema::kUpdateLineageRefCasSql && !self->lineage_cas_changes.has_value()) {
            self->lineage_cas_changes = ch;
        } else if (sv == schema::kUpdateRelationRefCasSql && !self->relation_cas_changes.has_value()) {
            self->relation_cas_changes = ch;
        }
        return 0;
    }

    SQLiteProgramTransitionStore* store_ = nullptr;
    std::function<void(sqlite3*)> on_before_cas_;
};

TEST(SqliteV3WriterTest, PredicateRefMovesRequireExactExpectedTupleAndSingleRowChange) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("store.db");
    ShadowHookGuard                            guard(db_path);

    SQLiteProgramTransitionStore store(db_path, v3_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);
    const auto                   start = mv3::first_pub("run-1", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    const auto step2 = mv3::interrupted_effect_pub(start, 20);

    // A live sequence, fence ONLY (sequence and head_id match!), or head_id change between stage validation and the
    // SQL CAS UPDATE causes 0 rows changed and rolls back both the newly staged run_segment and its effect_id_index row.
    enum class BadField { Sequence, FenceOnly, HeadId };
    for (const auto bad : {BadField::Sequence, BadField::FenceOnly, BadField::HeadId}) {
        const std::string  snap = digest_all_tables(db);
        ZeroRowCasObserver obs(store, [bad](sqlite3* tx_db) {
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM run_segment"), 2);
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM effect_id_index"), 1);
            if (bad == BadField::Sequence) {
                exec_sql(tx_db, "UPDATE run_ref SET sequence = 2 WHERE sequence = 1;");
            } else if (bad == BadField::FenceOnly) {
                exec_sql(tx_db, "UPDATE run_ref SET fence = 99 WHERE sequence = 1;");
            } else {
                exec_sql(tx_db, "UPDATE run_ref SET head_id = '" + mv3::digest('f') + "' WHERE sequence = 1;");
            }
            EXPECT_EQ(sqlite3_changes(tx_db), 1);
        });
        expect_sqlite_stage_refused("wrong CAS expected tuple field", mv3::VerdictKind::RefMismatch, [&] {
            (void)store.compare_publish_sync(kOwner, start.journal_record.id, 1, step2);
        });
        EXPECT_TRUE(obs.before_cas_ran);
        EXPECT_GT(obs.stmts_before_cas, 0U);
        EXPECT_EQ(obs.run_cas_changes, std::optional<int>{0});
        EXPECT_NE(sqlite3_get_autocommit(db), 0);
        EXPECT_EQ(SqliteStoreShadowAccess::last_stage_committed(store), std::optional<bool>{false});
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), 1);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM effect_id_index"), 0);
        EXPECT_EQ(query_i64(db, "SELECT sequence FROM run_ref"), 1);
        EXPECT_EQ(query_i64(db, "SELECT fence FROM run_ref"), 1);
        EXPECT_EQ(digest_all_tables(db), snap);
    }

    // Forcing 0 rows via the writer option rolls back the transaction cleanly too.
    SqliteStoreShadowAccess::force_next_cas_zero_rows(store, true);
    expect_sqlite_stage_refused("forced 0-row CAS", mv3::VerdictKind::RefMismatch, [&] {
        (void)store.compare_publish_sync(kOwner, start.journal_record.id, 1, step2);
    });
    SqliteStoreShadowAccess::force_next_cas_zero_rows(store, false);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), 1);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM effect_id_index"), 0);

    // Concurrent takeover during the barrier advances the stream, and a head change between validation and CAS hits
    // 0 rows -> rolls back run_segment and effect_id_index -> Stale on re-evaluation.
    SQLiteProgramTransitionStore second(db_path, v3_options());
    const auto                   takeover = tr::prepare_takeover(kOwner, "run-1", start.journal_record.id, 1,
                                                                 start.run_record, start.journal_record, std::nullopt);
    ASSERT_TRUE(takeover.has_value());
    SqliteStoreShadowAccess::set_next_write_plan_hook(store, [&](mv3::WritePlan& plan) {
        ASSERT_EQ(plan.segments.size(), 1U);
        ASSERT_EQ(plan.effect_rows.size(), 1U);
        ASSERT_EQ(plan.run_moves.size(), 1U);
        shift_plan_segments_and_edges(plan, 3);
        plan.effect_rows[0].run_segment_sequence = 3;
        plan.run_moves[0].expected               = mv3::RefTuple{2, 2, takeover->journal_record.id};
        plan.run_moves[0].next.sequence          = 3;
    });
    std::string snap_after_takeover;
    SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(store, [&] {
        EXPECT_EQ(second.compare_publish_takeover_sync(kOwner, "run-1", start.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
        snap_after_takeover = digest_all_tables(db);
    });
    ZeroRowCasObserver obs_takeover(store, [](sqlite3* tx_db) {
        EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM run_segment"), 3);
        EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM effect_id_index"), 1);
        exec_sql(tx_db, "UPDATE run_ref SET fence = 3 WHERE sequence = 2;");
        EXPECT_EQ(sqlite3_changes(tx_db), 1);
    });
    EXPECT_EQ(store.compare_publish_sync(kOwner, start.journal_record.id, 1, step2),
              ProgramTransitionPublishResult::Stale);
    EXPECT_TRUE(obs_takeover.before_cas_ran);
    EXPECT_GT(obs_takeover.stmts_before_cas, 0U);
    EXPECT_EQ(obs_takeover.run_cas_changes, std::optional<int>{0});
    EXPECT_NE(sqlite3_get_autocommit(db), 0);
    EXPECT_EQ(SqliteStoreShadowAccess::last_stage_committed(store), std::optional<bool>{false});
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), 2);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM effect_id_index"), 0);
    EXPECT_EQ(query_i64(db, "SELECT fence FROM run_ref"), 2);
    EXPECT_EQ(digest_all_tables(db), snap_after_takeover);
}

std::string query_text(sqlite3* db, const std::string& sql) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("expected SQLite row for query: " + sql);
    }
    const auto*       text_ptr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    const int         bytes    = sqlite3_column_bytes(stmt, 0);
    const std::string out      = text_ptr ? std::string(text_ptr, static_cast<std::size_t>(bytes)) : std::string();
    sqlite3_finalize(stmt);
    return out;
}

std::optional<std::string> query_opt_text(sqlite3* db, const std::string& sql) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("expected SQLite row for query: " + sql);
    }
    std::optional<std::string> out;
    if (sqlite3_column_type(stmt, 0) != SQLITE_NULL) {
        const auto* text_ptr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        const int   bytes    = sqlite3_column_bytes(stmt, 0);
        out                  = text_ptr ? std::string(text_ptr, static_cast<std::size_t>(bytes)) : std::string();
    }
    sqlite3_finalize(stmt);
    return out;
}

std::optional<std::int64_t> query_opt_i64(sqlite3* db, const std::string& sql) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("expected SQLite row for query: " + sql);
    }
    std::optional<std::int64_t> out;
    if (sqlite3_column_type(stmt, 0) != SQLITE_NULL) {
        out = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return out;
}

std::string query_blob(sqlite3* db, const std::string& sql) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("expected SQLite row for query: " + sql);
    }
    const auto*       ptr   = static_cast<const char*>(sqlite3_column_blob(stmt, 0));
    const int         bytes = sqlite3_column_bytes(stmt, 0);
    const std::string out   = ptr ? std::string(ptr, static_cast<std::size_t>(bytes)) : std::string();
    sqlite3_finalize(stmt);
    return out;
}

std::string digest_all_tables(sqlite3* db) {
    std::vector<std::string> tables;
    {
        sqlite3_stmt* stmt = nullptr;
        const char*   sql  = "SELECT name FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%' ORDER BY name";
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
            const int   n = sqlite3_column_bytes(stmt, 0);
            tables.emplace_back(p ? std::string(p, static_cast<std::size_t>(n)) : std::string());
        }
        sqlite3_finalize(stmt);
    }

    std::ostringstream snapshot;
    for (const std::string& tbl : tables) {
        snapshot << "TABLE " << tbl << '\n';
        sqlite3_stmt*     stmt = nullptr;
        const std::string sql  = "SELECT * FROM \"" + tbl + "\"";
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        const int cols = sqlite3_column_count(stmt);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            snapshot << "ROW";
            for (int c = 0; c < cols; ++c) {
                snapshot << '|' << sqlite3_column_name(stmt, c) << '=';
                switch (sqlite3_column_type(stmt, c)) {
                case SQLITE_NULL:
                    snapshot << "N";
                    break;
                case SQLITE_INTEGER:
                    snapshot << "I:" << sqlite3_column_int64(stmt, c);
                    break;
                case SQLITE_FLOAT:
                    snapshot << "F:" << sqlite3_column_double(stmt, c);
                    break;
                case SQLITE_TEXT: {
                    const auto* p = reinterpret_cast<const char*>(sqlite3_column_text(stmt, c));
                    const int   n = sqlite3_column_bytes(stmt, c);
                    const std::string v(p ? std::string(p, static_cast<std::size_t>(n)) : std::string());
                    snapshot << "T:" << n << ':' << v;
                    break;
                }
                case SQLITE_BLOB: {
                    const auto* p = static_cast<const char*>(sqlite3_column_blob(stmt, c));
                    const int   n = sqlite3_column_bytes(stmt, c);
                    const std::string v(p ? std::string(p, static_cast<std::size_t>(n)) : std::string());
                    snapshot << "B:" << n << ':' << v;
                    break;
                }
                default:
                    snapshot << "?";
                    break;
                }
            }
            snapshot << '\n';
        }
        sqlite3_finalize(stmt);
    }
    return SqliteStoreShadowAccess::sha256_bytes(snapshot.str());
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
    ad.content       = neograph::json{{"skill", "review"}, {"text", "check"}, {"seq", sequence}};
    const auto art   = neograph::ContextArtifact::create(std::move(ad));

    neograph::ContextEpochData ed;
    ed.run_id         = run_id;
    ed.sequence       = sequence;
    ed.predecessor_id = std::move(predecessor_id);
    if (ed.predecessor_id) {
        ed.feed_id              = "feed-main";
        ed.raw_from_sequence    = 1;
        ed.raw_through_sequence = sequence;
    }
    ed.raw_window_digest = mv3::digest('5');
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

neograph::HookOutboxEntry pending_hook_for_run(std::string_view run_id, char definition = 'f') {
    const auto runtime = neograph::RuntimeEvent::create(
        {{}, 1, neograph::HookPhase::BeforeTerminalPublication, "program_terminal", std::string(kOwner),
         std::string(run_id), neograph::json::object()});
    const auto invocation = neograph::HookInvocation::create(
        {{}, mv3::digest(definition), runtime.id(), "audit", neograph::HookPhase::BeforeTerminalPublication,
         neograph::HookDelivery::BlockingMandatory, neograph::HookFailureMode::FailClosed,
         neograph::HookIdempotency::NonIdempotent, neograph::ToolEffectClass::ExternalWrite, {}, {},
         neograph::json::object()});
    return neograph::HookOutboxEntry::create(
        {invocation, runtime, neograph::HookExecutionState::Pending, 0, 2,
         std::chrono::system_clock::time_point(std::chrono::milliseconds(1000000))});
}

neograph::HookOutboxEntry dispatched_hook(const neograph::HookOutboxEntry& previous) {
    auto data             = previous.data();
    data.state            = neograph::HookExecutionState::Dispatched;
    data.attempt_count    = previous.data().attempt_count + 1;
    data.fencing_token    = previous.data().fencing_token + 1;
    data.lease_expires_at = data.deadline;
    return neograph::HookOutboxEntry::create(std::move(data));
}

neograph::HookOutboxEntry succeeded_hook(const neograph::HookOutboxEntry& dispatched) {
    auto data             = dispatched.data();
    data.state            = neograph::HookExecutionState::Succeeded;
    data.attempt_count    = 1;
    data.fencing_token    = 1;
    data.lease_expires_at = {};
    data.receipt          = neograph::HookExecutionReceipt::create(
        {data.invocation.id(), 1, neograph::HookExecutionState::Succeeded, {"effect", true, true, {}}, {}});
    return neograph::HookOutboxEntry::create(std::move(data));
}

void attach_fork_for_source(ProgramTransitionPublication& publication,
                            const ProgramRunLineage&      source_lineage,
                            std::string_view              source_run_id) {
    const auto           run = publication.run_record;
    ProgramRunRecordData data = mv3::copy_run_record_data(run);
    const auto           pending = mv3::pending_effect();
    const auto           applied = pending.submit(pending.call_id(), pending.effect_id(),
                                                  neograph::json{{"result", "recorded"}}, 30);
    if (applied.disposition != ProgramPendingDisposition::Applied) {
        throw std::logic_error("fork pending effect could not be consumed");
    }
    data.pending_effect                 = applied.value;
    data.fork_source_run_id             = std::string(source_run_id);
    data.fork_source_program_version_id = mv3::digest('1');
    data.fork_source_checkpoint_id      = "checkpoint-1";
    data.fork_receipt                   = ForkCompatibilityReceipt(
                            ForkCompatibilityReceiptData{std::string(kOwner),
                                                         std::string(source_run_id),
                                                         mv3::digest('1'),
                                                         "checkpoint-1",
                                                         mv3::digest('1'),
                                                         ForkCompatibilityStatus::Compatible,
                                                         {}})
                            .with_initial_resume_binding(std::string("effect-call"),
                                                         neograph::json{{"result", "recorded"}});
    publication.run_record     = ProgramRunRecord::create(std::move(data));
    publication.migration_plan = MigrationPlan::create(
        MigrationPlanData{mv3::digest('1'), mv3::digest('1'), std::string(kOwner),
                          MigrationCompatibility::ForkCompatible, {}, {}, {}});
    mv3::attach_initial_lineage(publication);

    RunBudget        remaining = source_lineage.remaining_budget();
    const RunBudget& allocated = publication.journal_record.remaining_budget;
    remaining.wall_time_ms -= allocated.wall_time_ms;
    remaining.model_tokens -= allocated.model_tokens;
    remaining.monetary_microunits -= allocated.monetary_microunits;
    remaining.max_program_operations -= allocated.max_program_operations;
    remaining.max_core_steps -= allocated.max_core_steps;
    remaining.max_dynamic_compiles -= allocated.max_dynamic_compiles;
    remaining.max_child_depth -= allocated.max_child_depth;
    remaining.max_total_children -= allocated.max_total_children;
    publication.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        source_lineage.owner_scope(), source_lineage.lineage_id(), source_lineage.root_run_id(),
        source_lineage.active_generation(), source_lineage.active_generation_id(),
        source_lineage.active_run_record_id(), source_lineage.active_journal_head(), remaining,
        source_lineage.inflight_reservation(), source_lineage.id(), source_lineage.created_at_ms(),
        publication.run_record.updated_at_ms(), source_lineage.committed_descendant_budget()});
}

template <class Fn>
void expect_sqlite_v3_error(Fn&& fn, SqliteV3ErrorReason expected) {
    try {
        fn();
        FAIL() << "expected SqliteV3Error(" << to_string(expected) << ")";
    } catch (const SqliteV3Error& err) {
        EXPECT_EQ(err.reason(), expected) << err.what();
    }
}

void compare_store_public_reads(const InMemoryProgramTransitionStore& mem_store,
                                const SQLiteProgramTransitionStore&   sql_store,
                                const test_support::ShadowSubjects&   subjects,
                                const std::string&                    label) {
    SCOPED_TRACE("store public reads after: " + label);
    test_support::Differences found;
    test_support::Diff        diff(found);
    const std::string&        owner = subjects.owner;
    const std::array<std::uint64_t, 5> afters      = {0, 1, 2, 3, 1000};
    const std::array<std::uint64_t, 4> generations = {0, 1, 2, 3};

    for (const std::string& r : subjects.runs) {
        diff.set_context("owner '" + owner + "', run '" + r + "': ");
        diff.same(mem_store.load_sync(owner, r), sql_store.load_sync(owner, r), "load_sync");
        diff.same(mem_store.latest_sync(owner, r), sql_store.latest_sync(owner, r), "latest_sync");

        const auto m_pub = mem_store.load_run_publication_head_sync(owner, r);
        const auto s_pub = sql_store.load_run_publication_head_sync(owner, r);
        diff.check(m_pub.has_value() == s_pub.has_value(), "load_run_publication_head_sync presence");
        if (m_pub && s_pub) {
            diff.same(std::optional<ProgramRunRecord>(m_pub->run_record),
                      std::optional<ProgramRunRecord>(s_pub->run_record), "pub_head.run_record");
            diff.same(std::optional<ProgramJournalRecord>(m_pub->journal_record),
                      std::optional<ProgramJournalRecord>(s_pub->journal_record), "pub_head.journal_record");
        }

        const auto m_cmd = mem_store.load_command_publication_head_sync(owner, r);
        const auto s_cmd = sql_store.load_command_publication_head_sync(owner, r);
        diff.check(m_cmd.has_value() == s_cmd.has_value(), "load_command_publication_head_sync presence");
        if (m_cmd && s_cmd) {
            diff.same(std::optional<ProgramRunRecord>(m_cmd->run_record),
                      std::optional<ProgramRunRecord>(s_cmd->run_record), "cmd_head.run_record");
            diff.same(std::optional<ProgramJournalRecord>(m_cmd->journal_record),
                      std::optional<ProgramJournalRecord>(s_cmd->journal_record), "cmd_head.journal_record");
            diff.same(m_cmd->latest_command, s_cmd->latest_command, "cmd_head.latest_command");
        }

        for (const std::uint64_t after : afters) {
            diff.same(mem_store.load_events_sync(owner, r, after),
                      sql_store.load_events_sync(owner, r, after), "load_events_sync");
            diff.same(mem_store.load_effects_sync(owner, r, after),
                      sql_store.load_effects_sync(owner, r, after), "load_effects_sync");
            diff.same(mem_store.load_javascript_commands_sync(owner, r, after),
                      sql_store.load_javascript_commands_sync(owner, r, after),
                      "load_javascript_commands_sync");
            diff.same(mem_store.load_context_publications_sync(owner, r, after),
                      sql_store.load_context_publications_sync(owner, r, after),
                      "load_context_publications_sync");
        }
        diff.same(mem_store.load_hook_outbox_entries_sync(owner, r),
                  sql_store.load_hook_outbox_entries_sync(owner, r), "load_hook_outbox_entries_sync");
        diff.same(mem_store.load_child_syntheses_sync(owner, r),
                  sql_store.load_child_syntheses_sync(owner, r), "load_child_syntheses_sync");
        diff.same(mem_store.load_migration_plan_sync(owner, r),
                  sql_store.load_migration_plan_sync(owner, r), "load_migration_plan_sync");
        diff.same(mem_store.load_run_lineage_sync(owner, r),
                  sql_store.load_run_lineage_sync(owner, r), "load_run_lineage_sync");
        diff.same(mem_store.load_execution_lease_sync(owner, r),
                  sql_store.load_execution_lease_sync(owner, r), "load_execution_lease_sync");
        diff.same(mem_store.load_child_relation_head_sync(owner, r),
                  sql_store.load_child_relation_head_sync(owner, r), "load_child_relation_head_sync");
        diff.same(mem_store.load_child_relations_sync(owner, r, false),
                  sql_store.load_child_relations_sync(owner, r, false), "load_child_relations_sync(all)");
        diff.same(mem_store.load_child_relations_sync(owner, r, true),
                  sql_store.load_child_relations_sync(owner, r, true), "load_child_relations_sync(open)");
        for (const std::string& c : subjects.children) {
            diff.same(mem_store.load_child_relation_sync(owner, r, c),
                      sql_store.load_child_relation_sync(owner, r, c), "load_child_relation_sync");
        }
        sql_store.verify_stored_history_sync(owner, r);
    }

    for (const std::string& l : subjects.lineages) {
        diff.set_context("owner '" + owner + "', lineage '" + l + "': ");
        diff.same(mem_store.load_lineage_sync(owner, l), sql_store.load_lineage_sync(owner, l), "load_lineage_sync");
        std::set<std::string> heads;
        if (const auto it = subjects.lineage_heads.find(l); it != subjects.lineage_heads.end()) {
            heads = it->second;
        }
        heads.insert("sha256:not-a-head");
        for (const std::string& h : heads) {
            diff.same(mem_store.load_lineage_head_sync(owner, l, h),
                      sql_store.load_lineage_head_sync(owner, l, h), "load_lineage_head_sync");
        }
        for (const std::uint64_t g : generations) {
            diff.same(mem_store.load_generation_sync(owner, l, g),
                      sql_store.load_generation_sync(owner, l, g), "load_generation_sync");
            const auto mi = mem_store.load_generation_initial_publication_sync(owner, l, g);
            const auto si = sql_store.load_generation_initial_publication_sync(owner, l, g);
            diff.check(mi.has_value() == si.has_value(), "load_generation_initial_publication_sync presence");
            if (mi && si) {
                diff.check(mi->serialize_canonical() == si->serialize_canonical(),
                           "load_generation_initial_publication_sync bytes");
            }
        }
    }

    for (const std::string& entry : found) {
        ADD_FAILURE() << entry;
    }
}

struct RealWritePair {
    neograph::graph::test_support::UniqueTempDir dir;
    std::string                                db_path;
    ShadowHookGuard                            guard;
    std::uint64_t                              frame_k;
    mv3::Both                                  mem;
    SQLiteProgramTransitionStore               sql_store;

    explicit RealWritePair(std::uint64_t k)
        : dir("neograph-sqlite-v3-writer-"),
          db_path(dir.file("store.db")),
          guard(db_path),
          frame_k(k),
          mem(k),
          sql_store(db_path, [this, k] {
              SqliteStoreShadowAccess::set_next_open_configuration_hook(
                  db_path, [k](record_v3::Configuration& cfg) {
                  cfg.restart_frame_k = static_cast<std::int64_t>(k);
              });
              return v3_options();
          }()) {}

    [[nodiscard]] sqlite3* sql_db() const noexcept {
        return SqliteStoreShadowAccess::database_handle(sql_store);
    }

    [[nodiscard]] std::string sql_head_id(const std::string& run_id) const {
        const auto latest = sql_store.latest_sync(mem.owner, run_id);
        return latest ? latest->id : std::string();
    }

    ProgramTransitionPublishResult publish(const std::string&                  label,
                                           const ProgramTransitionPublication& pub,
                                           mv3::Step                           step = {}) {
        const std::string run_id       = pub.run_record.run_id();
        const std::string sql_expected = step.expected_head ? *step.expected_head : sql_head_id(run_id);
        const std::uint64_t sql_fence  = step.fence ? *step.fence : pub.run_record.continuation().fence;

        const auto mem_result = mv3::step_publish(mem, label, pub, step);
        const auto sql_result = (step.expected_lease || step.next_lease)
            ? sql_store.compare_publish_execution_sync(
                  mem.owner, sql_expected, sql_fence, pub, step.expected_lease, step.next_lease)
            : sql_store.compare_publish_sync(mem.owner, sql_expected, sql_fence, pub);
        EXPECT_EQ(sql_result, mem_result) << label;
        assert_parity(label);
        return sql_result;
    }

    ProgramTransitionPublishResult takeover(const std::string& label,
                                            const std::string& run_id,
                                            mv3::TakeoverStep  step = {}) {
        const std::string sql_expected = step.expected_head ? *step.expected_head : sql_head_id(run_id);
        const auto        sql_current  = sql_store.load_sync(mem.owner, run_id);
        const std::uint64_t sql_fence  = step.fence ? *step.fence
                                                    : (sql_current ? sql_current->continuation().fence : 1);

        const auto mem_result = mv3::step_takeover(mem, label, run_id, step);
        const auto sql_result = step.expected_lease
            ? sql_store.compare_publish_takeover_execution_sync(
                  mem.owner, run_id, sql_expected, sql_fence, *step.expected_lease)
            : sql_store.compare_publish_takeover_sync(mem.owner, run_id, sql_expected, sql_fence);
        EXPECT_EQ(sql_result, mem_result) << label;
        assert_parity(label);
        return sql_result;
    }

    void relation(const std::string&           label,
                  mv3::RelationOp              op,
                  const std::string&           parent,
                  std::uint64_t                fence,
                  std::optional<std::uint64_t> expected_row_version,
                  const ProgramChildRecord&    child,
                  ProgramChildRelationStatus   expect_status,
                  ProgramChildRelationRefusal  expect_refusal = ProgramChildRelationRefusal::None) {
        mv3::step_relation(mem, label, op, parent, fence, expected_row_version, child, expect_status, expect_refusal);
        const ProgramChildRelationOutcome out = op == mv3::RelationOp::Insert
            ? sql_store.insert_child_relation_sync(mem.owner, parent, fence, child)
            : sql_store.update_child_relation_sync(mem.owner, parent, fence, expected_row_version, child);
        EXPECT_EQ(out.status, expect_status) << label;
        EXPECT_EQ(out.refusal, expect_refusal) << label;
        assert_parity(label);
    }

    static std::string first_line_mismatch(std::string_view lhs, std::string_view rhs) {
        std::size_t line = 1;
        std::size_t pos  = 0;
        while (pos < lhs.size() || pos < rhs.size()) {
            const std::size_t le    = lhs.find('\n', pos);
            const std::size_t re    = rhs.find('\n', pos);
            const std::size_t l_end = (le == std::string_view::npos) ? lhs.size() : le;
            const std::size_t r_end = (re == std::string_view::npos) ? rhs.size() : re;
            const std::string_view l_line = (pos < lhs.size()) ? lhs.substr(pos, l_end - pos) : std::string_view{};
            const std::string_view r_line = (pos < rhs.size()) ? rhs.substr(pos, r_end - pos) : std::string_view{};
            if (l_line != r_line) {
                return "line " + std::to_string(line) + ":\n  sql: " + std::string(l_line) +
                       "\n  mem: " + std::string(r_line);
            }
            if (l_end == lhs.size() && r_end == rhs.size()) break;
            pos = l_end + 1;
            ++line;
        }
        return {};
    }

    void assert_parity(const std::string& label) {
        SCOPED_TRACE("RealWritePair parity after: " + label + " (k=" + std::to_string(frame_k) + ")");
        const std::string mem_desc = mem.v3.layout().describe();
        const std::string sql_desc = test_reads_helper::describe_sqlite_v3_layout(sql_db());
        ASSERT_TRUE(sql_desc == mem_desc) << label << ": " << first_line_mismatch(sql_desc, mem_desc);
        if (frame_k == 8) {
            const std::string store_desc = InMemoryStoreShadowAccess::storage(mem.store).layout().describe();
            ASSERT_TRUE(sql_desc == store_desc) << label << ": " << first_line_mismatch(sql_desc, store_desc);
        }
    }

    void assert_full_reads(const std::string& label) {
        SCOPED_TRACE("RealWritePair full reads after: " + label + " (k=" + std::to_string(frame_k) + ")");
        const std::string mem_desc = mem.v3.layout().describe();
        const auto        subjects = mv3::subjects_of_both(mem);
        const auto        config   = mv3::config_with_k(frame_k);
        const SqliteV3Codec      sql_codec(sql_db(), config, false);
        const SqliteLayoutSource sql_source(sql_db());
        test_reads_helper::compare_sqlite_and_memory_all_reads(
            mem.v3, sql_codec, sql_source, test_reads_helper::parse_layout_description(mem_desc), &subjects, label);
        compare_store_public_reads(mem.store, sql_store, subjects, label);
    }
};

TEST(SqliteV3WriterTest, RealWritePathMatchesMemoryWriterByteForByteAcrossScriptsAndFrameSizes) {
    for (const std::uint64_t frame_k : {1ULL, 2ULL, 8ULL}) {
        SCOPED_TRACE("frame_k=" + std::to_string(frame_k));
        mv3::ScopedSimulatedClock clock;
        RealWritePair             pair(frame_k);

        // 1. Run without lineage: retries, conflicts, effects, takeovers, and stale writes.
        const auto start = mv3::first_pub("run-1", mv3::solo_budget(), 10);
        pair.publish("1.1 first publication", start);
        pair.publish("1.2 exact retry first publication", start, [] {
            mv3::Step s = mv3::expecting(mv3::kAlready);
            s.expected_head = std::string();
            return s;
        }());
        {
            mv3::Step wrong = mv3::expecting(mv3::kConflict);
            wrong.expected_head = mv3::digest('9');
            const auto second = mv3::next_pub(start, 20);
            pair.publish("1.3 wrong head", second, wrong);

            mv3::Step wrong_fence = mv3::expecting(mv3::kConflict);
            wrong_fence.fence = 2;
            pair.publish("1.4 wrong fence", second, wrong_fence);

            pair.publish("1.5 increment", second);
            pair.publish("1.6 exact retry increment", second, mv3::retry_of(start, mv3::kAlready));

            const auto interrupted = mv3::interrupted_effect_pub(second);
            pair.publish("1.7 interrupted effect", interrupted);
            pair.takeover("1.8 takeover interrupted", "run-1");
            pair.publish("1.9 stale retry after takeover", interrupted, mv3::retry_of(second, mv3::kStale));
            pair.assert_full_reads("1.9 end of no-lineage script");
        }

        // 2. Commands, context epochs, hook outbox transitions, takeover, and post-takeover increments.
        {
            const auto cmd_start = mv3::first_pub("run-ctx", mv3::solo_budget(), 10);
            pair.publish("2.1 ctx run start", cmd_start);
            auto ctx1 = mv3::next_pub(cmd_start, 20);
            ctx1.commands            = {mv3::command_for("run-ctx", 1)};
            ctx1.context_publication = make_context_pub("run-ctx", 1);
            const auto hook1         = pending_hook_for_run("run-ctx", 'd');
            ctx1.hook_outbox_entries = {hook1};
            pair.publish("2.2 command + context 1 + hook pending", ctx1);

            auto ctx2 = mv3::keep_pub(ctx1, 30, 2);
            ctx2.context_publication = make_context_pub("run-ctx", 2, ctx1.context_publication->epoch.id());
            const auto hook2         = dispatched_hook(hook1);
            ctx2.hook_outbox_entries = {hook2};
            pair.publish("2.3 command + context 2 + hook dispatched", ctx2);

            auto ctx3 = mv3::keep_pub(ctx2, 40, 3);
            ctx3.hook_outbox_entries = {succeeded_hook(hook2)};
            pair.publish("2.4 command + hook succeeded", ctx3);

            pair.takeover("2.5 takeover after commands/hooks/context", "run-ctx");
            const ProgramTransitionPublication taken{*pair.sql_store.load_sync(kOwner, "run-ctx"),
                                                     *pair.sql_store.latest_sync(kOwner, "run-ctx"),
                                                     {},
                                                     {}};
            pair.publish("2.6 post-takeover increment", mv3::keep_pub(taken, 70, 4));
            pair.assert_full_reads("2.6 end of command/context/hook script");
        }

        // 3. Lineage lifecycle and stale writer matrix.
        {
            auto lin1 = mv3::first_pub("lin-1", mv3::solo_budget(), 10);
            mv3::attach_initial_lineage(lin1);
            pair.publish("3.1 initial lineage + generation", lin1);
            pair.publish("3.2 exact retry initial lineage", lin1, [] {
                mv3::Step s = mv3::expecting(mv3::kAlready);
                s.expected_head = std::string();
                return s;
            }());
            auto lin2 = mv3::next_pub(lin1, 20);
            mv3::attach_same_generation_lineage(lin2, *lin1.run_lineage);
            pair.publish("3.3 same-gen lineage increment", lin2);
            pair.takeover("3.4 takeover advancing run + lineage", "lin-1");
            const ProgramTransitionPublication taken{*pair.sql_store.load_sync(kOwner, "lin-1"),
                                                     *pair.sql_store.latest_sync(kOwner, "lin-1"),
                                                     {},
                                                     {}};
            auto lin3 = mv3::next_pub(taken, 60);
            mv3::attach_same_generation_lineage(
                lin3, *pair.sql_store.load_lineage_sync(kOwner, lin1.run_lineage->lineage_id()));
            pair.publish("3.5 post-takeover lineage increment", lin3);

            mv3::TakeoverStep below = {};
            below.expected_head = lin2.journal_record.id;
            below.fence         = 1;
            below.expect        = mv3::kStale;
            pair.takeover("3.6 takeover below stored fence", "lin-1", below);
            pair.assert_full_reads("3.6 end of lineage script");
        }

        // 4. Child relations through standalone writes and spawn/completion/close publications.
        {
            const auto parent = mv3::first_pub("par-1", mv3::parent_budget(), 10);
            pair.publish("4.1 parent start", parent);
            const auto x1 = mv3::child_record("x1", mv3::leaf_grant(), "par-1", 1, ProgramChildState::Publishing);
            pair.relation("4.2 standalone insert", mv3::RelationOp::Insert, "par-1", 1, std::nullopt, x1,
                          ProgramChildRelationStatus::Applied);
            pair.relation("4.3 duplicate insert", mv3::RelationOp::Insert, "par-1", 1, std::nullopt, x1,
                          ProgramChildRelationStatus::AlreadyPresent);
            pair.relation("4.4 wrong fence insert", mv3::RelationOp::Insert, "par-1", 2, std::nullopt,
                          mv3::child_record("x9", mv3::leaf_grant(), "par-1", 1, ProgramChildState::Publishing),
                          ProgramChildRelationStatus::Refused, ProgramChildRelationRefusal::FenceMismatch);

            auto c_first         = mv3::first_pub("child-c", mv3::child_grant(), 20, "par-1", 1);
            const auto c_row     = mv3::child_record("child-c", mv3::child_grant(), "par-1", 1,
                                                     ProgramChildState::Dispatched);
            c_first.child_relations        = ProgramChildRelationPart{};
            c_first.child_relations->spawn = ProgramChildRelationSpawn{"par-1", 1, c_row};
            pair.publish("4.5 child spawn", c_first);

            auto dispatched  = x1;
            dispatched.state = ProgramChildState::Dispatched;
            pair.relation("4.6 row_version mismatch update", mv3::RelationOp::Update, "par-1", 1, 99, dispatched,
                          ProgramChildRelationStatus::Refused, ProgramChildRelationRefusal::RowVersionMismatch);
            pair.relation("4.7 standalone update Dispatched", mv3::RelationOp::Update, "par-1", 1, std::nullopt,
                          dispatched, ProgramChildRelationStatus::Applied);

            auto c_done                      = mv3::terminal_pub(c_first, 40);
            auto c_completed                 = c_row;
            c_completed.state                = ProgramChildState::Completed;
            c_completed.terminal_result      = c_done.run_record.terminal_result();
            c_done.child_relations           = ProgramChildRelationPart{};
            c_done.child_relations->completion =
                ProgramChildRelationCompletion{"par-1", 1, std::nullopt, c_completed};
            pair.publish("4.8 child completion + close", c_done);
            pair.publish("4.9 parent terminal + close", mv3::terminal_pub(parent, 50));
            pair.relation("4.10 insert into closed set", mv3::RelationOp::Insert, "par-1", 1, std::nullopt,
                          mv3::child_record("x2", mv3::leaf_grant(), "par-1", 1, ProgramChildState::Publishing),
                          ProgramChildRelationStatus::Refused, ProgramChildRelationRefusal::Closed);
            pair.assert_full_reads("4.10 end of child relation script");
        }

        // 5. Execution leases across restart frame boundaries: acquire, keep, replace, release, and takeover.
        {
            auto start_l = mv3::with_run_data(mv3::first_pub("lease-1", mv3::solo_budget(), 10),
                                              [](ProgramRunRecordData& d) {
                                                  d.recorded_binding_set_fingerprint = mv3::digest('4');
                                              });
            const auto lease1 = mv3::lease_for(start_l, mv3::digest('6'));
            mv3::Step  acq;
            acq.next_lease = lease1;
            pair.publish("5.1 acquire lease1", start_l, acq);

            ProgramTransitionPublication prev = start_l;
            for (std::uint64_t n = 1; n <= 9; ++n) {
                const auto keep = mv3::keep_pub(prev, 20 + static_cast<std::int64_t>(n), n);
                mv3::Step  kept;
                kept.expected_lease = lease1;
                kept.next_lease     = lease1;
                pair.publish("5.2." + std::to_string(n) + " keep lease1", keep, kept);
                prev = keep;
            }
            auto repl = mv3::with_run_data(mv3::next_pub(prev, 120),
                                           [](ProgramRunRecordData& d) { d.event_sequence = 2; });
            repl.events = {mv3::make_event("lease-1", 2, ProgramEventKind::Started,
                                           ProgramStartedEvent{mv3::solo_budget()}, 120, 1)};
            const auto lease2 = mv3::lease_for(repl, mv3::digest('7'));
            mv3::Step  rep;
            rep.expected_lease = lease1;
            rep.next_lease     = lease2;
            pair.publish("5.3 replace lease1 -> lease2", repl, rep);

            const auto keep2 = mv3::keep_pub(repl, 130, 10);
            mv3::Step  kept2;
            kept2.expected_lease = lease2;
            kept2.next_lease     = lease2;
            pair.publish("5.4 keep lease2", keep2, kept2);

            mv3::TakeoverStep tk_lease;
            tk_lease.expected_lease = lease2;
            pair.takeover("5.5 takeover ending lease2", "lease-1", tk_lease);

            const auto lr  = mv3::kept_lease_run("lease-2");
            pair.publish("5.6 second lease run start", lr.start);
            mv3::Step acq2;
            acq2.next_lease = lr.lease_second;
            pair.publish("5.7 acquire lease_second on increment", lr.second, acq2);
            mv3::Step rel;
            rel.expected_lease = lr.lease_second;
            pair.publish("5.8 release lease_second on next increment", mv3::next_pub(lr.second, 40), rel);
            pair.assert_full_reads("5.8 end of lease script");
        }
    }
}

TEST(SqliteV3WriterTest, PlannerUsesDeclaredAndInternedCodecProfileNotLiteralZero) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("store.db");
    ShadowHookGuard                            guard(db_path);

    std::vector<ProgramTransitionPublication> steps;
    steps.push_back(mv3::first_pub("run-prof", mv3::solo_budget(), 10));
    for (std::size_t i = 1; i < 11; ++i) {
        steps.push_back(mv3::next_pub(steps.back(), static_cast<std::int64_t>(10 * (i + 1))));
    }
    const auto open1 = mv3::first_pub("run-open", mv3::solo_budget(), 10);
    const auto open2 = mv3::next_pub(open1, 20);

    {
        SQLiteProgramTransitionStore store_k8(db_path, v3_options());
        sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store_k8);
        for (std::size_t i = 0; i < 8; ++i) {
            const std::string expected = i == 0 ? std::string() : steps[i - 1].journal_record.id;
            ASSERT_EQ(store_k8.compare_publish_sync(kOwner, expected, 1, steps[i]),
                      ProgramTransitionPublishResult::Published);
        }
        ASSERT_EQ(store_k8.compare_publish_sync(kOwner, {}, 1, open1), ProgramTransitionPublishResult::Published);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM codec_profile"), 1);
        EXPECT_EQ(query_i64(db, "SELECT restart_frame_k FROM codec_profile WHERE profile_id = 0"), 8);
        const auto h1 = record_v3::decode_segment_header(
            query_blob(db, "SELECT header FROM run_segment s JOIN run r ON r.ordinal = s.run_ordinal "
                           "WHERE r.run_id = 'run-prof' AND s.sequence = 1"));
        const auto h8 = record_v3::decode_segment_header(
            query_blob(db, "SELECT header FROM run_segment s JOIN run r ON r.ordinal = s.run_ordinal "
                           "WHERE r.run_id = 'run-prof' AND s.sequence = 8"));
        EXPECT_EQ(h1.profile_id, 0U);
        EXPECT_EQ(h1.index_in_frame, 0U);
        EXPECT_EQ(h8.profile_id, 0U);
        EXPECT_EQ(h8.index_in_frame, 7U);
    }

    {
        SQLiteProgramTransitionStore store_k2(db_path, v3_options());
        SqliteStoreShadowAccess::reconfigure_write_codec(store_k2, mv3::config_with_k(2), true);
        sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store_k2);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM codec_profile"), 2);
        EXPECT_EQ(query_i64(db, "SELECT restart_frame_k FROM codec_profile WHERE profile_id = 0"), 8);
        EXPECT_EQ(query_i64(db, "SELECT restart_frame_k FROM codec_profile WHERE profile_id = 1"), 2);

        // Mid-frame profile switch on an open k=8 stream is refused with FrameBroken.
        try {
            (void)store_k2.compare_publish_sync(kOwner, open1.journal_record.id, 1, open2);
            FAIL() << "expected RecordV3Error(FrameBroken)";
        } catch (const record_v3::RecordV3Error& err) {
            EXPECT_EQ(err.code(), record_v3::RecordV3ErrorCode::FrameBroken);
        }
        EXPECT_EQ(store_k2.latest_sync(kOwner, "run-open")->id, open1.journal_record.id);

        // Frame-boundary continuation on run-prof (sequences 9..11) uses interned profile_id = 1 (k = 2).
        for (std::size_t i = 8; i < 11; ++i) {
            ASSERT_EQ(store_k2.compare_publish_sync(kOwner, steps[i - 1].journal_record.id, 1, steps[i]),
                      ProgramTransitionPublishResult::Published);
        }

        const auto k2_1 = mv3::first_pub("run-k2", mv3::solo_budget(), 10);
        const auto k2_2 = mv3::next_pub(k2_1, 20);
        const auto k2_3 = mv3::next_pub(k2_2, 30);
        ASSERT_EQ(store_k2.compare_publish_sync(kOwner, {}, 1, k2_1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store_k2.compare_publish_sync(kOwner, k2_1.journal_record.id, 1, k2_2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store_k2.compare_publish_sync(kOwner, k2_2.journal_record.id, 1, k2_3),
                  ProgramTransitionPublishResult::Published);

        for (std::uint64_t seq = 1; seq <= 8; ++seq) {
            const auto h = record_v3::decode_segment_header(
                query_blob(db, "SELECT header FROM run_segment s JOIN run r ON r.ordinal = s.run_ordinal "
                               "WHERE r.run_id = 'run-prof' AND s.sequence = " + std::to_string(seq)));
            EXPECT_EQ(h.profile_id, 0U);
            EXPECT_EQ(h.index_in_frame, seq - 1);
        }
        const std::array<std::uint64_t, 3> expected_idx = {0ULL, 1ULL, 0ULL};
        for (std::size_t i = 0; i < 3; ++i) {
            const auto hp = record_v3::decode_segment_header(
                query_blob(db, "SELECT header FROM run_segment s JOIN run r ON r.ordinal = s.run_ordinal "
                               "WHERE r.run_id = 'run-prof' AND s.sequence = " + std::to_string(i + 9)));
            EXPECT_EQ(hp.profile_id, 1U);
            EXPECT_EQ(hp.index_in_frame, expected_idx[i]);

            const auto hk = record_v3::decode_segment_header(
                query_blob(db, "SELECT header FROM run_segment s JOIN run r ON r.ordinal = s.run_ordinal "
                               "WHERE r.run_id = 'run-k2' AND s.sequence = " + std::to_string(i + 1)));
            EXPECT_EQ(hk.profile_id, 1U);
            EXPECT_EQ(hk.index_in_frame, expected_idx[i]);
        }
    }

    SQLiteProgramTransitionStore reopened_default(db_path, v3_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(reopened_default);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM codec_profile"), 2);
    ASSERT_EQ(reopened_default.compare_publish_sync(kOwner, open1.journal_record.id, 1, open2),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(reopened_default.latest_sync(kOwner, "run-prof")->id, steps[10].journal_record.id);
    EXPECT_EQ(reopened_default.latest_sync(kOwner, "run-open")->id, open2.journal_record.id);
    EXPECT_EQ(reopened_default.load_events_sync(kOwner, "run-prof", 0).size(), 1U);
    EXPECT_EQ(reopened_default.load_events_sync(kOwner, "run-k2", 0).size(), 1U);
    reopened_default.verify_stored_history_sync(kOwner, "run-prof");
    reopened_default.verify_stored_history_sync(kOwner, "run-k2");
    reopened_default.verify_stored_history_sync(kOwner, "run-open");
}

TEST(SqliteV3WriterTest, TwoConnectionsValidatingSameHeadPublishOneConflictOneAppendOneSegmentAndIsolateInFlightReads) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("store.db");
    ShadowHookGuard                            guard(db_path);

    SQLiteProgramTransitionStore store_a(db_path, v3_options());
    SQLiteProgramTransitionStore store_b(db_path, v3_options());
    SQLiteProgramTransitionStore store_r(db_path, v3_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store_a);

    auto start = mv3::first_pub("race-run", mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(start);
    ASSERT_EQ(store_a.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);

    auto branch_a = mv3::next_pub(start, 20);
    mv3::attach_same_generation_lineage(branch_a, *start.run_lineage);
    auto branch_b = mv3::next_pub(start, 21);
    mv3::attach_same_generation_lineage(branch_b, *start.run_lineage);
    ASSERT_NE(branch_a.journal_record.id, branch_b.journal_record.id);

    std::mutex              mu;
    std::condition_variable cv;
    int                     ready = 0;
    bool                    go    = false;

    const auto run_racer = [&](SQLiteProgramTransitionStore& store, const ProgramTransitionPublication& pub) {
        auto*       store_ptr = &store;
        const auto* pub_ptr   = &pub;
        return std::async(std::launch::async, [&, store_ptr, pub_ptr] {
            {
                std::unique_lock lock(mu);
                ++ready;
                cv.notify_all();
                cv.wait(lock, [&] { return go; });
            }
            return store_ptr->compare_publish_sync(kOwner, start.journal_record.id, 1, *pub_ptr);
        });
    };

    auto f1 = run_racer(store_a, branch_a);
    auto f2 = run_racer(store_b, branch_b);
    {
        std::unique_lock lock(mu);
        cv.wait(lock, [&] { return ready == 2; });
        go = true;
        cv.notify_all();
    }
    const ProgramTransitionPublishResult r1 = f1.get();
    const ProgramTransitionPublishResult r2 = f2.get();

    std::vector<ProgramTransitionPublishResult> results{r1, r2};
    const int published_count = static_cast<int>(
        std::count(results.begin(), results.end(), ProgramTransitionPublishResult::Published));
    const int conflict_count = static_cast<int>(
        std::count(results.begin(), results.end(), ProgramTransitionPublishResult::Conflict));
    EXPECT_EQ(published_count, 1);
    EXPECT_EQ(conflict_count, 1);

    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), 2);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM lineage_segment"), 2);
    EXPECT_EQ(query_i64(db, "SELECT sequence FROM run_ref"), 2);

    const std::string winner_head =
        r1 == ProgramTransitionPublishResult::Published ? branch_a.journal_record.id : branch_b.journal_record.id;
    const auto observed_head = store_r.latest_sync(kOwner, "race-run");
    ASSERT_TRUE(observed_head.has_value());
    EXPECT_EQ(observed_head->id, winner_head);

    // Concurrent reads do not observe uncommitted staged rows prior to COMMIT. The follow-up is later than both
    // branches, so it is a valid increment whichever connection published.
    const auto winning_pub = r1 == ProgramTransitionPublishResult::Published ? branch_a : branch_b;
    auto       eff         = mv3::interrupted_effect_pub(winning_pub, 30);
    mv3::attach_same_generation_lineage(eff, *winning_pub.run_lineage);
    bool hook_checked = false;
    SqliteStoreShadowAccess::set_next_before_read_set_check_hook(store_a, [&](sqlite3*) {
        hook_checked = true;
        const auto mid_latest = store_r.latest_sync(kOwner, "race-run");
        ASSERT_TRUE(mid_latest.has_value());
        EXPECT_EQ(mid_latest->id, winner_head);
        EXPECT_TRUE(store_r.load_effects_sync(kOwner, "race-run", 0).empty());
    });
    ASSERT_EQ(store_a.compare_publish_sync(kOwner, winning_pub.journal_record.id, 1, eff),
              ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(hook_checked);
    EXPECT_EQ(store_r.latest_sync(kOwner, "race-run")->id, eff.journal_record.id);
    EXPECT_EQ(store_r.load_effects_sync(kOwner, "race-run", 0).size(), 1U);
}

// The connection that lost a publication to its peer reads the peer's head and publishes on top of it. The same
// follow-up with a timestamp earlier than the peer's head is refused, and the refusal writes nothing.
TEST(SqliteV3WriterTest, ConnectionThatLostToItsPeerPublishesAFollowUpOnThePeerHeadAndIsRefusedOneThatMovesTimeBack) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("store.db");

    SQLiteProgramTransitionStore store_a(db_path, v3_options());
    SQLiteProgramTransitionStore store_b(db_path, v3_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store_a);

    auto start = mv3::first_pub("race-run", mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(start);
    ASSERT_EQ(store_a.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);

    auto branch_a = mv3::next_pub(start, 20);
    mv3::attach_same_generation_lineage(branch_a, *start.run_lineage);
    auto branch_b = mv3::next_pub(start, 21);
    mv3::attach_same_generation_lineage(branch_b, *start.run_lineage);

    ASSERT_EQ(store_b.compare_publish_sync(kOwner, start.journal_record.id, 1, branch_b),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store_a.compare_publish_sync(kOwner, start.journal_record.id, 1, branch_a),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), 2);
    EXPECT_EQ(query_i64(db, "SELECT sequence FROM run_ref"), 2);

    auto earlier = mv3::interrupted_effect_pub(branch_b, 20);
    mv3::attach_same_generation_lineage(earlier, *branch_b.run_lineage);
    EXPECT_EQ(store_a.compare_publish_sync(kOwner, branch_b.journal_record.id, 1, earlier),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), 2);
    EXPECT_EQ(query_i64(db, "SELECT sequence FROM run_ref"), 2);
    EXPECT_TRUE(store_b.load_effects_sync(kOwner, "race-run", 0).empty());

    auto later = mv3::interrupted_effect_pub(branch_b, 30);
    mv3::attach_same_generation_lineage(later, *branch_b.run_lineage);
    ASSERT_EQ(store_a.compare_publish_sync(kOwner, branch_b.journal_record.id, 1, later),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), 3);
    EXPECT_EQ(query_i64(db, "SELECT sequence FROM run_ref"), 3);
    EXPECT_EQ(store_b.latest_sync(kOwner, "race-run")->id, later.journal_record.id);
    EXPECT_EQ(store_b.load_effects_sync(kOwner, "race-run", 0).size(), 1U);
}

TEST(SqliteV3WriterTest, FaultAtEveryStepRollsBackAllTablesPreservesUnreachedFaultsReusesOrdinalsAndRetriesByteIdentical) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("store.db");
    ShadowHookGuard                            guard(db_path);

    {
        SQLiteProgramTransitionStore::Options v2_opts;
        v2_opts.write_format = 2;
        SQLiteProgramTransitionStore init_v2(db_path, v2_opts);
    }

    SQLiteProgramTransitionStore store(db_path, v3_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);

    auto parent = mv3::first_pub("parent", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(parent);
    const std::string empty_digest = digest_all_tables(db);

    const std::array<ProgramTransitionFaultPoint, 8> parent_points = {
        ProgramTransitionFaultPoint::AfterValidate,
        ProgramTransitionFaultPoint::AfterEncode,
        ProgramTransitionFaultPoint::AfterRunSegment,
        ProgramTransitionFaultPoint::AfterLineageSegment,
        ProgramTransitionFaultPoint::AfterIndexRows,
        ProgramTransitionFaultPoint::AfterRunRefMove,
        ProgramTransitionFaultPoint::AfterLineageRefMove,
        ProgramTransitionFaultPoint::BeforeCommit,
    };
    for (const auto point : parent_points) {
        SqliteStoreShadowAccess::arm_v3_fault(store, point);
        try {
            (void)store.compare_publish_sync(kOwner, {}, 1, parent);
            FAIL() << "expected ProgramTransitionInjectedFault";
        } catch (const ProgramTransitionInjectedFault& err) {
            EXPECT_EQ(err.point(), point);
        }
        EXPECT_FALSE(SqliteStoreShadowAccess::has_armed_v3_fault(store));
        EXPECT_NE(sqlite3_get_autocommit(db), 0);
        EXPECT_EQ(digest_all_tables(db), empty_digest);
        EXPECT_EQ(query_i64(db, "SELECT write_format FROM store_header WHERE id = 1"), 2);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM owner"), 0);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run"), 0);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM lineage"), 0);
        EXPECT_FALSE(store.own_head_hint(kOwner, "parent").has_value());
    }

    // An armed fault at a step the write does not reach stays armed after commit.
    SqliteStoreShadowAccess::arm_v3_fault(store, ProgramTransitionFaultPoint::AfterRelationSegment);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(SqliteStoreShadowAccess::has_armed_v3_fault(store));
    SqliteStoreShadowAccess::clear_v3_faults(store);
    EXPECT_EQ(query_i64(db, "SELECT ordinal FROM owner WHERE owner_scope = 'owner-a'"), 1);
    EXPECT_EQ(query_i64(db, "SELECT ordinal FROM run WHERE run_id = 'parent'"), 1);
    EXPECT_EQ(query_i64(db, "SELECT ordinal FROM lineage"), 1);

    // Child spawn publication exercises all 10 v3 fault boundaries (run + lineage + relation + index rows).
    auto child = mv3::first_pub("child-1", mv3::child_grant(), 20, "parent", 1);
    attach_initial_lineage_with_depth(child);
    child.child_relations = ProgramChildRelationPart{};
    child.child_relations->spawn = ProgramChildRelationSpawn{
        "parent", 1, mv3::child_record("child-1", mv3::child_grant(), "parent", 1, ProgramChildState::Dispatched)};
    const std::string after_parent_digest = digest_all_tables(db);

    const std::array<ProgramTransitionFaultPoint, 10> spawn_points = {
        ProgramTransitionFaultPoint::AfterValidate,
        ProgramTransitionFaultPoint::AfterEncode,
        ProgramTransitionFaultPoint::AfterRunSegment,
        ProgramTransitionFaultPoint::AfterLineageSegment,
        ProgramTransitionFaultPoint::AfterRelationSegment,
        ProgramTransitionFaultPoint::AfterIndexRows,
        ProgramTransitionFaultPoint::AfterRunRefMove,
        ProgramTransitionFaultPoint::AfterLineageRefMove,
        ProgramTransitionFaultPoint::AfterRelationRefMove,
        ProgramTransitionFaultPoint::BeforeCommit,
    };
    for (const auto point : spawn_points) {
        SqliteStoreShadowAccess::arm_v3_fault(store, point);
        try {
            (void)store.compare_publish_sync(kOwner, {}, 1, child);
            FAIL() << "expected ProgramTransitionInjectedFault on spawn";
        } catch (const ProgramTransitionInjectedFault& err) {
            EXPECT_EQ(err.point(), point);
        }
        EXPECT_FALSE(SqliteStoreShadowAccess::has_armed_v3_fault(store));
        EXPECT_NE(sqlite3_get_autocommit(db), 0);
        EXPECT_EQ(digest_all_tables(db), after_parent_digest);
    }
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, child), ProgramTransitionPublishResult::Published);

    // Fault on effect publication rolls back effect_id_index cleanly; retry succeeds.
    auto parent_eff = mv3::interrupted_effect_pub(parent);
    mv3::attach_same_generation_lineage(parent_eff, *parent.run_lineage);
    const std::string before_eff_digest = digest_all_tables(db);
    SqliteStoreShadowAccess::arm_v3_fault(store, ProgramTransitionFaultPoint::AfterIndexRows);
    EXPECT_THROW((void)store.compare_publish_sync(kOwner, parent.journal_record.id, 1, parent_eff),
                 ProgramTransitionInjectedFault);
    EXPECT_EQ(digest_all_tables(db), before_eff_digest);
    ASSERT_EQ(store.compare_publish_sync(kOwner, parent.journal_record.id, 1, parent_eff),
              ProgramTransitionPublishResult::Published);

    // Fault on standalone relation insert and takeover rolls back; retry leaves layout identical to fault-free reference.
    const auto rel_x = mv3::child_record("x-rel", mv3::leaf_grant(), "child-1", 2, ProgramChildState::Publishing);
    const std::string before_rel_digest = digest_all_tables(db);
    SqliteStoreShadowAccess::arm_v3_fault(store, ProgramTransitionFaultPoint::AfterRelationRefMove);
    EXPECT_THROW((void)store.insert_child_relation_sync(kOwner, "child-1", 1, rel_x), ProgramTransitionInjectedFault);
    EXPECT_EQ(digest_all_tables(db), before_rel_digest);
    ASSERT_EQ(store.insert_child_relation_sync(kOwner, "child-1", 1, rel_x).status,
              ProgramChildRelationStatus::Applied);

    const std::string before_tk_digest = digest_all_tables(db);
    SqliteStoreShadowAccess::arm_v3_fault(store, ProgramTransitionFaultPoint::AfterRunRefMove);
    EXPECT_THROW((void)store.compare_publish_takeover_sync(kOwner, "parent", parent_eff.journal_record.id, 1),
                 ProgramTransitionInjectedFault);
    EXPECT_EQ(digest_all_tables(db), before_tk_digest);
    ASSERT_EQ(store.compare_publish_takeover_sync(kOwner, "parent", parent_eff.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);

    neograph::graph::test_support::UniqueTempDir ref_dir("neograph-sqlite-v3-writer-ref-");
    SQLiteProgramTransitionStore                 ref_store(ref_dir.file("store.db"), v3_options());
    ASSERT_EQ(ref_store.compare_publish_sync(kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(ref_store.compare_publish_sync(kOwner, {}, 1, child), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(ref_store.compare_publish_sync(kOwner, parent.journal_record.id, 1, parent_eff),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(ref_store.insert_child_relation_sync(kOwner, "child-1", 1, rel_x).status,
              ProgramChildRelationStatus::Applied);
    ASSERT_EQ(ref_store.compare_publish_takeover_sync(kOwner, "parent", parent_eff.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);

    EXPECT_EQ(test_reads_helper::describe_sqlite_v3_layout(db),
              test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(ref_store)));
}

TEST(SqliteV3WriterTest, ZeroRowRefMoveRollsBackAndReevaluatesThroughSharedValidator) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("store.db");
    ShadowHookGuard                            guard(db_path);

    SQLiteProgramTransitionStore store_a(db_path, v3_options());
    SQLiteProgramTransitionStore store_b(db_path, v3_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store_a);

    auto start = mv3::first_pub("run-1", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(start);
    ASSERT_EQ(store_a.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);

    // 1. Forced 0-row CAS rolls back across publish (effect + run + lineage), takeover, and relation writes.
    const auto eff = mv3::interrupted_effect_pub(start);
    {
        auto eff_lin = eff;
        mv3::attach_same_generation_lineage(eff_lin, *start.run_lineage);
        const std::string snap = digest_all_tables(db);
        SqliteStoreShadowAccess::force_next_cas_zero_rows(store_a, true);
        expect_sqlite_stage_refused("forced 0-row CAS on publish", mv3::VerdictKind::RefMismatch, [&] {
            (void)store_a.compare_publish_sync(kOwner, start.journal_record.id, 1, eff_lin);
        });
        SqliteStoreShadowAccess::force_next_cas_zero_rows(store_a, false);
        EXPECT_EQ(digest_all_tables(db), snap);
    }
    {
        const std::string snap = digest_all_tables(db);
        SqliteStoreShadowAccess::force_next_cas_zero_rows(store_a, true);
        expect_sqlite_stage_refused("forced 0-row CAS on takeover", mv3::VerdictKind::RefMismatch, [&] {
            (void)store_a.compare_publish_takeover_sync(kOwner, "run-1", start.journal_record.id, 1);
        });
        SqliteStoreShadowAccess::force_next_cas_zero_rows(store_a, false);
        EXPECT_EQ(digest_all_tables(db), snap);
    }
    {
        const std::string snap = digest_all_tables(db);
        SqliteStoreShadowAccess::force_next_cas_zero_rows(store_a, true);
        expect_sqlite_stage_refused("forced 0-row CAS on relation insert", mv3::VerdictKind::RefMismatch, [&] {
            (void)store_a.insert_child_relation_sync(
                kOwner, "run-1", 1,
                mv3::child_record("c1", mv3::leaf_grant(), "run-1", 1, ProgramChildState::Publishing));
        });
        SqliteStoreShadowAccess::force_next_cas_zero_rows(store_a, false);
        EXPECT_EQ(digest_all_tables(db), snap);
    }

    // Advance run-1 to sequence 2 while keeping it Running so subsequent increment and relation writes proceed.
    auto step2 = mv3::next_pub(start, 20);
    mv3::attach_same_generation_lineage(step2, *start.run_lineage);
    ASSERT_EQ(store_a.compare_publish_sync(kOwner, start.journal_record.id, 1, step2),
              ProgramTransitionPublishResult::Published);

    // 2. run_ref CAS 0 rows when competing publish lands during barrier -> rolls back -> Conflict.
    auto cand1 = mv3::interrupted_effect_pub(step2, 25);
    mv3::attach_same_generation_lineage(cand1, *step2.run_lineage);
    auto cand2 = mv3::next_pub(step2, 26);
    mv3::attach_same_generation_lineage(cand2, *step2.run_lineage);
    bool barrier2_ran = false;
    {
        std::string snap2;
        SqliteStoreShadowAccess::set_next_write_plan_hook(store_a, [&](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.effect_rows.size(), 1U);
            ASSERT_EQ(plan.run_moves.size(), 1U);
            ASSERT_EQ(plan.lineage_moves.size(), 1U);
            shift_plan_segments_and_edges(plan, 4);
            plan.effect_rows[0].run_segment_sequence    = 4;
            plan.run_moves[0].expected                  = mv3::RefTuple{3, 1, cand2.journal_record.id};
            plan.run_moves[0].next.sequence             = 4;
            plan.lineage_moves[0].expected              = mv3::RefTuple{3, std::nullopt, cand2.run_lineage->id()};
            plan.lineage_moves[0].next.sequence         = 4;
        });
        SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(store_a, [&] {
            barrier2_ran = true;
            EXPECT_EQ(store_b.compare_publish_sync(kOwner, step2.journal_record.id, 1, cand2),
                      ProgramTransitionPublishResult::Published);
            snap2 = digest_all_tables(db);
        });
        ZeroRowCasObserver obs2(store_a, [](sqlite3* tx_db) {
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM run_segment"), 4);
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM lineage_segment"), 4);
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM effect_id_index"), 1);
            exec_sql(tx_db, "UPDATE run_ref SET head_id = '" + mv3::digest('e') + "' WHERE sequence = 3;");
            EXPECT_EQ(sqlite3_changes(tx_db), 1);
        });
        EXPECT_EQ(store_a.compare_publish_sync(kOwner, step2.journal_record.id, 1, cand1),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_TRUE(obs2.before_cas_ran);
        EXPECT_GT(obs2.stmts_before_cas, 0U);
        EXPECT_EQ(obs2.run_cas_changes, std::optional<int>{0});
        EXPECT_FALSE(obs2.lineage_cas_changes.has_value());
        EXPECT_NE(sqlite3_get_autocommit(db), 0);
        EXPECT_EQ(SqliteStoreShadowAccess::last_stage_committed(store_a), std::optional<bool>{false});
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), 3);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM lineage_segment"), 3);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM effect_id_index"), 0);
        EXPECT_EQ(digest_all_tables(db), snap2);
    }
    EXPECT_TRUE(barrier2_ran);

    // 3. run_ref CAS 0 rows when identical publish lands during barrier -> rolls back -> AlreadyPresent.
    auto cand3 = mv3::next_pub(cand2, 30);
    mv3::attach_same_generation_lineage(cand3, *cand2.run_lineage);
    {
        const auto owner_ord =
            static_cast<std::uint64_t>(query_i64(db, "SELECT ordinal FROM owner WHERE owner_scope = 'owner-a'"));
        std::string snap3;
        SqliteStoreShadowAccess::set_next_write_plan_hook(store_a, [&](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.run_moves.size(), 1U);
            ASSERT_EQ(plan.lineage_moves.size(), 1U);
            shift_plan_segments_and_edges(plan, 5);
            plan.effect_rows.push_back(mv3::PlannedDigestRow{
                owner_ord, plan.run_moves[0].run,
                SqliteStoreShadowAccess::sha256_bytes("cand3-staged-effect"), 5});
            plan.run_moves[0].expected          = mv3::RefTuple{4, 1, cand3.journal_record.id};
            plan.run_moves[0].next.sequence     = 5;
            plan.lineage_moves[0].expected      = mv3::RefTuple{4, std::nullopt, cand3.run_lineage->id()};
            plan.lineage_moves[0].next.sequence = 5;
        });
        SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(store_a, [&] {
            EXPECT_EQ(store_b.compare_publish_sync(kOwner, cand2.journal_record.id, 1, cand3),
                      ProgramTransitionPublishResult::Published);
            snap3 = digest_all_tables(db);
        });
        ZeroRowCasObserver obs3(store_a, [](sqlite3* tx_db) {
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM run_segment"), 5);
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM lineage_segment"), 5);
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM effect_id_index"), 1);
            exec_sql(tx_db, "UPDATE run_ref SET head_id = '" + mv3::digest('e') + "' WHERE sequence = 4;");
            EXPECT_EQ(sqlite3_changes(tx_db), 1);
        });
        EXPECT_EQ(store_a.compare_publish_sync(kOwner, cand2.journal_record.id, 1, cand3),
                  ProgramTransitionPublishResult::AlreadyPresent);
        EXPECT_TRUE(obs3.before_cas_ran);
        EXPECT_GT(obs3.stmts_before_cas, 0U);
        EXPECT_EQ(obs3.run_cas_changes, std::optional<int>{0});
        EXPECT_FALSE(obs3.lineage_cas_changes.has_value());
        EXPECT_NE(sqlite3_get_autocommit(db), 0);
        EXPECT_EQ(SqliteStoreShadowAccess::last_stage_committed(store_a), std::optional<bool>{false});
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), 4);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM lineage_segment"), 4);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM effect_id_index"), 0);
        EXPECT_EQ(digest_all_tables(db), snap3);
    }

    // 4. lineage_ref CAS 0 rows after run_ref CAS already changed 1 row -> rolls back both and returns Conflict.
    auto cand4a = mv3::interrupted_effect_pub(cand3, 35);
    mv3::attach_same_generation_lineage(cand4a, *cand3.run_lineage);
    auto cand4b = mv3::next_pub(cand3, 36);
    mv3::attach_same_generation_lineage(cand4b, *cand3.run_lineage);

    {
        std::string snap4;
        SqliteStoreShadowAccess::set_next_write_plan_hook(store_a, [&](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.effect_rows.size(), 1U);
            ASSERT_EQ(plan.run_moves.size(), 1U);
            ASSERT_EQ(plan.lineage_moves.size(), 1U);
            shift_plan_segments_and_edges(plan, 6);
            plan.effect_rows[0].run_segment_sequence    = 6;
            plan.run_moves[0].expected                  = mv3::RefTuple{5, 1, cand4b.journal_record.id};
            plan.run_moves[0].next.sequence             = 6;
            plan.lineage_moves[0].expected              = mv3::RefTuple{5, std::nullopt, cand4b.run_lineage->id()};
            plan.lineage_moves[0].next.sequence         = 6;
        });
        SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(store_a, [&] {
            EXPECT_EQ(store_b.compare_publish_sync(kOwner, cand3.journal_record.id, 1, cand4b),
                      ProgramTransitionPublishResult::Published);
            snap4 = digest_all_tables(db);
        });
        ZeroRowCasObserver obs4(store_a, [](sqlite3* tx_db) {
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM run_segment"), 6);
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM lineage_segment"), 6);
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM effect_id_index"), 1);
            exec_sql(tx_db, "UPDATE lineage_ref SET head_id = '" + mv3::digest('e') + "' WHERE sequence = 5;");
            EXPECT_EQ(sqlite3_changes(tx_db), 1);
        });
        EXPECT_EQ(store_a.compare_publish_sync(kOwner, cand3.journal_record.id, 1, cand4a),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_TRUE(obs4.before_cas_ran);
        EXPECT_GT(obs4.stmts_before_cas, 0U);
        EXPECT_EQ(obs4.run_cas_changes, std::optional<int>{1});
        EXPECT_EQ(obs4.lineage_cas_changes, std::optional<int>{0});
        EXPECT_NE(sqlite3_get_autocommit(db), 0);
        EXPECT_EQ(SqliteStoreShadowAccess::last_stage_committed(store_a), std::optional<bool>{false});
        EXPECT_EQ(store_a.latest_sync(kOwner, "run-1")->id, cand4b.journal_record.id);
        EXPECT_EQ(query_i64(db, "SELECT sequence FROM run_ref"), 5);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), 5);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM lineage_segment"), 5);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM effect_id_index"), 0);
        EXPECT_EQ(digest_all_tables(db), snap4);
    }

    // 5. relation_ref CAS 0 rows -> rolls back relation_segment & child_index -> RowVersionMismatch.
    const auto c1 = mv3::child_record("c1", mv3::leaf_grant(), "run-1", 1, ProgramChildState::Publishing);
    const auto ins = store_a.insert_child_relation_sync(kOwner, "run-1", 1, c1);
    ASSERT_EQ(ins.status, ProgramChildRelationStatus::Applied);
    auto c1_disp_a  = c1;
    c1_disp_a.state = ProgramChildState::Dispatched;
    auto c1_disp_b  = c1;
    c1_disp_b.state = ProgramChildState::Dispatched;

    {
        std::string snap5;
        SqliteStoreShadowAccess::set_next_write_plan_hook(store_a, [](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.segments.size(), 1U);
            ASSERT_EQ(plan.child_rows.size(), 1U);
            ASSERT_EQ(plan.relation_moves.size(), 1U);
            const std::string b_rel_head               = plan.relation_moves[0].next.head_id;
            shift_plan_segments_and_edges(plan, 3);
            plan.child_rows[0].relation_segment_sequence = 3;
            plan.relation_moves[0].expected            = mv3::RefTuple{2, std::nullopt, b_rel_head};
            plan.relation_moves[0].next.sequence       = 3;
        });
        SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(store_a, [&] {
            const auto r = store_b.update_child_relation_sync(kOwner, "run-1", 1, 1, c1_disp_b);
            EXPECT_EQ(r.status, ProgramChildRelationStatus::Applied);
            snap5 = digest_all_tables(db);
        });
        ZeroRowCasObserver obs5(store_a, [](sqlite3* tx_db) {
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM relation_segment"), 3);
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM child_index"), 3);
            exec_sql(tx_db, "UPDATE relation_ref SET head_id = '" + mv3::digest('d') + "' WHERE sequence = 2;");
            EXPECT_EQ(sqlite3_changes(tx_db), 1);
        });
        const auto rel_conflict = store_a.update_child_relation_sync(kOwner, "run-1", 1, 1, c1_disp_a);
        EXPECT_EQ(rel_conflict.status, ProgramChildRelationStatus::Refused);
        EXPECT_EQ(rel_conflict.refusal, ProgramChildRelationRefusal::RowVersionMismatch);
        EXPECT_TRUE(obs5.before_cas_ran);
        EXPECT_GT(obs5.stmts_before_cas, 0U);
        EXPECT_EQ(obs5.relation_cas_changes, std::optional<int>{0});
        EXPECT_NE(sqlite3_get_autocommit(db), 0);
        EXPECT_EQ(SqliteStoreShadowAccess::last_stage_committed(store_a), std::optional<bool>{false});
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM relation_segment"), 2);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM child_index"), 2);
        EXPECT_EQ(digest_all_tables(db), snap5);
    }
}

TEST(SqliteV3WriterTest, AlreadyPresentPrefilterChecksJournalIdThenFullPublicationBytesWithoutWriting) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("store.db");
    ShadowHookGuard                            guard(db_path);

    SQLiteProgramTransitionStore store(db_path, v3_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);

    const auto start = mv3::first_pub("run-1", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    const auto step2 = mv3::next_pub(start, 20);
    ASSERT_EQ(store.compare_publish_sync(kOwner, start.journal_record.id, 1, step2),
              ProgramTransitionPublishResult::Published);
    const std::string snap = digest_all_tables(db);

    // Exact retry short-circuits before AfterValidate and stages nothing.
    SqliteStoreShadowAccess::arm_v3_fault(store, ProgramTransitionFaultPoint::AfterValidate);
    EXPECT_EQ(store.compare_publish_sync(kOwner, start.journal_record.id, 1, step2),
              ProgramTransitionPublishResult::AlreadyPresent);
    EXPECT_TRUE(SqliteStoreShadowAccess::has_armed_v3_fault(store));
    SqliteStoreShadowAccess::clear_v3_faults(store);
    EXPECT_EQ(digest_all_tables(db), snap);

    // Same journal_record.id but different canonical publication bytes (added hook outbox entry) is refused as Conflict.
    auto forged                = step2;
    forged.hook_outbox_entries = {pending_hook_for_run("run-1")};
    ASSERT_EQ(forged.journal_record.id, step2.journal_record.id);
    ASSERT_NE(forged.serialize_canonical(), step2.serialize_canonical());
    ASSERT_TRUE(tr::prepare_transition(kOwner, start.journal_record.id, 1, forged, nullptr, nullptr, nullptr, nullptr)
                    .has_value());
    EXPECT_EQ(store.compare_publish_sync(kOwner, start.journal_record.id, 1, forged),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(digest_all_tables(db), snap);
}

TEST(SqliteV3WriterTest, WriteFormat3SeedsStreamsWithExistingV2HeadsAcrossAllWriteCalls) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("store.db");
    ShadowHookGuard                            guard(db_path);

    auto v2_pub = mv3::first_pub("v2-pub", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(v2_pub);
    auto v2_take = mv3::first_pub("v2-take", mv3::solo_budget(), 11);
    auto v2_rel  = mv3::first_pub("v2-rel", mv3::parent_budget(), 12);
    auto v2_sp   = mv3::first_pub("v2-spawn-par", mv3::parent_budget(), 13);
    auto v2_fork = mv3::first_pub("v2-fork-src", mv3::parent_budget(), 14);
    mv3::attach_initial_lineage(v2_fork);
    auto v2_fork_int = mv3::interrupted_effect_pub(v2_fork, 15);
    mv3::attach_same_generation_lineage(v2_fork_int, *v2_fork.run_lineage);
    {
        SQLiteProgramTransitionStore::Options v2_opts;
        v2_opts.write_format = 2;
        SQLiteProgramTransitionStore v2_store(db_path, v2_opts);
        for (const auto& pub : {v2_pub, v2_take, v2_rel, v2_sp, v2_fork}) {
            ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, pub),
                      ProgramTransitionPublishResult::Published);
        }
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, v2_fork.journal_record.id, 1, v2_fork_int),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.insert_child_relation_sync(
                      kOwner, "v2-rel", 1,
                      mv3::child_record("v2-child", mv3::leaf_grant(), "v2-rel", 1, ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v2_store.insert_child_relation_sync(
                      kOwner, "v2-spawn-par", 1,
                      mv3::child_record("v2-sp-child", mv3::leaf_grant(), "v2-spawn-par", 1,
                                        ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
    }

    SQLiteProgramTransitionStore v3_store(db_path, v3_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(v3_store);

    auto next_pub = mv3::next_pub(v2_pub, 20);
    mv3::attach_same_generation_lineage(next_pub, *v2_pub.run_lineage);
    ASSERT_EQ(v3_store.compare_publish_sync(kOwner, v2_pub.journal_record.id, 1, next_pub),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(v3_store.compare_publish_takeover_sync(kOwner, "v2-take", v2_take.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(v3_store.insert_child_relation_sync(
                  kOwner, "v2-rel", 1,
                  mv3::child_record("v2-child-2", mv3::leaf_grant(), "v2-rel", 1, ProgramChildState::Publishing))
                  .status,
              ProgramChildRelationStatus::Applied);
    ASSERT_EQ(v3_store.update_child_relation_sync(
                  kOwner, "v2-rel", 1, 1,
                  mv3::child_record("v2-child", mv3::leaf_grant(), "v2-rel", 1, ProgramChildState::Dispatched))
                  .status,
              ProgramChildRelationStatus::Applied);

    // Brand-new child spawning under a pure v2 parent relation stream seeds that parent's relation stream.
    auto spawn_child = mv3::first_pub("v3-child", mv3::child_grant(), 25, "v2-spawn-par", 1);
    spawn_child.child_relations       = ProgramChildRelationPart{};
    spawn_child.child_relations->spawn = ProgramChildRelationSpawn{
        "v2-spawn-par", 1,
        mv3::child_record("v3-child", mv3::child_grant(), "v2-spawn-par", 1, ProgramChildState::Dispatched)};
    ASSERT_EQ(v3_store.compare_publish_sync(kOwner, {}, 1, spawn_child),
              ProgramTransitionPublishResult::Published);

    // Brand-new fork touching an existing pure v2 lineage seeds that lineage stream.
    auto fork_v3 = mv3::first_pub("v3-fork", mv3::leaf_grant(), 30);
    attach_fork_for_source(fork_v3, *v2_fork_int.run_lineage, "v2-fork-src");
    ASSERT_EQ(v3_store.compare_publish_sync(kOwner, {}, 1, fork_v3),
              ProgramTransitionPublishResult::Published);

    EXPECT_NE(sqlite3_get_autocommit(db), 0);

    // Independent v3 streams write and read cleanly alongside seeded and pure v2 streams.
    const auto pure = mv3::first_pub("pure-v3", mv3::solo_budget(), 35);
    ASSERT_EQ(v3_store.compare_publish_sync(kOwner, {}, 1, pure), ProgramTransitionPublishResult::Published);
    EXPECT_EQ(v3_store.load_sync(kOwner, "v2-pub")->journal_head(), next_pub.journal_record.id);
    EXPECT_EQ(v3_store.load_sync(kOwner, "v2-take")->continuation().fence, 2U);
    EXPECT_EQ(v3_store.load_child_relations_sync(kOwner, "v2-rel", false).size(), 2U);
    EXPECT_EQ(v3_store.load_child_relations_sync(kOwner, "v2-spawn-par", false).size(), 2U);
    EXPECT_EQ(v3_store.load_lineage_sync(kOwner, v2_fork.run_lineage->lineage_id())->active_generation(),
              fork_v3.fork_source_lineage->active_generation());
    EXPECT_EQ(v3_store.load_generation_sync(kOwner, v2_fork.run_lineage->lineage_id(), 1)->generation(), 1U);
    EXPECT_EQ(v3_store.load_sync(kOwner, "pure-v3")->journal_head(), pure.journal_record.id);
}

TEST(SqliteV3WriterTest, KeptReleasedReplacedAndTakeoverEndedLeasesMatchMemoryColumnsAndEntries) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("store.db");
    ShadowHookGuard                            guard(db_path);
    mv3::ScopedSimulatedClock                  clock;

    SqliteStoreShadowAccess::set_next_open_configuration_hook(db_path, [](record_v3::Configuration& cfg) {
        cfg.restart_frame_k = 2;
    });
    SQLiteProgramTransitionStore store(db_path, v3_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);

    const auto count_lease_entries = [&](std::string_view run_id) -> std::size_t {
        const SqliteV3Codec      codec(db, mv3::config_with_k(2), false);
        const SqliteLayoutSource source(db);
        const auto               owner = source.find_owner(kOwner);
        if (!owner) return 0;
        const auto run = source.find_run(*owner, run_id);
        if (!run) return 0;
        std::size_t n = 0;
        mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
            for (const auto& entry : mv3::replay_v3_run_stream(scoped_layout, codec.env(), *run)) {
                if (entry.lease.has_value()) ++n;
            }
        });
        return n;
    };

    auto start = mv3::with_run_data(mv3::first_pub("run-lease", mv3::solo_budget(), 10),
                                    [](ProgramRunRecordData& d) {
                                        d.recorded_binding_set_fingerprint = mv3::digest('4');
                                    });
    const auto lease1 = mv3::lease_for(start, mv3::digest('6'));
    ASSERT_EQ(store.compare_publish_execution_sync(kOwner, {}, 1, start, std::nullopt, lease1),
              ProgramTransitionPublishResult::Published);

    ProgramTransitionPublication prev = start;
    for (std::uint64_t n = 1; n <= 6; ++n) {
        const auto keep = mv3::keep_pub(prev, 20 + static_cast<std::int64_t>(n), n);
        ASSERT_EQ(store.compare_publish_execution_sync(kOwner, prev.journal_record.id, 1, keep, lease1, lease1),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(query_opt_text(db, "SELECT lease_id FROM run_ref WHERE run_ordinal = "
                                     "(SELECT ordinal FROM run WHERE run_id = 'run-lease')"),
                  std::optional<std::string>(lease1.id()));
        EXPECT_EQ(query_opt_i64(db, "SELECT lease_segment_sequence FROM run_ref WHERE run_ordinal = "
                                    "(SELECT ordinal FROM run WHERE run_id = 'run-lease')"),
                  std::optional<std::int64_t>(1));
        prev = keep;
    }
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment WHERE run_ordinal = "
                            "(SELECT ordinal FROM run WHERE run_id = 'run-lease')"),
              7);
    EXPECT_EQ(count_lease_entries("run-lease"), 1U);

    auto repl = mv3::with_run_data(mv3::next_pub(prev, 100),
                                   [](ProgramRunRecordData& d) { d.event_sequence = 2; });
    repl.events = {mv3::make_event("run-lease", 2, ProgramEventKind::Started,
                                   ProgramStartedEvent{mv3::solo_budget()}, 100, 1)};
    const auto lease2 = mv3::lease_for(repl, mv3::digest('7'));
    ASSERT_EQ(store.compare_publish_execution_sync(kOwner, prev.journal_record.id, 1, repl, lease1, lease2),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(query_opt_text(db, "SELECT lease_id FROM run_ref WHERE run_ordinal = "
                                 "(SELECT ordinal FROM run WHERE run_id = 'run-lease')"),
              std::optional<std::string>(lease2.id()));
    EXPECT_EQ(query_opt_i64(db, "SELECT lease_segment_sequence FROM run_ref WHERE run_ordinal = "
                                "(SELECT ordinal FROM run WHERE run_id = 'run-lease')"),
              std::optional<std::int64_t>(8));
    EXPECT_EQ(count_lease_entries("run-lease"), 2U);

    // Takeover without the held lease fails; takeover naming lease2 clears both lease columns.
    EXPECT_EQ(store.compare_publish_takeover_sync(kOwner, "run-lease", repl.journal_record.id, 1),
              ProgramTransitionPublishResult::Conflict);
    ASSERT_EQ(store.compare_publish_takeover_execution_sync(kOwner, "run-lease", repl.journal_record.id, 1, lease2),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(query_opt_text(db, "SELECT lease_id FROM run_ref WHERE run_ordinal = "
                                    "(SELECT ordinal FROM run WHERE run_id = 'run-lease')")
                     .has_value());
    EXPECT_FALSE(query_opt_i64(db, "SELECT lease_segment_sequence FROM run_ref WHERE run_ordinal = "
                                   "(SELECT ordinal FROM run WHERE run_id = 'run-lease')")
                     .has_value());
    EXPECT_FALSE(store.load_execution_lease_sync(kOwner, "run-lease").has_value());

    // Second run acquires lease on increment 2, keeps it across a frame boundary, and releases it.
    const auto lr = mv3::kept_lease_run("run-rel-lease");
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, lr.start), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_execution_sync(
                  kOwner, lr.start.journal_record.id, 1, lr.second, std::nullopt, lr.lease_second),
              ProgramTransitionPublishResult::Published);
    prev = lr.second;
    for (std::uint64_t n = 1; n <= 3; ++n) {
        const auto keep = mv3::keep_pub(prev, 30 + static_cast<std::int64_t>(n), n);
        ASSERT_EQ(store.compare_publish_execution_sync(
                      kOwner, prev.journal_record.id, 1, keep, lr.lease_second, lr.lease_second),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(query_opt_i64(db, "SELECT lease_segment_sequence FROM run_ref WHERE run_ordinal = "
                                    "(SELECT ordinal FROM run WHERE run_id = 'run-rel-lease')"),
                  std::optional<std::int64_t>(2));
        prev = keep;
    }
    EXPECT_EQ(count_lease_entries("run-rel-lease"), 1U);
    ASSERT_EQ(store.compare_publish_execution_sync(
                  kOwner, prev.journal_record.id, 1, mv3::next_pub(prev, 200), lr.lease_second, std::nullopt),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(query_opt_text(db, "SELECT lease_id FROM run_ref WHERE run_ordinal = "
                                    "(SELECT ordinal FROM run WHERE run_id = 'run-rel-lease')")
                     .has_value());
    EXPECT_FALSE(query_opt_i64(db, "SELECT lease_segment_sequence FROM run_ref WHERE run_ordinal = "
                                   "(SELECT ordinal FROM run WHERE run_id = 'run-rel-lease')")
                     .has_value());
    EXPECT_FALSE(store.load_execution_lease_sync(kOwner, "run-rel-lease").has_value());
}

TEST(SqliteV3WriterTest, SqliteBusySqliteFullAndFailedCommitRaiseRuntimeErrorAndLeaveFileUnchanged) {
    // 1. SQLITE_BUSY on BEGIN IMMEDIATE and SQLITE_FULL mid-write leave the WAL store intact and retryable.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("busy-full.db");
        ShadowHookGuard                            guard(db_path);

        SQLiteProgramTransitionStore store(db_path, v3_options());
        sqlite3*                     db    = SqliteStoreShadowAccess::database_handle(store);
        const auto                   start = mv3::first_pub("run-1", mv3::solo_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
        const std::string snap_after_start = digest_all_tables(db);

        ASSERT_EQ(sqlite3_busy_timeout(db, 0), SQLITE_OK);
        sqlite3* blocker = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &blocker, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
        exec_sql(blocker, "BEGIN IMMEDIATE;");

        const auto step2 = mv3::next_pub(start, 20);
        EXPECT_THROW((void)store.compare_publish_sync(kOwner, start.journal_record.id, 1, step2), std::runtime_error);
        EXPECT_NE(sqlite3_get_autocommit(db), 0);

        exec_sql(blocker, "ROLLBACK;");
        sqlite3_close(blocker);
        EXPECT_EQ(digest_all_tables(db), snap_after_start);
        ASSERT_EQ(store.compare_publish_sync(kOwner, start.journal_record.id, 1, step2),
                  ProgramTransitionPublishResult::Published);

        // Enforce SQLITE_FULL with PRAGMA max_page_count matching current page_count on a large payload write.
        const std::string  snap_after_step2 = digest_all_tables(db);
        const std::int64_t pages            = query_i64(db, "PRAGMA page_count;");
        ASSERT_GT(pages, 0);
        ASSERT_EQ(query_i64(db, "PRAGMA max_page_count = " + std::to_string(pages) + ";"), pages);

        auto big_step     = mv3::next_pub(step2, 30);
        big_step.commands = {ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            1, mv3::digest('2'), 1,
            JavaScriptCommand::call_core("journal:golden", "main",
                                         neograph::json{{"payload", std::string(65536, 'p')}}),
            mv3::digest('8'), std::nullopt})};
        EXPECT_THROW((void)store.compare_publish_sync(kOwner, step2.journal_record.id, 1, big_step),
                     std::runtime_error);
        EXPECT_NE(sqlite3_get_autocommit(db), 0);

        ASSERT_EQ(query_i64(db, "PRAGMA max_page_count = 2147483646;"), 2147483646);
        EXPECT_EQ(digest_all_tables(db), snap_after_step2);
        ASSERT_EQ(store.compare_publish_sync(kOwner, step2.journal_record.id, 1, big_step),
                  ProgramTransitionPublishResult::Published);
    }

    // 2. Failed COMMIT (blocked from promoting RESERVED -> EXCLUSIVE by a reader SHARED lock in Rollback mode)
    //    throws std::runtime_error and rolls back cleanly without partial state.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("commit-fail.db");
        ShadowHookGuard                            guard(db_path);

        SQLiteProgramTransitionStore::Options opts = v3_options();
        opts.journal_mode                          = SQLiteProgramTransitionStore::JournalMode::Rollback;
        SQLiteProgramTransitionStore store(db_path, opts);
        sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);

        const auto start = mv3::first_pub("run-1", mv3::solo_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
        const std::string snap = digest_all_tables(db);
        ASSERT_EQ(sqlite3_busy_timeout(db, 0), SQLITE_OK);

        sqlite3* reader = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &reader, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
        exec_sql(reader, "BEGIN;");
        sqlite3_stmt* rstmt = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(reader, "SELECT write_format FROM store_header WHERE id = 1", -1, &rstmt, nullptr),
                  SQLITE_OK);
        ASSERT_EQ(sqlite3_step(rstmt), SQLITE_ROW);

        const auto step2 = mv3::next_pub(start, 20);
        EXPECT_THROW((void)store.compare_publish_sync(kOwner, start.journal_record.id, 1, step2), std::runtime_error);
        EXPECT_NE(sqlite3_get_autocommit(db), 0);

        sqlite3_finalize(rstmt);
        exec_sql(reader, "ROLLBACK;");
        sqlite3_close(reader);

        EXPECT_EQ(digest_all_tables(db), snap);
        ASSERT_EQ(store.compare_publish_sync(kOwner, start.journal_record.id, 1, step2),
                  ProgramTransitionPublishResult::Published);
    }
}

TEST(SqliteV3WriterTest, StageInvariantsRunBeforeCommitRefuseWithTypedVerdictAndLeaveTablesUnchanged) {
    const auto expect_stage_refused = [](std::string_view label, sqlite3* db, const std::string& snap, auto&& fn,
                                         auto&& check_verdict) {
        bool threw_typed = false;
        try {
            fn();
            ADD_FAILURE() << label << ": expected SqliteStageRefused, but call succeeded";
        } catch (const SqliteStageRefused& err) {
            threw_typed = true;
            EXPECT_EQ(err.reason(), SqliteV3ErrorReason::StageRefused) << label;
            check_verdict(err.verdict());
        } catch (const std::exception& err) {
            ADD_FAILURE() << label << ": expected SqliteStageRefused, caught: " << err.what();
        }
        EXPECT_TRUE(threw_typed) << label;
        EXPECT_NE(sqlite3_get_autocommit(db), 0) << label;
        if (threw_typed) {
            EXPECT_EQ(digest_all_tables(db), snap) << label;
        }
    };

    // (a) Sequence gap is refused before commit with NotDense even when the ref predicate passes.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("gap.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store);

        const auto start = mv3::first_pub("run-1", mv3::solo_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
        const std::string snap  = digest_all_tables(db);
        const auto        step2 = mv3::next_pub(start, 20);

        SqliteStoreShadowAccess::set_next_write_plan_hook(store, [](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.segments.size(), 1U);
            ASSERT_EQ(plan.run_moves.size(), 1U);
            ASSERT_TRUE(plan.run_moves[0].expected.has_value());
            plan.segments[0].key.sequence   = 3;
            plan.run_moves[0].next.sequence = 3;
        });
        expect_stage_refused(
            "sequence gap", db, snap,
            [&] { (void)store.compare_publish_sync(kOwner, start.journal_record.id, 1, step2); },
            [](const mv3::StageVerdict& verdict) {
                EXPECT_EQ(verdict.kind, mv3::VerdictKind::NotDense);
                EXPECT_EQ(verdict.expected_sequence, 2U);
                EXPECT_EQ(verdict.segment, (record_v3::SegmentKey{record_v3::StreamKind::Run, 1, 3}));
            });
    }

    // (b1) Digest index row naming an older segment rather than the staged append is refused with DanglingIndexRow.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("dangling-effect.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store);

        const auto start = mv3::first_pub("run-1", mv3::solo_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
        const std::string snap = digest_all_tables(db);
        const auto        eff  = mv3::interrupted_effect_pub(start);

        SqliteStoreShadowAccess::set_next_write_plan_hook(store, [](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.segments.size(), 1U);
            ASSERT_EQ(plan.effect_rows.size(), 1U);
            plan.effect_rows[0].run_segment_sequence = 1;
        });
        expect_stage_refused(
            "dangling effect index row", db, snap,
            [&] { (void)store.compare_publish_sync(kOwner, start.journal_record.id, 1, eff); },
            [](const mv3::StageVerdict& verdict) {
                EXPECT_EQ(verdict.kind, mv3::VerdictKind::DanglingIndexRow);
                EXPECT_EQ(verdict.index, mv3::IndexKind::EffectId);
            });
    }

    // (b2) Relation segment carrying a child without a staged child index row is refused with DanglingIndexRow.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("dangling-child.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store);

        auto parent = mv3::first_pub("parent", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(parent);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);
        const std::string snap = digest_all_tables(db);

        SqliteStoreShadowAccess::set_next_write_plan_hook(store, [](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.segments.size(), 1U);
            ASSERT_TRUE(plan.segments[0].columns.child_run_ordinal.has_value());
            ASSERT_EQ(plan.child_rows.size(), 1U);
            plan.child_rows.clear();
        });
        expect_stage_refused(
            "dangling child index row", db, snap,
            [&] {
                (void)store.insert_child_relation_sync(
                    kOwner, "parent", 1,
                    mv3::child_record("c1", mv3::leaf_grant(), "parent", 1, ProgramChildState::Publishing));
            },
            [](const mv3::StageVerdict& verdict) {
                EXPECT_EQ(verdict.kind, mv3::VerdictKind::DanglingIndexRow);
                EXPECT_EQ(verdict.index, mv3::IndexKind::Child);
            });
    }

    // (c) Segment listing a peer outside the current transaction is refused with BadPeer.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("bad-peer.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store);

        auto parent = mv3::first_pub("parent", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(parent);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.insert_child_relation_sync(
                      kOwner, "parent", 1,
                      mv3::child_record("c1", mv3::leaf_grant(), "parent", 1, ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
        const std::string snap = digest_all_tables(db);

        auto step2 = mv3::next_pub(parent, 20);
        mv3::attach_same_generation_lineage(step2, *parent.run_lineage);
        SqliteStoreShadowAccess::set_next_write_plan_hook(store, [](mv3::WritePlan& plan) {
            auto run_seg = std::find_if(plan.segments.begin(), plan.segments.end(), [](const mv3::PlannedSegment& s) {
                return s.key.kind == record_v3::StreamKind::Run;
            });
            ASSERT_NE(run_seg, plan.segments.end());
            run_seg->columns.peers.push_back(record_v3::TransactionPeer{record_v3::StreamKind::Relation, 1, 1});
        });
        expect_stage_refused(
            "peer outside transaction", db, snap,
            [&] { (void)store.compare_publish_sync(kOwner, parent.journal_record.id, 1, step2); },
            [](const mv3::StageVerdict& verdict) {
                EXPECT_EQ(verdict.kind, mv3::VerdictKind::BadPeer);
                EXPECT_EQ(verdict.segment, (record_v3::SegmentKey{record_v3::StreamKind::Run, 1, 2}));
            });
    }

    // (d) Appended segment sequence disagreeing with its ref move is refused with AppendRefMismatch.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("append-ref-mismatch.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store);

        const auto start = mv3::first_pub("run-1", mv3::solo_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
        const std::string snap = digest_all_tables(db);

        SqliteStoreShadowAccess::set_next_write_plan_hook(store, [](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.segments.size(), 1U);
            ASSERT_EQ(plan.segments[0].key.sequence, 2U);
            ASSERT_EQ(plan.run_moves.size(), 1U);
            plan.run_moves[0].next.sequence = 1;
        });
        expect_stage_refused(
            "append ref mismatch", db, snap,
            [&] { (void)store.compare_publish_takeover_sync(kOwner, "run-1", start.journal_record.id, 1); },
            [](const mv3::StageVerdict& verdict) {
                EXPECT_EQ(verdict.kind, mv3::VerdictKind::AppendRefMismatch);
                EXPECT_EQ(verdict.segment, (record_v3::SegmentKey{record_v3::StreamKind::Run, 1, 2}));
            });
    }
}

TEST(SqliteV3WriterTest, WriteNeverDefaultsProfileIdWhenConfiguredWriteProfileMissingAfterReload) {
    const auto expect_profile_mismatch_refusal = [](std::string_view label, sqlite3* db, const std::string& snap_before,
                                                    auto&& fn) {
        bool threw_typed = false;
        try {
            fn();
            ADD_FAILURE() << label << ": expected SqliteV3Error(CodecProfileMismatch), but call succeeded";
        } catch (const SqliteV3Error& err) {
            threw_typed = true;
            EXPECT_EQ(err.reason(), SqliteV3ErrorReason::CodecProfileMismatch) << label << ": " << err.what();
        } catch (const std::exception& err) {
            ADD_FAILURE() << label << ": expected SqliteV3Error(CodecProfileMismatch), caught: " << err.what();
        }
        EXPECT_TRUE(threw_typed) << label;
        EXPECT_NE(sqlite3_get_autocommit(db), 0) << label;
        EXPECT_EQ(digest_all_tables(db), snap_before) << label;
    };

    // 1. Default write profile (k=8) missing after reload (row 0 holds valid k=4): all write paths refuse cleanly
    //    and never stamp a segment with profile_id = 0.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("missing-default-profile.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store);

        auto parent = mv3::first_pub("parent", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(parent);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);

        exec_sql(db, "UPDATE codec_profile SET restart_frame_k = 4 WHERE profile_id = 0;");
        const std::string snap = digest_all_tables(db);

        const auto fresh_run = mv3::first_pub("fresh-run", mv3::solo_budget(), 15);
        auto       step2     = mv3::next_pub(parent, 20);
        mv3::attach_same_generation_lineage(step2, *parent.run_lineage);
        const auto child_rec =
            mv3::child_record("child-1", mv3::leaf_grant(), "parent", 1, ProgramChildState::Publishing);

        expect_profile_mismatch_refusal("fresh publication", db, snap, [&] {
            (void)store.compare_publish_sync(kOwner, {}, 1, fresh_run);
        });
        expect_profile_mismatch_refusal("increment publication", db, snap, [&] {
            (void)store.compare_publish_sync(kOwner, parent.journal_record.id, 1, step2);
        });
        expect_profile_mismatch_refusal("takeover", db, snap, [&] {
            (void)store.compare_publish_takeover_sync(kOwner, "parent", parent.journal_record.id, 1);
        });
        expect_profile_mismatch_refusal("relation write", db, snap, [&] {
            (void)store.insert_child_relation_sync(kOwner, "parent", 1, child_rec);
        });

        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), 1);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM relation_segment"), 0);
    }

    // 2. Non-default write profile (k=2) missing after reload (table holds only k=8 at row 0): write refuses rather than
    //    defaulting to profile_id = 0.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("missing-k2-profile.db");
        ShadowHookGuard                            guard(db_path);
        {
            SQLiteProgramTransitionStore init(db_path, v3_options());
        }
        {
            sqlite3* raw = nullptr;
            ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            exec_sql(raw, "UPDATE codec_profile SET restart_frame_k = 2 WHERE profile_id = 0;");
            sqlite3_close(raw);
        }

        SqliteStoreShadowAccess::set_next_open_configuration_hook(db_path, [](record_v3::Configuration& cfg) {
            cfg.restart_frame_k = 2;
        });
        SQLiteProgramTransitionStore store_k2(db_path, v3_options());
        sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store_k2);

        exec_sql(db, "UPDATE codec_profile SET restart_frame_k = 8 WHERE profile_id = 0;");
        const std::string snap = digest_all_tables(db);

        expect_profile_mismatch_refusal("k2 publication missing k2 row", db, snap, [&] {
            (void)store_k2.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("k2-run", mv3::solo_budget(), 10));
        });
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), 0);
    }

    // 3. Direct SqliteV3Codec with register_write_profile = false for an uninterned profile still serves V3Reader via
    //    env(), while write_profile_id() and write_env() refuse instead of returning 0.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("reader-only-codec.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store);

        const auto parent = mv3::first_pub("parent", mv3::parent_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);

        SqliteV3Codec      reader_only_codec(db, mv3::config_with_k(2), false);
        SqliteLayoutSource source(db);
        const mv3::V3Reader reader(reader_only_codec.env(), source);
        const auto          latest = reader.latest(kOwner, "parent");
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->id, parent.journal_record.id);

        const std::string snap = digest_all_tables(db);
        expect_profile_mismatch_refusal("direct codec write_profile_id", db, snap, [&] {
            (void)reader_only_codec.write_profile_id();
        });
        expect_profile_mismatch_refusal("direct codec write_env", db, snap, [&] {
            (void)reader_only_codec.write_env();
        });
    }
}

namespace {

class CallbackCommitAction final : public mv3::CommitAction {
public:
    CallbackCommitAction(sqlite3* db, const SqliteStage* stage, bool& ran, int& autocommit, bool& committed)
        : db_(db), stage_(stage), ran_(ran), autocommit_(autocommit), committed_(committed) {}

    void run() const noexcept override {
        ran_        = true;
        autocommit_ = sqlite3_get_autocommit(db_);
        committed_  = stage_->committed();
    }

private:
    sqlite3*           db_;
    const SqliteStage* stage_;
    bool&              ran_;
    int&               autocommit_;
    bool&              committed_;
};

struct InsertCounter {
    int count = 0;
};

int count_inserts_authorizer(void* user_data, int action_code, const char*, const char*, const char*, const char*) {
    if (action_code == SQLITE_INSERT) {
        ++static_cast<InsertCounter*>(user_data)->count;
    }
    return SQLITE_OK;
}

int deny_rollback_authorizer(void* user_data, int action_code, const char* arg1, const char*, const char*,
                             const char*) {
    const auto* deny = static_cast<const bool*>(user_data);
    if (*deny && action_code == SQLITE_TRANSACTION && arg1 && std::string_view(arg1) == "ROLLBACK") {
        return SQLITE_DENY;
    }
    return SQLITE_OK;
}

class ScopedAuthorizer final {
public:
    ScopedAuthorizer(sqlite3* db, int (*fn)(void*, int, const char*, const char*, const char*, const char*), void* ctx)
        : db_(db) {
        sqlite3_set_authorizer(db_, fn, ctx);
    }
    ~ScopedAuthorizer() { clear(); }
    void clear() noexcept {
        if (db_) {
            sqlite3_set_authorizer(db_, nullptr, nullptr);
            db_ = nullptr;
        }
    }
    ScopedAuthorizer(const ScopedAuthorizer&)            = delete;
    ScopedAuthorizer& operator=(const ScopedAuthorizer&) = delete;

private:
    sqlite3* db_ = nullptr;
};

}  // namespace

TEST(SqliteV3WriterTest, StoreOwnedTransactionMarksStageCommittedAndRunsActionsOnlyAfterCommitSucceeds) {
    // 1. Successful store-owned write marks stage committed and runs after_commit actions only after COMMIT.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("store-commit-ok.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store);

        bool action_ran          = false;
        int  autocommit_in_cb    = 0;
        bool committed_in_cb     = false;
        SqliteStoreShadowAccess::set_next_stage_hook(store, [&](SqliteStage& stage) {
            EXPECT_FALSE(stage.committed());
            stage.after_commit(std::make_shared<CallbackCommitAction>(
                db, &stage, action_ran, autocommit_in_cb, committed_in_cb));
        });

        const auto start = mv3::first_pub("run-1", mv3::solo_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
        EXPECT_TRUE(action_ran);
        EXPECT_NE(autocommit_in_cb, 0);
        EXPECT_TRUE(committed_in_cb);
        EXPECT_EQ(SqliteStoreShadowAccess::last_stage_committed(store), std::optional<bool>(true));
    }

    // 2. Failed COMMIT in Rollback mode leaves stage uncommitted and runs no after_commit action.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("store-commit-fail.db");
        ShadowHookGuard                            guard(db_path);
        auto                                       opts = v3_options();
        opts.journal_mode                               = SQLiteProgramTransitionStore::JournalMode::Rollback;
        SQLiteProgramTransitionStore store(db_path, opts);
        sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);

        const auto start = mv3::first_pub("run-1", mv3::solo_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
        const std::string snap = digest_all_tables(db);
        ASSERT_EQ(sqlite3_busy_timeout(db, 0), SQLITE_OK);

        sqlite3* reader = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &reader, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
        exec_sql(reader, "BEGIN;");
        sqlite3_stmt* rstmt = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(reader, "SELECT write_format FROM store_header WHERE id = 1", -1, &rstmt, nullptr),
                  SQLITE_OK);
        ASSERT_EQ(sqlite3_step(rstmt), SQLITE_ROW);

        bool action_ran       = false;
        int  autocommit_in_cb = 0;
        bool committed_in_cb  = false;
        SqliteStoreShadowAccess::set_next_stage_hook(store, [&](SqliteStage& stage) {
            stage.after_commit(std::make_shared<CallbackCommitAction>(
                db, &stage, action_ran, autocommit_in_cb, committed_in_cb));
        });

        const auto step2 = mv3::next_pub(start, 20);
        EXPECT_THROW((void)store.compare_publish_sync(kOwner, start.journal_record.id, 1, step2), std::runtime_error);

        sqlite3_finalize(rstmt);
        exec_sql(reader, "ROLLBACK;");
        sqlite3_close(reader);

        EXPECT_FALSE(action_ran);
        EXPECT_EQ(SqliteStoreShadowAccess::last_stage_committed(store), std::optional<bool>(false));
        EXPECT_NE(sqlite3_get_autocommit(db), 0);
        EXPECT_EQ(digest_all_tables(db), snap);
    }
}

TEST(SqliteV3WriterTest, CallerOwnedTransactionRollsBackFailedRefMoveInsideCommitStageWithoutCallerRollback) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("caller-tx-rollback.db");
    ShadowHookGuard                            guard(db_path);

    SQLiteProgramTransitionStore store(db_path, v3_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);

    auto start = mv3::first_pub("run-1", mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(start);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    const std::string snap = digest_all_tables(db);

    const auto takeover = tr::prepare_takeover(
        kOwner, "run-1", start.journal_record.id, 1, start.run_record, start.journal_record, start.run_lineage);
    ASSERT_TRUE(takeover.has_value());

    exec_sql(db, "BEGIN IMMEDIATE;");
    const SqliteV3Codec      codec(db, mv3::config_with_k(8), false);
    const SqliteLayoutSource source(db);
    SqliteStage              stage(db);
    const auto               plan = mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
        return mv3::plan_v3_takeover(
            stage, scoped_layout, codec.write_env(),
            mv3::TakeoverWrite{kOwner, start.journal_record.id, 1, *takeover, nullptr});
    });
    mv3::apply_v3_write_plan(stage, plan);

    SqliteWriteOptions opts;
    opts.manage_transaction = false;
    opts.rely_on_sql_cas    = true;
    opts.before_cas         = [](sqlite3* tx_db) { exec_sql(tx_db, "UPDATE run_ref SET fence = 99 WHERE run_ordinal = 1;"); };

    const auto res = commit_sqlite_stage(db, stage, opts);
    EXPECT_FALSE(res.ok());
    EXPECT_EQ(res.verdict.kind, mv3::VerdictKind::RefMismatch);
    EXPECT_FALSE(stage.committed());
    // Caller did NOT call ROLLBACK; commit_sqlite_stage must have rolled back the transaction itself.
    EXPECT_NE(sqlite3_get_autocommit(db), 0);
    EXPECT_EQ(digest_all_tables(db), snap);
}

TEST(SqliteV3WriterTest, SqlTransactionGuardEnforcesActiveStateAndMarksInactiveOnlyAfterRollbackSucceeds) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("tx-guard.db");
    sqlite3*                                   db      = nullptr;
    ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr), SQLITE_OK);
    struct DbCloser {
        sqlite3* handle;
        ~DbCloser() {
            if (handle) sqlite3_close(handle);
        }
    } closer{db};
    exec_sql(db, "CREATE TABLE probe (id INTEGER PRIMARY KEY);");

    // (c1) Failed rollback() keeps guard active so destructor still rolls back cleanly.
    {
        bool deny_rollback = true;
        {
            SqlTransactionGuard guard(db, true);
            EXPECT_TRUE(guard.active());
            exec_sql(db, "INSERT INTO probe(id) VALUES(1);");
            ScopedAuthorizer auth(db, deny_rollback_authorizer, &deny_rollback);
            EXPECT_THROW(guard.rollback(), std::runtime_error);
            EXPECT_TRUE(guard.active());
            EXPECT_EQ(sqlite3_get_autocommit(db), 0);
            auth.clear();
        }
        EXPECT_NE(sqlite3_get_autocommit(db), 0);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM probe"), 0);
    }

    // (c2) Explicit retry of rollback() after a failed rollback() succeeds and marks inactive.
    {
        bool                deny_rollback = true;
        SqlTransactionGuard guard(db, true);
        exec_sql(db, "INSERT INTO probe(id) VALUES(2);");
        ScopedAuthorizer auth(db, deny_rollback_authorizer, &deny_rollback);
        EXPECT_THROW(guard.rollback(), std::runtime_error);
        EXPECT_TRUE(guard.active());
        auth.clear();
        EXPECT_NO_THROW(guard.rollback());
        EXPECT_FALSE(guard.active());
        EXPECT_NE(sqlite3_get_autocommit(db), 0);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM probe"), 0);
    }

    // (d) commit() / rollback() / begin_immediate() on inactive or active guard throw typed SqliteV3Error reasons.
    {
        SqlTransactionGuard g_rolled_back(db, true);
        g_rolled_back.rollback();
        expect_sqlite_v3_error("commit after rollback", SqliteV3ErrorReason::TransactionNotActive,
                               [&] { g_rolled_back.commit(); });
        expect_sqlite_v3_error("rollback after rollback", SqliteV3ErrorReason::TransactionNotActive,
                               [&] { g_rolled_back.rollback(); });

        SqlTransactionGuard g_committed(db, true);
        g_committed.commit();
        expect_sqlite_v3_error("commit after commit", SqliteV3ErrorReason::TransactionNotActive,
                               [&] { g_committed.commit(); });
        expect_sqlite_v3_error("rollback after commit", SqliteV3ErrorReason::TransactionNotActive,
                               [&] { g_committed.rollback(); });

        SqlTransactionGuard g_unmanaged(db, false);
        expect_sqlite_v3_error("commit on unmanaged guard", SqliteV3ErrorReason::TransactionNotActive,
                               [&] { g_unmanaged.commit(); });
        expect_sqlite_v3_error("rollback on unmanaged guard", SqliteV3ErrorReason::TransactionNotActive,
                               [&] { g_unmanaged.rollback(); });

        SqlTransactionGuard g_active(db, true);
        expect_sqlite_v3_error("begin_immediate while active", SqliteV3ErrorReason::TransactionAlreadyActive,
                               [&] { g_active.begin_immediate(); });
        g_active.rollback();
    }
}

TEST(SqliteV3WriterTest, NonRefMismatchStageFailuresSurfaceAsTypedVerdictAndErrorWithoutUntypedExceptions) {
    // 1. Default SqliteWriteOptions (rely_on_sql_cas = false) converts constraint conflicts to typed StageVerdict.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("default-cas-conflict.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store);

        auto start = mv3::first_pub("run-1", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(start);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
        const std::string snap = digest_all_tables(db);

        auto eff = mv3::interrupted_effect_pub(start);
        mv3::attach_same_generation_lineage(eff, *start.run_lineage);
        const auto bytes_eff = tr::prepare_transition(
            kOwner, start.journal_record.id, 1, eff, nullptr, nullptr, nullptr, nullptr);
        ASSERT_TRUE(bytes_eff.has_value());
        const tr::TransitionRequest req_eff{
            kOwner, start.journal_record.id, 1, eff, *bytes_eff, nullptr, nullptr, nullptr, nullptr, true};
        tr::TransitionPlan tx_plan;
        tx_plan.run_lineage_recorded = true;
        tx_plan.lineage_head_exists  = true;
        tx_plan.own_relation_read    = tr::TransitionPlan::RelationHeadRead{std::nullopt};

        const SqliteV3Codec      codec(db, mv3::config_with_k(8), false);
        const SqliteLayoutSource source(db);
        SqliteStage              stage(db);
        const auto               plan = mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
            return mv3::plan_v3_publication(
                stage, scoped_layout, codec.write_env(),
                mv3::PublicationWrite{req_eff, tx_plan, std::nullopt, std::nullopt});
        });
        mv3::apply_v3_write_plan(stage, plan);

        SqliteWriteOptions opts;
        ASSERT_FALSE(opts.rely_on_sql_cas);
        opts.on_step = [&](SqliteWriteStep step) {
            if (step == SqliteWriteStep::AfterRunSegment) {
                sqlite3_stmt* stmt = nullptr;
                const char*   sql =
                    "INSERT INTO effect_id_index (owner_ordinal, run_ordinal, digest, sequence) "
                    "VALUES (1, 1, ?1, 1);";
                ASSERT_EQ(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr), SQLITE_OK);
                const std::string dig = mv3::index_digest(eff.effects.at(0).effect().effect_id());
                ASSERT_EQ(plan.effect_rows.size(), 1U);
                ASSERT_EQ(dig, plan.effect_rows.at(0).digest);
                ASSERT_EQ(sqlite3_bind_blob(stmt, 1, dig.data(), static_cast<int>(dig.size()), SQLITE_TRANSIENT),
                          SQLITE_OK);
                ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
                sqlite3_finalize(stmt);
            }
        };

        std::optional<SqliteCommitResult> res;
        EXPECT_NO_THROW(res = commit_sqlite_stage(db, stage, opts));
        ASSERT_TRUE(res.has_value());
        EXPECT_FALSE(res->ok());
        EXPECT_EQ(res->verdict.kind, mv3::VerdictKind::UniqueKeyTaken);
        EXPECT_EQ(res->verdict.index, mv3::IndexKind::EffectId);
        EXPECT_FALSE(res->verdict.detail.empty());
        EXPECT_NE(sqlite3_get_autocommit(db), 0);
        EXPECT_EQ(digest_all_tables(db), snap);
    }

    // 2. Store write path surfaces OrdinalKeyTaken and UniqueKeyTaken as typed SqliteStageRefused (not untyped).
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("store-typed-stage-refused.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store_a(db_path, v3_options());
        SQLiteProgramTransitionStore               store_b(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store_a);

        auto parent = mv3::first_pub("parent", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(parent);
        ASSERT_EQ(store_a.compare_publish_sync(kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);

        auto eff = mv3::interrupted_effect_pub(parent);
        mv3::attach_same_generation_lineage(eff, *parent.run_lineage);
        SqliteStoreShadowAccess::set_next_write_plan_hook(store_a, [](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.effect_rows.size(), 1U);
            plan.effect_rows.push_back(plan.effect_rows[0]);
        });
        const std::string snap_eff = digest_all_tables(db);
        expect_sqlite_stage_refused("store duplicate effect key", mv3::VerdictKind::UniqueKeyTaken, [&] {
            (void)store_a.compare_publish_sync(kOwner, parent.journal_record.id, 1, eff);
        });
        EXPECT_EQ(digest_all_tables(db), snap_eff);

        const auto child_pub = mv3::first_pub("child-race", mv3::leaf_grant(), 20, "parent", 1);
        SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(store_a, [&] {
            EXPECT_EQ(store_b.compare_publish_sync(kOwner, {}, 1, child_pub), ProgramTransitionPublishResult::Published);
        });
        expect_sqlite_stage_refused("store child ordinal key taken", mv3::VerdictKind::OrdinalKeyTaken, [&] {
            (void)store_a.insert_child_relation_sync(
                kOwner, "parent", 1,
                mv3::child_record("child-race", mv3::leaf_grant(), "parent", 1, ProgramChildState::Publishing));
        });
    }
}

TEST(SqliteV3WriterTest, OutOfRangeIntegersMaxNextOrdinalAndOversizedBindingsRefuseWithTypedErrorBeforeAnyInsert) {
    constexpr auto kMaxI64 = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    constexpr auto kOverI32 = static_cast<std::size_t>(std::numeric_limits<int>::max()) + 1ULL;

    // 1. Sequence > INT64_MAX and ordinal > INT64_MAX refuse with IntegerOutOfRange before any INSERT.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("int-range.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store);

        const std::string snap = digest_all_tables(db);
        SqliteStoreShadowAccess::set_next_write_plan_hook(store, [&](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.segments.size(), 1U);
            ASSERT_EQ(plan.run_moves.size(), 1U);
            plan.segments[0].key.sequence   = kMaxI64 + 1ULL;
            plan.run_moves[0].next.sequence = kMaxI64 + 1ULL;
        });
        InsertCounter    inserts;
        ScopedAuthorizer auth(db, count_inserts_authorizer, &inserts);
        expect_sqlite_v3_error("sequence > INT64_MAX", SqliteV3ErrorReason::IntegerOutOfRange, [&] {
            (void)store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("run-seq", mv3::solo_budget(), 10));
        });
        auth.clear();
        EXPECT_EQ(inserts.count, 0);
        EXPECT_EQ(digest_all_tables(db), snap);

        SqliteStage direct_stage(db);
        expect_sqlite_v3_error("run_ordinal owner > INT64_MAX", SqliteV3ErrorReason::IntegerOutOfRange, [&] {
            (void)direct_stage.run_ordinal(kMaxI64 + 1ULL, "run-ord");
        });
    }

    // 2. Takeover at expected_fence == INT64_MAX overflows next fence BEFORE any INSERT.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("fence-overflow.db");
        ShadowHookGuard                            guard(db_path);

        const auto start = mv3::first_pub("run-max-fence", mv3::solo_budget(), 10);
        auto       jcont = start.journal_record.continuation;
        jcont.fence      = kMaxI64;
        const auto journal_at_max = ProgramJournalRecord::create({
            start.journal_record.id, start.journal_record.run_id, start.journal_record.program_version_id,
            start.journal_record.bundle_id, 2, jcont, start.journal_record.remaining_budget,
            start.journal_record.inflight_reservation, start.journal_record.core_checkpoint,
            start.journal_record.timestamp_ms});
        const auto run_at_max =
            mv3::with_run_data(ProgramTransitionPublication(start), [&](ProgramRunRecordData& d) {
                d.continuation.fence = kMaxI64;
                d.journal_head       = journal_at_max.id;
            }).run_record;
        {
            SQLiteProgramTransitionStore setup_store(db_path, v3_options());
            ASSERT_EQ(setup_store.compare_publish_sync(kOwner, {}, 1, start),
                      ProgramTransitionPublishResult::Published);
            sqlite3*                 setup_db = SqliteStoreShadowAccess::database_handle(setup_store);
            const SqliteV3Codec      codec(setup_db, mv3::config_with_k(8), false);
            const SqliteLayoutSource source(setup_db);
            SqliteStage              stage(setup_db);
            const tr::TakeoverPublication tk_at_max{run_at_max, journal_at_max, std::nullopt};
            const auto plan = mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
                return mv3::plan_v3_takeover(
                    stage, scoped_layout, codec.write_env(),
                    mv3::TakeoverWrite{kOwner, start.journal_record.id, 1, tk_at_max, nullptr});
            });
            mv3::apply_v3_write_plan(stage, plan);
            const auto setup_res = commit_sqlite_stage(setup_db, stage);
            ASSERT_TRUE(setup_res.ok());
        }

        SQLiteProgramTransitionStore store(db_path, v3_options());
        sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);
        const auto                   loaded_max = store.load_sync(kOwner, "run-max-fence");
        ASSERT_TRUE(loaded_max.has_value());
        ASSERT_EQ(loaded_max->continuation().fence, kMaxI64);

        const std::string snap = digest_all_tables(db);
        InsertCounter     inserts;
        ScopedAuthorizer  auth(db, count_inserts_authorizer, &inserts);
        expect_sqlite_v3_error("takeover fence overflow", SqliteV3ErrorReason::IntegerOutOfRange, [&] {
            (void)store.compare_publish_takeover_sync(kOwner, "run-max-fence", journal_at_max.id, kMaxI64);
        });
        auth.clear();
        EXPECT_EQ(inserts.count, 0);
        EXPECT_NE(sqlite3_get_autocommit(db), 0);
        EXPECT_EQ(digest_all_tables(db), snap);
    }

    // 3. MAX(ordinal) == INT64_MAX reports next_ordinal = INT64_MAX + 1, lets existing runs proceed, and refuses new run.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("max-ordinal.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store);

        const auto start = mv3::first_pub("run-1", mv3::solo_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
        exec_sql(db, "INSERT INTO run(ordinal, owner_ordinal, run_id) VALUES(9223372036854775807, 1, 'sentinel-max');");

        const SqliteLayoutSource source(db);
        EXPECT_EQ(source.next_ordinal(mv3::OrdinalSpace::Run), kMaxI64 + 1ULL);

        const auto step2 = mv3::next_pub(start, 20);
        ASSERT_EQ(store.compare_publish_sync(kOwner, start.journal_record.id, 1, step2),
                  ProgramTransitionPublishResult::Published);

        const std::string snap = digest_all_tables(db);
        InsertCounter     inserts;
        ScopedAuthorizer  auth(db, count_inserts_authorizer, &inserts);
        expect_sqlite_v3_error("new run at INT64_MAX ordinal limit", SqliteV3ErrorReason::IntegerOutOfRange, [&] {
            (void)store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("run-overflow", mv3::solo_budget(), 30));
        });
        auth.clear();
        EXPECT_EQ(inserts.count, 0);
        EXPECT_EQ(digest_all_tables(db), snap);
    }

    // 4. Oversized blob (> INT_MAX) and oversized text (> INT_MAX) refuse with BindLengthExceeded before any INSERT.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("oversized-bind.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store);

        const std::string snap = digest_all_tables(db);
        {
            std::string big_body(kOverI32, 'b');
            SqliteStoreShadowAccess::set_next_write_plan_hook(store, [&](mv3::WritePlan& plan) {
                ASSERT_EQ(plan.segments.size(), 1U);
                plan.segments[0].segment.body = std::move(big_body);
            });
            InsertCounter    inserts;
            ScopedAuthorizer auth(db, count_inserts_authorizer, &inserts);
            expect_sqlite_v3_error("oversized segment body blob", SqliteV3ErrorReason::BindLengthExceeded, [&] {
                (void)store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("run-big-blob", mv3::solo_budget(), 10));
            });
            auth.clear();
            EXPECT_EQ(inserts.count, 0);
            EXPECT_EQ(digest_all_tables(db), snap);
        }
        {
            std::string big_lease_id(kOverI32, 'l');
            SqliteStoreShadowAccess::set_next_write_plan_hook(store, [&](mv3::WritePlan& plan) {
                ASSERT_EQ(plan.run_moves.size(), 1U);
                plan.run_moves[0].next.lease_id               = std::move(big_lease_id);
                plan.run_moves[0].next.lease_segment_sequence = 1;
            });
            InsertCounter    inserts;
            ScopedAuthorizer auth(db, count_inserts_authorizer, &inserts);
            expect_sqlite_v3_error("oversized lease_id text", SqliteV3ErrorReason::BindLengthExceeded, [&] {
                (void)store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("run-big-text", mv3::solo_budget(), 10));
            });
            auth.clear();
            EXPECT_EQ(inserts.count, 0);
            EXPECT_EQ(digest_all_tables(db), snap);
        }
    }
}

TEST(SqliteV3WriterTest, StoreHooksAreIsolatedPerStoreInstanceAndDatabasePath) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          path1 = dir.file("s1.db");
    const std::string                          path2 = dir.file("s2.db");
    ShadowHookGuard                            guard1(path1);
    ShadowHookGuard                            guard2(path2);

    SQLiteProgramTransitionStore store1(path1, v3_options());
    SQLiteProgramTransitionStore store2(path2, v3_options());

    bool        s1_plan_fired = false;
    std::size_t s1_obs_count  = 0;
    SqliteStoreShadowAccess::set_next_write_plan_hook(store1, [&](mv3::WritePlan&) { s1_plan_fired = true; });
    SqliteStoreShadowAccess::force_next_cas_zero_rows(store1, true);
    SqliteStoreShadowAccess::set_lock_order_observer(
        store1, [&](const SqliteStoreShadowAccess::LockedRefObservation&) { ++s1_obs_count; });

    // store2 writes unaffected by hooks armed on store1.
    ASSERT_EQ(store2.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("run-2", mv3::solo_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(s1_plan_fired);
    EXPECT_EQ(s1_obs_count, 0U);

    // store1 consumes its own armed observer, write plan hook, and forced 0-row CAS.
    expect_sqlite_stage_refused("store1 forced zero-row CAS", mv3::VerdictKind::RefMismatch, [&] {
        (void)store1.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("run-1", mv3::solo_budget(), 10));
    });
    SqliteStoreShadowAccess::clear_lock_order_observer(store1);
    SqliteStoreShadowAccess::force_next_cas_zero_rows(store1, false);
    EXPECT_TRUE(s1_plan_fired);
    EXPECT_GT(s1_obs_count, 0U);

    // Open hooks are scoped per database path.
    const std::string path_a = dir.file("open-a.db");
    const std::string path_b = dir.file("open-b.db");
    const std::string path_c = dir.file("open-c.db");
    ShadowHookGuard   guard_a(path_a);
    ShadowHookGuard   guard_b(path_b);
    ShadowHookGuard   guard_c(path_c);

    SqliteStoreShadowAccess::set_next_open_configuration_hook(path_a, [](record_v3::Configuration& cfg) {
        cfg.restart_frame_k = 2;
    });
    SqliteStoreShadowAccess::set_next_open_pragma_hook(path_c, [](sqlite3* raw_db) {
        exec_sql(raw_db, "PRAGMA foreign_keys = OFF;");
    });

    SQLiteProgramTransitionStore store_b(path_b, v3_options());
    sqlite3*                     db_b = SqliteStoreShadowAccess::database_handle(store_b);
    EXPECT_EQ(query_i64(db_b, "SELECT restart_frame_k FROM codec_profile WHERE profile_id = 0"), 8);

    SQLiteProgramTransitionStore store_a(path_a, v3_options());
    sqlite3*                     db_a = SqliteStoreShadowAccess::database_handle(store_a);
    EXPECT_EQ(query_i64(db_a, "SELECT restart_frame_k FROM codec_profile WHERE profile_id = 0"), 2);

    expect_sqlite_v3_error("path_c foreign_keys off", SqliteV3ErrorReason::ForeignKeysOff, [&] {
        SQLiteProgramTransitionStore store_c(path_c, v3_options());
    });
}

TEST(SqliteV3WriterTest, WriteFormat2RefusesStreamsWithExistingV3RefsAndSingleStreamV3Layouts) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("store.db");
    ShadowHookGuard                            guard(db_path);

    auto       v3_parent = mv3::first_pub("v3-parent", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(v3_parent);
    const auto v3_leased = mv3::first_pub("v3-leased", mv3::solo_budget(), 10);
    const auto lease1    = mv3::lease_for(v3_leased, mv3::digest('6'));
    {
        SQLiteProgramTransitionStore v3_store(db_path, v3_options());
        ASSERT_EQ(v3_store.compare_publish_sync(kOwner, {}, 1, v3_parent),
                  ProgramTransitionPublishResult::Published);
        const auto rel = v3_store.insert_child_relation_sync(
            kOwner, "v3-parent", 1,
            mv3::child_record("v3-child", mv3::leaf_grant(), "v3-parent", 1, ProgramChildState::Publishing));
        ASSERT_EQ(rel.status, ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v3_store.compare_publish_execution_sync(kOwner, {}, 1, v3_leased, std::nullopt, lease1),
                  ProgramTransitionPublishResult::Published);
    }

    SQLiteProgramTransitionStore::Options v2_opts;
    v2_opts.write_format = 2;
    SQLiteProgramTransitionStore v2_store(db_path, v2_opts);
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(v2_store);

    // Format-2 baseline runs without v2 lineage or relation heads.
    const auto run_lin_only = mv3::first_pub("run-lineage-only", mv3::solo_budget(), 10);
    ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, run_lin_only),
              ProgramTransitionPublishResult::Published);
    const auto run_rel_only = mv3::first_pub("run-relation-only", mv3::parent_budget(), 10);
    ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, run_rel_only),
              ProgramTransitionPublishResult::Published);

    SqliteV3Codec      codec(db, mv3::config_with_k(8), false);
    SqliteLayoutSource source(db);

    const auto write_lineage_only_v3_stream = [&](const std::string& run_id, bool link_run_ordinal) {
        auto pub = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(pub);
        pub.run_generation.reset();
        const std::string           pub_bytes = pub.serialize_canonical();
        const tr::TransitionRequest req{kOwner, {}, 1, pub, pub_bytes, nullptr, nullptr, nullptr, nullptr, false};
        tr::TransitionPlan          tplan;
        tplan.own_relation_read = tr::TransitionPlan::RelationHeadRead{std::nullopt};
        const mv3::PublicationWrite pw{req, tplan, std::nullopt, std::nullopt};

        SqliteStage    stage(db);
        mv3::WritePlan wp = mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
            return mv3::plan_v3_publication(stage, scoped_layout, codec.write_env(), pw);
        });
        wp.segments.erase(
            std::remove_if(wp.segments.begin(), wp.segments.end(),
                           [](const mv3::PlannedSegment& seg) {
                               return seg.key.kind != record_v3::StreamKind::Lineage;
                           }),
            wp.segments.end());
        for (auto& seg : wp.segments) {
            seg.columns.generation_ordinal.reset();
            seg.columns.peers.clear();
        }
        wp.run_moves.clear();
        wp.effect_rows.clear();
        wp.capsule_rows.clear();
        wp.synthesis_rows.clear();
        wp.generation_rows.clear();
        wp.child_rows.clear();
        wp.relation_moves.clear();
        wp.read_refs.clear();
        wp.edges.clear();
        if (!link_run_ordinal) {
            wp.run_lineages.clear();
        }
        mv3::apply_v3_write_plan(stage, wp);
        const auto res = commit_sqlite_stage(db, stage);
        ASSERT_TRUE(res.ok()) << res.verdict.detail;
    };

    const auto write_relation_only_v3_stream = [&](const std::string& parent_run_id, const std::string& child_id) {
        RunBudget permanent = mv3::leaf_grant();
        permanent.max_concurrency  = 0;
        permanent.max_child_depth  = 0;
        permanent.max_node_retries = std::nullopt;
        const auto row = ProgramChildRelation::create(ProgramChildRelationData{
            std::string(kOwner), parent_run_id, 0,
            mv3::child_record(child_id, mv3::leaf_grant(), parent_run_id, 1, ProgramChildState::Publishing), 1});
        const auto head = ProgramChildRelationHead::create(ProgramChildRelationHeadData{
            std::string(kOwner), parent_run_id, 1, 1, 1, permanent, false, ""});
        const mv3::RelationWrite rw{kOwner, row, head, std::nullopt, std::nullopt};
        SqliteStage              stage(db);
        const mv3::WritePlan     wp = mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
            return mv3::plan_v3_relation(stage, scoped_layout, codec.write_env(), rw);
        });
        mv3::apply_v3_write_plan(stage, wp);
        const auto res = commit_sqlite_stage(db, stage);
        ASSERT_TRUE(res.ok()) << res.verdict.detail;
    };

    // (a) v2 run + v3 lineage ref alone (with run->lineage link)
    write_lineage_only_v3_stream("run-lineage-only", true);
    EXPECT_EQ(route_run_stream(db, source, kOwner, "run-lineage-only"), SqliteStreamLayout::V2);
    EXPECT_EQ(route_relation_stream(db, source, kOwner, "run-lineage-only"), SqliteStreamLayout::Absent);
    EXPECT_EQ(route_lineage_stream(db, source, kOwner, program_run_lineage_id(kOwner, "run-lineage-only")),
              SqliteStreamLayout::V3);

    // (b) absent run + v3 lineage ref alone (no run->lineage link)
    write_lineage_only_v3_stream("fresh-lineage-only", false);
    EXPECT_EQ(route_run_stream(db, source, kOwner, "fresh-lineage-only"), SqliteStreamLayout::Absent);
    EXPECT_EQ(route_relation_stream(db, source, kOwner, "fresh-lineage-only"), SqliteStreamLayout::Absent);
    EXPECT_EQ(route_lineage_stream(db, source, kOwner, program_run_lineage_id(kOwner, "fresh-lineage-only")),
              SqliteStreamLayout::V3);

    // (c) v2 run + v3 relation ref alone
    write_relation_only_v3_stream("run-relation-only", "rel-only-child");
    EXPECT_EQ(route_run_stream(db, source, kOwner, "run-relation-only"), SqliteStreamLayout::V2);
    EXPECT_EQ(route_lineage_stream(db, source, kOwner, program_run_lineage_id(kOwner, "run-relation-only")),
              SqliteStreamLayout::Absent);
    EXPECT_EQ(route_relation_stream(db, source, kOwner, "run-relation-only"), SqliteStreamLayout::V3);

    // (d) absent run + v3 relation ref alone
    write_relation_only_v3_stream("fresh-relation-only", "fresh-rel-child");
    EXPECT_EQ(route_run_stream(db, source, kOwner, "fresh-relation-only"), SqliteStreamLayout::Absent);
    EXPECT_EQ(route_lineage_stream(db, source, kOwner, program_run_lineage_id(kOwner, "fresh-relation-only")),
              SqliteStreamLayout::Absent);
    EXPECT_EQ(route_relation_stream(db, source, kOwner, "fresh-relation-only"), SqliteStreamLayout::V3);

    const std::string digest_before = digest_all_tables(db);
    const auto expect_v2_refused = [&](std::string_view label, auto&& fn) {
        const std::string snap_call = digest_all_tables(db);
        expect_sqlite_v3_error(label, SqliteV3ErrorReason::V3StreamUnderWriteFormat2, fn);
        EXPECT_NE(sqlite3_get_autocommit(db), 0) << label;
        EXPECT_EQ(digest_all_tables(db), snap_call) << label;
    };

    // 1. Format-2 takeovers against v3 streams (full v3, leased v3, and v2 run with v3-only lineage).
    expect_v2_refused("takeover on v3-parent", [&] {
        (void)v2_store.compare_publish_takeover_sync(kOwner, "v3-parent", v3_parent.journal_record.id, 1);
    });
    expect_v2_refused("execution takeover on v3-leased", [&] {
        (void)v2_store.compare_publish_takeover_execution_sync(
            kOwner, "v3-leased", v3_leased.journal_record.id, 1, lease1);
    });
    expect_v2_refused("takeover on v2 run whose lineage stream alone is v3", [&] {
        (void)v2_store.compare_publish_takeover_sync(kOwner, "run-lineage-only", run_lin_only.journal_record.id, 1);
    });

    // 2. Format-2 relation inserts and updates against streams with v3 refs.
    expect_v2_refused("insert_child_relation on v3-parent", [&] {
        (void)v2_store.insert_child_relation_sync(
            kOwner, "v3-parent", 1,
            mv3::child_record("v3-child-2", mv3::leaf_grant(), "v3-parent", 1, ProgramChildState::Publishing));
    });
    expect_v2_refused("insert_child_relation on run-relation-only", [&] {
        (void)v2_store.insert_child_relation_sync(
            kOwner, "run-relation-only", 1,
            mv3::child_record("rel-only-child-2", mv3::leaf_grant(), "run-relation-only", 1,
                              ProgramChildState::Publishing));
    });
    expect_v2_refused("update_child_relation on v3-parent", [&] {
        (void)v2_store.update_child_relation_sync(
            kOwner, "v3-parent", 1, 1,
            mv3::child_record("v3-child", mv3::leaf_grant(), "v3-parent", 1, ProgramChildState::Dispatched));
    });
    expect_v2_refused("update_child_relation on run-relation-only", [&] {
        (void)v2_store.update_child_relation_sync(
            kOwner, "run-relation-only", 1, 1,
            mv3::child_record("rel-only-child", mv3::leaf_grant(), "run-relation-only", 1,
                              ProgramChildState::Dispatched));
    });

    // 3. Format-2 publications against a run whose lineage stream alone is v3.
    expect_v2_refused("publish without run_lineage on v2 run whose lineage stream alone is v3", [&] {
        (void)v2_store.compare_publish_sync(
            kOwner, run_lin_only.journal_record.id, 1, mv3::next_pub(run_lin_only, 20));
    });
    {
        auto with_lin = mv3::next_pub(run_lin_only, 21);
        mv3::attach_initial_lineage(with_lin);
        expect_v2_refused("publish with run_lineage on v2 run whose lineage stream alone is v3", [&] {
            (void)v2_store.compare_publish_sync(kOwner, run_lin_only.journal_record.id, 1, with_lin);
        });
    }
    expect_v2_refused("initial publish without run_lineage against v3-only lineage stream", [&] {
        (void)v2_store.compare_publish_sync(
            kOwner, {}, 1, mv3::first_pub("fresh-lineage-only", mv3::solo_budget(), 10));
    });
    {
        auto fresh_with_lin = mv3::first_pub("fresh-lineage-only", mv3::solo_budget(), 11);
        mv3::attach_initial_lineage(fresh_with_lin);
        expect_v2_refused("initial publish with run_lineage against v3-only lineage stream", [&] {
            (void)v2_store.compare_publish_sync(kOwner, {}, 1, fresh_with_lin);
        });
    }

    // 4. Format-2 publications against a run whose relation stream alone is v3.
    expect_v2_refused("publish on v2 run whose relation stream alone is v3", [&] {
        (void)v2_store.compare_publish_sync(
            kOwner, run_rel_only.journal_record.id, 1, mv3::next_pub(run_rel_only, 20));
    });
    expect_v2_refused("initial publish against v3-only relation stream", [&] {
        (void)v2_store.compare_publish_sync(
            kOwner, {}, 1, mv3::first_pub("fresh-relation-only", mv3::parent_budget(), 10));
    });
    EXPECT_EQ(digest_all_tables(db), digest_before);
}

TEST(SqliteV3WriterTest, FailedCommitPreservesRunRecordCacheOwnHeadHintsAndCodecProfileState) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("commit-fail-state.db");
    ShadowHookGuard                            guard(db_path);

    SQLiteProgramTransitionStore::Options opts = v3_options();
    opts.journal_mode                          = SQLiteProgramTransitionStore::JournalMode::Rollback;
    opts.run_record_cache_capacity             = 1;
    opts.own_head_hint_capacity                = 4;

    SQLiteProgramTransitionStore store(db_path, opts);
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);

    auto start_own = mv3::first_pub("run-own", mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(start_own);
    auto step_own = mv3::next_pub(start_own, 20);
    mv3::attach_same_generation_lineage(step_own, *start_own.run_lineage);
    step_own.commands = {mv3::command_for("run-own", 1)};
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, start_own), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(kOwner, start_own.journal_record.id, 1, step_own),
              ProgramTransitionPublishResult::Published);

    // Seed the capacity-1 run record cache with "run-own" before external connection adds profile_id = 1.
    ASSERT_TRUE(store.load_sync(kOwner, "run-own").has_value());

    auto start_ext = mv3::first_pub("run-ext", mv3::parent_budget(), 15);
    mv3::attach_initial_lineage(start_ext);
    {
        SQLiteProgramTransitionStore ext_store(db_path, opts);
        ASSERT_EQ(ext_store.compare_publish_sync(kOwner, {}, 1, start_ext),
                  ProgramTransitionPublishResult::Published);
        SqliteStoreShadowAccess::reconfigure_write_codec(ext_store, mv3::config_with_k(2), true);
    }

    const auto assert_hint_matches = [](std::string_view                           label,
                                        const std::optional<ProgramOwnHeadHint>& actual,
                                        const std::optional<ProgramOwnHeadHint>& expected) {
        ASSERT_EQ(actual.has_value(), expected.has_value()) << label;
        if (!expected) return;
        EXPECT_EQ(actual->run_record.serialize_canonical(), expected->run_record.serialize_canonical()) << label;
        EXPECT_EQ(actual->journal_record.serialize_canonical(), expected->journal_record.serialize_canonical())
            << label;
        EXPECT_EQ(actual->latest_command_known, expected->latest_command_known) << label;
        EXPECT_EQ(actual->latest_command.has_value(), expected->latest_command.has_value()) << label;
        if (expected->latest_command) {
            EXPECT_EQ(actual->latest_command->serialize_canonical(), expected->latest_command->serialize_canonical())
                << label;
        }
        EXPECT_EQ(actual->lineage.has_value(), expected->lineage.has_value()) << label;
        if (expected->lineage) {
            EXPECT_EQ(actual->lineage->serialize_canonical(), expected->lineage->serialize_canonical()) << label;
        }
    };

    const std::string digest_before = digest_all_tables(db);
    const auto        cache_before  = SqliteStoreShadowAccess::cached_run_records(store);
    const auto        codec_before  = SqliteStoreShadowAccess::codec_profile_state(store);
    const auto        hint_before   = store.own_head_hint(kOwner, "run-own");
    ASSERT_EQ(cache_before.size(), 1U);
    EXPECT_EQ(cache_before[0].run_id, "run-own");
    ASSERT_EQ(codec_before.profiles.size(), 1U);
    EXPECT_EQ(codec_before.write_profile_id, std::optional<std::uint64_t>(0U));
    ASSERT_TRUE(hint_before.has_value());
    EXPECT_TRUE(hint_before->latest_command_known);
    ASSERT_TRUE(hint_before->latest_command.has_value());
    ASSERT_TRUE(hint_before->lineage.has_value());
    EXPECT_FALSE(store.own_head_hint(kOwner, "run-ext").has_value());

    // Hold a SHARED lock on a read-only connection in Rollback mode so BEGIN IMMEDIATE + pre-commit
    // reads/writes execute and only COMMIT fails.
    ASSERT_EQ(sqlite3_busy_timeout(db, 0), SQLITE_OK);
    sqlite3* reader = nullptr;
    ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &reader, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
    exec_sql(reader, "BEGIN;");
    sqlite3_stmt* rstmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(reader, "SELECT write_format FROM store_header WHERE id = 1", -1, &rstmt, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_step(rstmt), SQLITE_ROW);

    const auto assert_preserved = [&](std::string_view label) {
        EXPECT_NE(sqlite3_get_autocommit(db), 0) << label;
        EXPECT_EQ(SqliteStoreShadowAccess::cached_run_records(store), cache_before) << label;
        EXPECT_EQ(SqliteStoreShadowAccess::codec_profile_state(store), codec_before) << label;
        assert_hint_matches(label, store.own_head_hint(kOwner, "run-own"), hint_before);
        EXPECT_FALSE(store.own_head_hint(kOwner, "run-ext").has_value()) << label;
    };

    auto next_own = mv3::next_pub(step_own, 30);
    mv3::attach_same_generation_lineage(next_own, *step_own.run_lineage);
    EXPECT_THROW((void)store.compare_publish_sync(kOwner, step_own.journal_record.id, 1, next_own),
                 std::runtime_error);
    assert_preserved("failed commit on own-run publish");

    auto next_ext = mv3::next_pub(start_ext, 35);
    mv3::attach_same_generation_lineage(next_ext, *start_ext.run_lineage);
    EXPECT_THROW((void)store.compare_publish_sync(kOwner, start_ext.journal_record.id, 1, next_ext),
                 std::runtime_error);
    assert_preserved("failed commit on external-run publish");

    EXPECT_THROW((void)store.compare_publish_takeover_sync(kOwner, "run-own", step_own.journal_record.id, 1),
                 std::runtime_error);
    assert_preserved("failed commit on own-run takeover");

    EXPECT_THROW(
        (void)store.insert_child_relation_sync(
            kOwner, "run-ext", 1,
            mv3::child_record("child-ext", mv3::leaf_grant(), "run-ext", 1, ProgramChildState::Publishing)),
        std::runtime_error);
    assert_preserved("failed commit on relation insert");

    // Direct SqliteV3Codec registering a profile in an outer transaction whose COMMIT fails and rolls back.
    {
        exec_sql(db, "BEGIN IMMEDIATE;");
        SqliteV3Codec tx_codec(db, mv3::config_with_k(4), true);
        EXPECT_EQ(tx_codec.profiles().profiles().size(), 3U);
        EXPECT_EQ(tx_codec.optional_write_profile_id(), std::optional<std::uint64_t>(2U));
        EXPECT_THROW(exec_sql(db, "COMMIT;"), std::runtime_error);
        exec_sql(db, "ROLLBACK;");
        EXPECT_EQ(tx_codec.profiles().profiles().size(), 2U);
        EXPECT_FALSE(tx_codec.optional_write_profile_id().has_value());
        bool threw_mismatch = false;
        try {
            (void)tx_codec.write_profile_id();
        } catch (const SqliteV3Error& err) {
            threw_mismatch = err.reason() == SqliteV3ErrorReason::CodecProfileMismatch;
        }
        EXPECT_TRUE(threw_mismatch);
    }

    sqlite3_finalize(rstmt);
    exec_sql(reader, "ROLLBACK;");
    sqlite3_close(reader);

    EXPECT_EQ(digest_all_tables(db), digest_before);
    ASSERT_EQ(store.compare_publish_sync(kOwner, step_own.journal_record.id, 1, next_own),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.latest_sync(kOwner, "run-own")->id, next_own.journal_record.id);
}

std::atomic<unsigned> g_sqlite_v3_runtime_completed_calls{0};

class SqliteV3RuntimeCompletedNode final : public neograph::graph::GraphNode {
public:
    explicit SqliteV3RuntimeCompletedNode(std::string name) : name_(std::move(name)) {}

    asio::awaitable<neograph::graph::NodeOutput> run(neograph::graph::NodeInput) override {
        ++g_sqlite_v3_runtime_completed_calls;
        neograph::graph::NodeOutput output;
        output.writes.push_back(neograph::graph::ChannelWrite{"value", "completed"});
        co_return output;
    }

    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

RegistrySnapshot sqlite_v3_runtime_registry(
    ExecutionGuarantee guarantee = ExecutionGuarantee::Strict) {
    namespace pt = neograph::program_test;
    RegistrySnapshotBuilder builder;
    auto                    completed = pt::manifest(ExecutableKind::Node, "runtime-completed", '1');
    completed.execution_guarantee     = guarantee;
    builder.add_node(
        std::move(completed),
        [](const std::string& name, const neograph::json&, const neograph::graph::NodeContext&) {
            return std::make_unique<SqliteV3RuntimeCompletedNode>(name);
        },
        neograph::json{{"type", "object"}},
        neograph::json{{"writes", neograph::json::array({"value"})},
                       {"exports", neograph::json::array({"value"})}});
    builder.add_reducer(
        pt::manifest(ExecutableKind::Reducer, "runtime-overwrite", '2'),
        [](const neograph::json&, const neograph::json& incoming) {
            return neograph::json(incoming);
        });
    return std::move(builder).build();
}

using SqliteV3RuntimeFixture = neograph::program_test::BasicAdmittedRuntime<sqlite_v3_runtime_registry>;

neograph::json sqlite_v3_child_capable_program_document(std::string node_type) {
    auto document = neograph::program_test::program_document(std::move(node_type));
    document["declared_budget_requirements"][7]["maximum"] = 1;
    document["declared_budget_requirements"][8]["maximum"] = 1;
    return document;
}

RunBudget sqlite_v3_child_capable_grant() {
    return RunBudget{10000, 1000, 1000, 1, 1, 20, 0, 1, 1};
}

std::optional<ProgramNotice> sqlite_v3_notice_with_code(const ProgramHandle& handle,
                                                        std::string_view     code) {
    for (const auto& notice : handle.notices()) {
        if (notice.code == code) return notice;
    }
    return std::nullopt;
}

class ObservingSqliteV3TransitionStore final : public SyncProgramTransitionStore {
public:
    explicit ObservingSqliteV3TransitionStore(std::shared_ptr<SQLiteProgramTransitionStore> inner)
        : inner_(std::move(inner)) {}

    std::function<void(const ProgramTransitionPublication&)> before_publication;

    int store_stale_answers() const { return store_stale_answers_.load(); }
    int store_conflict_answers() const { return store_conflict_answers_.load(); }

    int compares_of(std::string_view run) const {
        std::lock_guard lock(marks_mutex_);
        const auto      found = compares_by_run_.find(std::string(run));
        return found == compares_by_run_.end() ? 0 : found->second;
    }

    std::string process_coordination_key() const override {
        return inner_->process_coordination_key();
    }

    std::optional<ProgramOwnHeadHint> own_head_hint(std::string_view owner_scope,
                                                    std::string_view run_id) const override {
        return inner_->own_head_hint(owner_scope, run_id);
    }

    void forget_own_head(std::string_view owner_scope, std::string_view run_id) const noexcept override {
        inner_->forget_own_head(owner_scope, run_id);
    }

    std::optional<ProgramRunRecord> load_sync(std::string_view owner_scope,
                                              std::string_view run_id) const override {
        return inner_->load_sync(owner_scope, run_id);
    }

    std::optional<ProgramJournalRecord> latest_sync(std::string_view owner_scope,
                                                    std::string_view run_id) const override {
        return inner_->latest_sync(owner_scope, run_id);
    }

    std::optional<ProgramRunPublicationHead> load_run_publication_head_sync(
        std::string_view owner_scope,
        std::string_view run_id) const override {
        return inner_->load_run_publication_head_sync(owner_scope, run_id);
    }

    std::vector<ProgramEvent> load_events_sync(std::string_view owner_scope,
                                               std::string_view run_id,
                                               std::uint64_t    after_sequence) const override {
        return inner_->load_events_sync(owner_scope, run_id, after_sequence);
    }

    std::vector<ProgramEffectOutboxEntry> load_effects_sync(
        std::string_view owner_scope,
        std::string_view run_id,
        std::uint64_t    after_sequence) const override {
        return inner_->load_effects_sync(owner_scope, run_id, after_sequence);
    }

    std::vector<ProgramJavaScriptCommandJournalEntry> load_javascript_commands_sync(
        std::string_view owner_scope,
        std::string_view run_id,
        std::uint64_t    after_sequence) const override {
        return inner_->load_javascript_commands_sync(owner_scope, run_id, after_sequence);
    }

    std::optional<ProgramCommandPublicationHead> load_command_publication_head_sync(
        std::string_view owner_scope,
        std::string_view run_id) const override {
        return inner_->load_command_publication_head_sync(owner_scope, run_id);
    }

    std::vector<ProgramContextPublication> load_context_publications_sync(
        std::string_view owner_scope,
        std::string_view run_id,
        std::uint64_t    after_sequence) const override {
        return inner_->load_context_publications_sync(owner_scope, run_id, after_sequence);
    }

    std::vector<neograph::HookOutboxEntry> load_hook_outbox_entries_sync(
        std::string_view owner_scope,
        std::string_view run_id) const override {
        return inner_->load_hook_outbox_entries_sync(owner_scope, run_id);
    }

    void verify_stored_history_sync(std::string_view owner_scope,
                                    std::string_view run_id) const override {
        inner_->verify_stored_history_sync(owner_scope, run_id);
    }

    ProgramEffectiveRuntimeState load_effective_runtime_state_sync(
        std::string_view owner_scope,
        std::string_view run_id) const override {
        return inner_->load_effective_runtime_state_sync(owner_scope, run_id);
    }

    std::vector<ProgramChildSynthesisRecord> load_child_syntheses_sync(
        std::string_view owner_scope,
        std::string_view run_id) const override {
        return inner_->load_child_syntheses_sync(owner_scope, run_id);
    }

    std::optional<MigrationPlan> load_migration_plan_sync(std::string_view owner_scope,
                                                          std::string_view run_id) const override {
        return inner_->load_migration_plan_sync(owner_scope, run_id);
    }

    std::optional<ProgramRunLineage> load_lineage_sync(std::string_view owner_scope,
                                                       std::string_view lineage_id) const override {
        return inner_->load_lineage_sync(owner_scope, lineage_id);
    }

    std::optional<ProgramRunLineage> load_run_lineage_sync(std::string_view owner_scope,
                                                           std::string_view run_id) const override {
        return inner_->load_run_lineage_sync(owner_scope, run_id);
    }

    std::optional<ProgramRunLineage> load_lineage_head_sync(std::string_view owner_scope,
                                                            std::string_view lineage_id,
                                                            std::string_view head_id) const override {
        return inner_->load_lineage_head_sync(owner_scope, lineage_id, head_id);
    }

    std::optional<ProgramRunGeneration> load_generation_sync(std::string_view owner_scope,
                                                             std::string_view lineage_id,
                                                             std::uint64_t    generation) const override {
        return inner_->load_generation_sync(owner_scope, lineage_id, generation);
    }

    std::optional<ProgramTransitionPublication> load_generation_initial_publication_sync(
        std::string_view owner_scope,
        std::string_view lineage_id,
        std::uint64_t    generation) const override {
        return inner_->load_generation_initial_publication_sync(owner_scope, lineage_id, generation);
    }

    std::optional<GraphMigrationCapsule> load_graph_migration_capsule_sync(
        std::string_view owner_scope,
        std::string_view source_run_id,
        std::string_view source_lineage_head_id) const override {
        return inner_->load_graph_migration_capsule_sync(owner_scope, source_run_id, source_lineage_head_id);
    }

    std::optional<ProgramExecutionLease> load_execution_lease_sync(
        std::string_view owner_scope,
        std::string_view run_id) const override {
        return inner_->load_execution_lease_sync(owner_scope, run_id);
    }

    std::optional<ProgramChildRelationHead> load_child_relation_head_sync(
        std::string_view owner_scope,
        std::string_view parent_run_id) const override {
        return inner_->load_child_relation_head_sync(owner_scope, parent_run_id);
    }

    std::optional<ProgramChildRelation> load_child_relation_sync(
        std::string_view owner_scope,
        std::string_view parent_run_id,
        std::string_view child_run_id) const override {
        return inner_->load_child_relation_sync(owner_scope, parent_run_id, child_run_id);
    }

    std::vector<ProgramChildRelation> load_child_relations_sync(
        std::string_view owner_scope,
        std::string_view parent_run_id,
        bool             open_only) const override {
        return inner_->load_child_relations_sync(owner_scope, parent_run_id, open_only);
    }

    ProgramChildRelationOutcome insert_child_relation_sync(std::string_view   owner_scope,
                                                           std::string_view   parent_run_id,
                                                           std::uint64_t      expected_parent_fence,
                                                           ProgramChildRecord child) override {
        count_write(parent_run_id);
        if (!child.child_run_id.empty()) count_write(child.child_run_id);
        return inner_->insert_child_relation_sync(owner_scope, parent_run_id, expected_parent_fence,
                                                  std::move(child));
    }

    ProgramChildRelationOutcome update_child_relation_sync(
        std::string_view             owner_scope,
        std::string_view             parent_run_id,
        std::uint64_t                expected_parent_fence,
        std::optional<std::uint64_t> expected_row_version,
        ProgramChildRecord           next) override {
        count_write(parent_run_id);
        if (!next.child_run_id.empty()) count_write(next.child_run_id);
        return inner_->update_child_relation_sync(owner_scope, parent_run_id, expected_parent_fence,
                                                  expected_row_version, std::move(next));
    }

    ProgramTransitionPublishResult compare_publish_sync(std::string_view             owner_scope,
                                                        std::string_view             expected_journal_head,
                                                        std::uint64_t                expected_fence,
                                                        ProgramTransitionPublication publication) override {
        if (before_publication) before_publication(publication);
        count_write(publication.run_record.run_id());
        const auto published = inner_->compare_publish_sync(
            owner_scope, expected_journal_head, expected_fence, std::move(publication));
        note_store_answer(published);
        return published;
    }

    ProgramTransitionPublishResult compare_publish_execution_sync(
        std::string_view                     owner_scope,
        std::string_view                     expected_journal_head,
        std::uint64_t                        expected_fence,
        ProgramTransitionPublication         publication,
        std::optional<ProgramExecutionLease> expected_lease,
        std::optional<ProgramExecutionLease> next_lease) override {
        if (before_publication) before_publication(publication);
        count_write(publication.run_record.run_id());
        const auto published = inner_->compare_publish_execution_sync(
            owner_scope, expected_journal_head, expected_fence, std::move(publication),
            std::move(expected_lease), std::move(next_lease));
        note_store_answer(published);
        return published;
    }

    ProgramTransitionPublishResult compare_publish_graph_safe_point_sync(
        std::string_view                     owner_scope,
        std::string_view                     expected_journal_head,
        std::uint64_t                        expected_fence,
        ProgramTransitionPublication         publication,
        const ProgramGraphSafePointEvidence& evidence,
        const GraphMigrationCapsule&         capsule,
        const ProgramExecutionLease&         execution_lease) override {
        count_write(publication.run_record.run_id());
        const auto published = inner_->compare_publish_graph_safe_point_sync(
            owner_scope, expected_journal_head, expected_fence, std::move(publication),
            evidence, capsule, execution_lease);
        note_store_answer(published);
        return published;
    }

    ProgramTransitionPublishResult compare_publish_takeover_sync(std::string_view owner_scope,
                                                                 std::string_view run_id,
                                                                 std::string_view expected_journal_head,
                                                                 std::uint64_t    expected_fence) override {
        count_write(run_id);
        const auto answer = inner_->compare_publish_takeover_sync(
            owner_scope, run_id, expected_journal_head, expected_fence);
        note_store_answer(answer);
        return answer;
    }

    ProgramTransitionPublishResult compare_publish_takeover_execution_sync(
        std::string_view      owner_scope,
        std::string_view      run_id,
        std::string_view      expected_journal_head,
        std::uint64_t         expected_fence,
        ProgramExecutionLease expected_lease) override {
        count_write(run_id);
        const auto answer = inner_->compare_publish_takeover_execution_sync(
            owner_scope, run_id, expected_journal_head, expected_fence, std::move(expected_lease));
        note_store_answer(answer);
        return answer;
    }

private:
    void count_write(std::string_view run) {
        std::lock_guard lock(marks_mutex_);
        ++compares_by_run_[std::string(run)];
    }

    void note_store_answer(ProgramTransitionPublishResult answer) {
        if (answer == ProgramTransitionPublishResult::Stale) ++store_stale_answers_;
        if (answer == ProgramTransitionPublishResult::Conflict) ++store_conflict_answers_;
    }

    std::shared_ptr<SQLiteProgramTransitionStore> inner_;
    mutable std::mutex                            marks_mutex_;
    std::map<std::string, int>                    compares_by_run_;
    std::atomic<int>                              store_stale_answers_{0};
    std::atomic<int>                              store_conflict_answers_{0};
};

TEST(SqliteV3WriterTest, AnAttemptSupersededByARealTakeoverOnSqliteV3EndsTakenOverAtTheStoredFence) {
    g_sqlite_v3_runtime_completed_calls.store(0);
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("runtime-stale.db");
    ShadowHookGuard                            guard(db_path);

    auto attempt_store = std::make_shared<SQLiteProgramTransitionStore>(db_path, v3_options());
    SQLiteProgramTransitionStore peer_store(db_path, v3_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(*attempt_store);

    auto                   observed = std::make_shared<ObservingSqliteV3TransitionStore>(attempt_store);
    SqliteV3RuntimeFixture fixture(1, {}, observed, {}, ExecutionGuarantee::Unmanaged);
    const auto version = fixture.admit_document(sqlite_v3_child_capable_program_document("runtime-completed"));

    std::atomic<bool>              armed{true};
    std::atomic<int>               compares_at_takeover{-1};
    ProgramTransitionPublishResult peer_takeover_result = ProgramTransitionPublishResult::Conflict;
    std::string                    journal_head_after_takeover;
    std::string                    digest_after_takeover;
    std::int64_t                   run_segments_after_takeover = 0;

    observed->before_publication = [&](const ProgramTransitionPublication& publication) {
        if (publication.run_record.continuation().state != ContinuationState::Completed ||
            !armed.exchange(false)) {
            return;
        }
        const std::string run = publication.run_record.run_id();
        compares_at_takeover.store(observed->compares_of(run));
        const auto head  = peer_store.load_run_publication_head_sync("tenant:runtime", run);
        const auto lease = peer_store.load_execution_lease_sync("tenant:runtime", run);
        if (head) {
            peer_takeover_result =
                lease ? peer_store.compare_publish_takeover_execution_sync(
                            "tenant:runtime", run, head->journal_record.id,
                            head->run_record.continuation().fence, *lease)
                      : peer_store.compare_publish_takeover_sync(
                            "tenant:runtime", run, head->journal_record.id,
                            head->run_record.continuation().fence);
        }
        const auto latest           = peer_store.latest_sync("tenant:runtime", run);
        journal_head_after_takeover = latest ? latest->id : std::string{};
        digest_after_takeover       = digest_all_tables(db);
        run_segments_after_takeover = query_i64(db, "SELECT COUNT(*) FROM run_segment");
    };

    auto handle = fixture.runtime->start(
        "tenant:runtime", version,
        ProgramInvocation{neograph::json::object(), sqlite_v3_child_capable_grant(),
                          "trace-sqlite-v3-real-takeover-terminal", {}});
    const std::string run_id = handle.run_id();
    auto              ended  = std::async(std::launch::async, [handle] { return handle.wait(); });
    if (ended.wait_for(std::chrono::seconds(10)) == std::future_status::timeout) handle.cancel();
    const auto result = ended.get();

    ASSERT_EQ(peer_takeover_result, ProgramTransitionPublishResult::Published);
    EXPECT_EQ(observed->store_stale_answers(), 1);
    EXPECT_EQ(observed->store_conflict_answers(), 0);
    ASSERT_EQ(result.status(), ProgramTerminalStatus::Failed);
    ASSERT_TRUE(result.failure().has_value());
    EXPECT_EQ(result.failure()->code, "P_RUN_TAKEN_OVER");
    const auto notice = sqlite_v3_notice_with_code(handle, "P_RUN_TAKEN_OVER");
    ASSERT_TRUE(notice.has_value());
    EXPECT_EQ(notice->witness.at("expected_fence").get<std::uint64_t>(), 1U);
    EXPECT_EQ(notice->witness.at("stored_fence").get<std::uint64_t>(), 2U);

    EXPECT_EQ(g_sqlite_v3_runtime_completed_calls.load(), 1U);
    ASSERT_GE(compares_at_takeover.load(), 1);
    EXPECT_EQ(observed->compares_of(run_id), compares_at_takeover.load() + 1);

    const auto stored = peer_store.load_sync("tenant:runtime", run_id);
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(stored->continuation().fence, 2U);
    EXPECT_EQ(stored->continuation().state, ContinuationState::Running);
    EXPECT_FALSE(stored->terminal_result().has_value());
    const auto latest = peer_store.latest_sync("tenant:runtime", run_id);
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, journal_head_after_takeover);
    EXPECT_EQ(digest_all_tables(db), digest_after_takeover);
    EXPECT_GE(run_segments_after_takeover, 2);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM run_segment"), run_segments_after_takeover);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM program_transition_run_heads_v2"), 0);
    EXPECT_FALSE(attempt_store->own_head_hint("tenant:runtime", run_id).has_value());
    fixture.runtime.reset();
}

TEST(SqliteV3WriterTest, IndexRowsAreInsertedInsideTransactionBeforeCommitForAllFiveIndexKinds) {
    // 1. Direct commit_sqlite_stage(manage_transaction=true): observe all 5 index tables inside the open tx at
    //    SqliteWriteStep::BeforeCommit (while sqlite3_get_autocommit(db) == 0).
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("index-before-commit-stage.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               init_store(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(init_store);
        ASSERT_NE(db, nullptr);

        const SqliteV3Codec      codec(db, mv3::config_with_k(8), false);
        const SqliteLayoutSource source(db);

        // (a) generation_index + synthesis_head_index via child_synthesis_publication.
        {
            const auto         synth_pub   = ::record_v3_cases::child_synthesis_publication(false);
            const std::string  synth_bytes = synth_pub.serialize_canonical();
            const std::string  owner(synth_pub.run_record.owner_scope());
            const std::string  run_id      = synth_pub.run_record.run_id();
            const std::string  lineage_id  = synth_pub.run_lineage->lineage_id();
            const tr::TransitionRequest req{
                owner, {}, 1, synth_pub, synth_bytes, nullptr, nullptr, nullptr, nullptr, false};
            tr::TransitionPlan tplan;
            tplan.own_relation_read = tr::TransitionPlan::RelationHeadRead{std::nullopt};
            SqliteStage        stage(db);
            const auto         plan = mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
                return mv3::plan_v3_publication(
                    stage, scoped_layout, codec.write_env(), mv3::PublicationWrite{req, tplan, std::nullopt, std::nullopt});
            });
            ASSERT_EQ(plan.generation_rows.size(), 1U);
            ASSERT_EQ(plan.synthesis_rows.size(), 1U);
            mv3::apply_v3_write_plan(stage, plan);

            bool               saw_before_commit = false;
            SqliteWriteOptions opts;
            opts.manage_transaction = true;
            opts.on_step            = [&](SqliteWriteStep step) {
                if (step != SqliteWriteStep::BeforeCommit) return;
                saw_before_commit = true;
                EXPECT_EQ(sqlite3_get_autocommit(db), 0);
                EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM generation_index"), 1);
                EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM synthesis_head_index"), 1);

                const SqliteLayoutSource tx_src(db);
                const auto owner_ord = tx_src.find_owner(owner);
                ASSERT_TRUE(owner_ord.has_value());
                const auto run_ord = tx_src.find_run(*owner_ord, run_id);
                ASSERT_TRUE(run_ord.has_value());
                const auto lin_ord = tx_src.find_lineage(*owner_ord, lineage_id);
                ASSERT_TRUE(lin_ord.has_value());
                const auto gen_loc = tx_src.generation(*owner_ord, *lin_ord, 1);
                ASSERT_TRUE(gen_loc.has_value());
                EXPECT_EQ(gen_loc->run_ordinal, *run_ord);
                EXPECT_EQ(gen_loc->run_segment_sequence, 1U);
                EXPECT_EQ(gen_loc->lineage_segment_sequence, 1U);
                EXPECT_EQ(tx_src.synthesis_head_segment(*owner_ord, *run_ord, plan.synthesis_rows[0].digest),
                          std::optional<std::uint64_t>{1U});
            };
            const auto res = commit_sqlite_stage(db, stage, opts);
            ASSERT_TRUE(res.ok()) << res.verdict.detail;
            EXPECT_TRUE(saw_before_commit);
        }

        // (b) effect_id_index via interrupted_effect_pub.
        const auto eff_start = mv3::first_pub("eff-run", mv3::solo_budget(), 10);
        {
            const std::string           bytes = eff_start.serialize_canonical();
            const tr::TransitionRequest req{
                kOwner, {}, 1, eff_start, bytes, nullptr, nullptr, nullptr, nullptr, false};
            tr::TransitionPlan tplan;
            tplan.own_relation_read = tr::TransitionPlan::RelationHeadRead{std::nullopt};
            SqliteStage stage(db);
            mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
                mv3::apply_v3_write_plan(
                    stage, mv3::plan_v3_publication(stage, scoped_layout, codec.write_env(),
                                                    mv3::PublicationWrite{req, tplan, std::nullopt, std::nullopt}));
            });
            ASSERT_TRUE(commit_sqlite_stage(db, stage).ok());
        }
        {
            const auto                  eff_pub   = mv3::interrupted_effect_pub(eff_start);
            const std::string           eff_bytes = eff_pub.serialize_canonical();
            const tr::TransitionRequest req{
                kOwner, eff_start.journal_record.id, 1, eff_pub, eff_bytes, nullptr, nullptr, nullptr, nullptr, false};
            tr::TransitionPlan tplan;
            tplan.own_relation_read = tr::TransitionPlan::RelationHeadRead{std::nullopt};
            SqliteStage        stage(db);
            const auto         plan = mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
                return mv3::plan_v3_publication(
                    stage, scoped_layout, codec.write_env(), mv3::PublicationWrite{req, tplan, std::nullopt, std::nullopt});
            });
            ASSERT_EQ(plan.effect_rows.size(), 1U);
            mv3::apply_v3_write_plan(stage, plan);

            bool               saw_before_commit = false;
            SqliteWriteOptions opts;
            opts.manage_transaction = true;
            opts.on_step            = [&](SqliteWriteStep step) {
                if (step != SqliteWriteStep::BeforeCommit) return;
                saw_before_commit = true;
                EXPECT_EQ(sqlite3_get_autocommit(db), 0);
                EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM effect_id_index"), 1);

                const SqliteLayoutSource tx_src(db);
                const auto owner_ord = tx_src.find_owner(kOwner);
                ASSERT_TRUE(owner_ord.has_value());
                const auto run_ord = tx_src.find_run(*owner_ord, "eff-run");
                ASSERT_TRUE(run_ord.has_value());
                EXPECT_EQ(tx_src.effect_id_segment(*owner_ord, *run_ord, plan.effect_rows[0].digest),
                          std::optional<std::uint64_t>{2U});
            };
            const auto res = commit_sqlite_stage(db, stage, opts);
            ASSERT_TRUE(res.ok()) << res.verdict.detail;
            EXPECT_TRUE(saw_before_commit);
        }

        // (c) capsule_index via safe_point_capsule.
        {
            const auto& capsule = ::record_v3_cases::graph_migration_capsule();
            const std::string cap_owner(capsule.owner_scope());
            const auto cap_start = mv3::with_run_data(
                mv3::first_pub(capsule.source_run_id(), mv3::solo_budget(), 10),
                [&](ProgramRunRecordData& d) {
                    d.owner_scope            = cap_owner;
                    d.invocation.owner_scope = cap_owner;
                });
            {
                const std::string           bytes = cap_start.serialize_canonical();
                const tr::TransitionRequest req{
                    cap_owner, {}, 1, cap_start, bytes, nullptr, nullptr, nullptr, nullptr, false};
                tr::TransitionPlan tplan;
                tplan.own_relation_read = tr::TransitionPlan::RelationHeadRead{std::nullopt};
                SqliteStage stage(db);
                mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
                    mv3::apply_v3_write_plan(
                        stage, mv3::plan_v3_publication(stage, scoped_layout, codec.write_env(),
                                                        mv3::PublicationWrite{req, tplan, std::nullopt, std::nullopt}));
                });
                ASSERT_TRUE(commit_sqlite_stage(db, stage).ok());
            }

            const auto                  cap_next  = mv3::next_pub(cap_start, 20);
            const std::string           cap_bytes = cap_next.serialize_canonical();
            const tr::TransitionRequest req{cap_owner, cap_start.journal_record.id, 1,       cap_next, cap_bytes, nullptr,
                                            &capsule,  nullptr,                     nullptr, false};
            tr::TransitionPlan          tplan;
            tplan.own_relation_read = tr::TransitionPlan::RelationHeadRead{std::nullopt};
            SqliteStage        stage(db);
            const auto         plan = mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
                return mv3::plan_v3_publication(
                    stage, scoped_layout, codec.write_env(), mv3::PublicationWrite{req, tplan, std::nullopt, std::nullopt});
            });
            ASSERT_EQ(plan.capsule_rows.size(), 1U);
            mv3::apply_v3_write_plan(stage, plan);

            bool               saw_before_commit = false;
            SqliteWriteOptions opts;
            opts.manage_transaction = true;
            opts.on_step            = [&](SqliteWriteStep step) {
                if (step != SqliteWriteStep::BeforeCommit) return;
                saw_before_commit = true;
                EXPECT_EQ(sqlite3_get_autocommit(db), 0);
                EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM capsule_index"), 1);

                const SqliteLayoutSource tx_src(db);
                const auto owner_ord = tx_src.find_owner(cap_owner);
                ASSERT_TRUE(owner_ord.has_value());
                const auto run_ord = tx_src.find_run(*owner_ord, capsule.source_run_id());
                ASSERT_TRUE(run_ord.has_value());
                EXPECT_EQ(tx_src.capsule_segment(*owner_ord, *run_ord, plan.capsule_rows[0].digest),
                          std::optional<std::uint64_t>{2U});
            };
            const auto res = commit_sqlite_stage(db, stage, opts);
            ASSERT_TRUE(res.ok()) << res.verdict.detail;
            EXPECT_TRUE(saw_before_commit);
        }

        // (d) child_index via plan_v3_relation.
        {
            RunBudget perm       = mv3::leaf_grant();
            perm.max_concurrency = 0;
            perm.max_child_depth = 0;
            perm.max_node_retries.reset();
            const auto row = ProgramChildRelation::create(ProgramChildRelationData{
                std::string(kOwner), "eff-run", 0,
                mv3::child_record("child-idx", mv3::leaf_grant(), "eff-run", 1, ProgramChildState::Publishing), 1});
            const auto head = ProgramChildRelationHead::create(
                ProgramChildRelationHeadData{std::string(kOwner), "eff-run", 1, 1, 1, perm, false, ""});
            const mv3::RelationWrite rw{kOwner, row, head, std::nullopt, std::nullopt};
            SqliteStage              stage(db);
            const mv3::WritePlan     plan = mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
                return mv3::plan_v3_relation(stage, scoped_layout, codec.write_env(), rw);
            });
            ASSERT_EQ(plan.child_rows.size(), 1U);
            mv3::apply_v3_write_plan(stage, plan);

            bool               saw_before_commit = false;
            SqliteWriteOptions opts;
            opts.manage_transaction = true;
            opts.on_step            = [&](SqliteWriteStep step) {
                if (step != SqliteWriteStep::BeforeCommit) return;
                saw_before_commit = true;
                EXPECT_EQ(sqlite3_get_autocommit(db), 0);
                EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM child_index"), 1);

                const SqliteLayoutSource tx_src(db);
                const auto owner_ord = tx_src.find_owner(kOwner);
                ASSERT_TRUE(owner_ord.has_value());
                const auto par_ord = tx_src.find_run(*owner_ord, "eff-run");
                ASSERT_TRUE(par_ord.has_value());
                const auto child_ord = tx_src.find_run(*owner_ord, "child-idx");
                ASSERT_TRUE(child_ord.has_value());
                EXPECT_TRUE(tx_src.has_child_row(*owner_ord, mv3::RelationSubject{*par_ord}, *child_ord, 1U));
            };
            const auto res = commit_sqlite_stage(db, stage, opts);
            ASSERT_TRUE(res.ok()) << res.verdict.detail;
            EXPECT_TRUE(saw_before_commit);
        }
    }

    // 2. Store path (compare_publish_sync + insert_child_relation_sync): observe index rows inside the
    //    active write transaction immediately before the read-set check and commit while sqlite3_get_autocommit(tx_db) == 0.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("index-before-commit-store.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store(db_path, v3_options());

        auto gen_run = mv3::first_pub("store-run", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(gen_run);
        bool saw_gen_before_commit = false;
        SqliteStoreShadowAccess::set_next_before_read_set_check_hook(store, [&](sqlite3* tx_db) {
            saw_gen_before_commit = true;
            EXPECT_EQ(sqlite3_get_autocommit(tx_db), 0);
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM generation_index"), 1);
        });
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, gen_run), ProgramTransitionPublishResult::Published);
        EXPECT_TRUE(saw_gen_before_commit);

        bool saw_child_before_commit = false;
        SqliteStoreShadowAccess::set_next_before_read_set_check_hook(store, [&](sqlite3* tx_db) {
            saw_child_before_commit = true;
            EXPECT_EQ(sqlite3_get_autocommit(tx_db), 0);
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM child_index"), 1);
        });
        const auto rel = store.insert_child_relation_sync(
            kOwner, "store-run", 1,
            mv3::child_record("store-child", mv3::leaf_grant(), "store-run", 1, ProgramChildState::Publishing));
        ASSERT_EQ(rel.status, ProgramChildRelationStatus::Applied);
        EXPECT_TRUE(saw_child_before_commit);

        const auto eff_start = mv3::first_pub("store-run-eff", mv3::solo_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, eff_start), ProgramTransitionPublishResult::Published);
        const auto eff_pub = mv3::interrupted_effect_pub(eff_start);
        bool       saw_eff_before_commit = false;
        SqliteStoreShadowAccess::set_next_before_read_set_check_hook(store, [&](sqlite3* tx_db) {
            saw_eff_before_commit = true;
            EXPECT_EQ(sqlite3_get_autocommit(tx_db), 0);
            EXPECT_EQ(query_i64(tx_db, "SELECT COUNT(*) FROM effect_id_index"), 1);
        });
        ASSERT_EQ(store.compare_publish_sync(kOwner, eff_start.journal_record.id, 1, eff_pub),
                  ProgramTransitionPublishResult::Published);
        EXPECT_TRUE(saw_eff_before_commit);
    }
}

TEST(SqliteV3WriterTest, SegmentInsertsPrecedeRefMovesAndPreservePreWriteRefTuplesAfterSegmentInsert) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("segment-before-ref.db");
    ShadowHookGuard                            guard(db_path);
    SQLiteProgramTransitionStore               store(db_path, v3_options());
    sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store);
    ASSERT_NE(db, nullptr);

    const auto par = mv3::first_pub("par-step", mv3::parent_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, par), ProgramTransitionPublishResult::Published);

    const SqliteV3Codec      codec(db, mv3::config_with_k(8), false);
    const SqliteLayoutSource source(db);
    const auto               reads     = SqliteStoreShadowAccess::make_transition_reads(store, kOwner);
    const auto               owner_ord = source.find_owner(kOwner);
    ASSERT_TRUE(owner_ord.has_value());
    const auto par_ord = source.find_run(*owner_ord, "par-step");
    ASSERT_TRUE(par_ord.has_value());

    // Case 1: Initial creation of all 3 streams in one tx (child spawn: child run + child lineage + parent relation).
    auto child = mv3::first_pub("child-step", mv3::child_grant(), 20, "par-step", 1);
    attach_initial_lineage_with_depth(child);
    const auto child_spawn_row = mv3::child_record("child-step", mv3::child_grant(), "par-step", 1,
                                                   ProgramChildState::Dispatched);
    child.child_relations        = ProgramChildRelationPart{};
    child.child_relations->spawn = ProgramChildRelationSpawn{"par-step", 1, child_spawn_row};
    const std::string child_bytes = child.serialize_canonical();
    {
        const tr::TransitionRequest req{
            kOwner, {}, 1, child, child_bytes, nullptr, nullptr, nullptr, nullptr, false};
        tr::TransitionPlan tplan;
        ASSERT_EQ(tr::validate_transition(req, nullptr, nullptr, *reads, tplan),
                  tr::TransitionVerdict::Proceed);
        EXPECT_FALSE(source.find_run(*owner_ord, "child-step").has_value());
        EXPECT_FALSE(source.find_lineage(*owner_ord, child.run_lineage->lineage_id()).has_value());
        EXPECT_FALSE(source.relation_ref(mv3::RelationSubject{*par_ord}).has_value());

        SqliteStage stage(db);
        const auto  write_plan = mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
            return mv3::plan_v3_publication(
                stage, scoped_layout, codec.write_env(), mv3::PublicationWrite{req, tplan, std::nullopt, std::nullopt});
        });
        mv3::apply_v3_write_plan(stage, write_plan);

        std::vector<SqliteWriteStep> steps;
        SqliteWriteOptions           opts;
        opts.manage_transaction = true;
        opts.on_step            = [&](SqliteWriteStep step) {
            steps.push_back(step);
            EXPECT_EQ(sqlite3_get_autocommit(db), 0);
            const SqliteLayoutSource tx_src(db);
            if (step == SqliteWriteStep::AfterRunSegment) {
                const auto child_ord = tx_src.find_run(*owner_ord, "child-step");
                ASSERT_TRUE(child_ord.has_value());
                EXPECT_TRUE(tx_src.segment_columns(
                                      record_v3::SegmentKey{record_v3::StreamKind::Run, *child_ord, 1})
                                .has_value());
                EXPECT_FALSE(tx_src.run_ref(*child_ord).has_value());
            } else if (step == SqliteWriteStep::AfterLineageSegment) {
                const auto lin_ord = tx_src.find_lineage(*owner_ord, child.run_lineage->lineage_id());
                ASSERT_TRUE(lin_ord.has_value());
                EXPECT_TRUE(tx_src.segment_columns(
                                      record_v3::SegmentKey{record_v3::StreamKind::Lineage, *lin_ord, 1})
                                .has_value());
                EXPECT_FALSE(tx_src.lineage_ref(*lin_ord).has_value());
            } else if (step == SqliteWriteStep::AfterRelationSegment) {
                EXPECT_TRUE(tx_src.segment_columns(
                                      record_v3::SegmentKey{record_v3::StreamKind::Relation, *par_ord, 1})
                                .has_value());
                EXPECT_FALSE(tx_src.relation_ref(mv3::RelationSubject{*par_ord}).has_value());
            }
        };
        const auto res = commit_sqlite_stage(db, stage, opts);
        ASSERT_TRUE(res.ok()) << res.verdict.detail;

        const std::vector<SqliteWriteStep> expected_steps = {
            SqliteWriteStep::AfterRunSegment,
            SqliteWriteStep::AfterLineageSegment,
            SqliteWriteStep::AfterRelationSegment,
            SqliteWriteStep::AfterIndexRows,
            SqliteWriteStep::AfterRunRefMove,
            SqliteWriteStep::AfterLineageRefMove,
            SqliteWriteStep::AfterRelationRefMove,
            SqliteWriteStep::BeforeCommit,
        };
        EXPECT_EQ(steps, expected_steps);
    }

    const auto child_ord = source.find_run(*owner_ord, "child-step");
    const auto lin_ord   = source.find_lineage(*owner_ord, child.run_lineage->lineage_id());
    ASSERT_TRUE(child_ord.has_value());
    ASSERT_TRUE(lin_ord.has_value());
    const auto pre_run_ref = source.run_ref(*child_ord);
    const auto pre_lin_ref = source.lineage_ref(*lin_ord);
    const auto pre_rel_ref = source.relation_ref(mv3::RelationSubject{*par_ord});
    ASSERT_TRUE(pre_run_ref.has_value());
    ASSERT_TRUE(pre_lin_ref.has_value());
    ASSERT_TRUE(pre_rel_ref.has_value());
    EXPECT_EQ(pre_run_ref->sequence, 1U);
    EXPECT_EQ(pre_lin_ref->sequence, 1U);
    EXPECT_EQ(pre_rel_ref->sequence, 1U);

    // Case 2: Updating existing refs of all 3 stream kinds in one tx (child completion: seq 1 -> seq 2).
    auto c_done = mv3::terminal_pub(child, 40);
    mv3::attach_same_generation_lineage(c_done, *child.run_lineage);
    auto c_completed                   = child_spawn_row;
    c_completed.state                  = ProgramChildState::Completed;
    c_completed.terminal_result        = c_done.run_record.terminal_result();
    c_done.child_relations             = ProgramChildRelationPart{};
    c_done.child_relations->completion = ProgramChildRelationCompletion{"par-step", 1, std::nullopt, c_completed};
    const std::string done_bytes       = c_done.serialize_canonical();
    {
        const tr::CurrentHead current_head{child.run_record, child.journal_record, child.migration_plan, child_bytes};
        const tr::TransitionRequest req{
            kOwner, child.journal_record.id, 1, c_done, done_bytes, nullptr, nullptr, nullptr, nullptr, false};
        tr::TransitionPlan tplan;
        ASSERT_EQ(tr::validate_transition(req, &current_head, nullptr, *reads, tplan),
                  tr::TransitionVerdict::Proceed);
        const auto parent_before = reads->relation_head("par-step", tr::TransitionReads::Lock::None);
        ASSERT_TRUE(parent_before.has_value());

        SqliteStage stage(db);
        const auto  write_plan = mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
            return mv3::plan_v3_publication(
                stage, scoped_layout, codec.write_env(),
                mv3::PublicationWrite{req, tplan, parent_before, std::nullopt});
        });
        mv3::apply_v3_write_plan(stage, write_plan);

        std::vector<SqliteWriteStep> steps;
        SqliteWriteOptions           opts;
        opts.manage_transaction = true;
        opts.on_step            = [&](SqliteWriteStep step) {
            steps.push_back(step);
            EXPECT_EQ(sqlite3_get_autocommit(db), 0);
            const SqliteLayoutSource tx_src(db);
            if (step == SqliteWriteStep::AfterRunSegment) {
                EXPECT_TRUE(tx_src.segment_columns(
                                      record_v3::SegmentKey{record_v3::StreamKind::Run, *child_ord, 2})
                                .has_value());
                const auto cur = tx_src.run_ref(*child_ord);
                ASSERT_TRUE(cur.has_value());
                EXPECT_EQ(cur->sequence, pre_run_ref->sequence);
                EXPECT_EQ(cur->fence, pre_run_ref->fence);
                EXPECT_EQ(cur->head_id, pre_run_ref->head_id);
                EXPECT_EQ(cur->lease_id, pre_run_ref->lease_id);
                EXPECT_EQ(cur->lease_segment_sequence, pre_run_ref->lease_segment_sequence);
                EXPECT_EQ(cur->latest_command_sequence, pre_run_ref->latest_command_sequence);
            } else if (step == SqliteWriteStep::AfterLineageSegment) {
                EXPECT_TRUE(tx_src.segment_columns(
                                      record_v3::SegmentKey{record_v3::StreamKind::Lineage, *lin_ord, 2})
                                .has_value());
                const auto cur = tx_src.lineage_ref(*lin_ord);
                ASSERT_TRUE(cur.has_value());
                EXPECT_EQ(cur->sequence, pre_lin_ref->sequence);
                EXPECT_EQ(cur->head_id, pre_lin_ref->head_id);
            } else if (step == SqliteWriteStep::AfterRelationSegment) {
                EXPECT_TRUE(tx_src.segment_columns(
                                      record_v3::SegmentKey{record_v3::StreamKind::Relation, *par_ord, 2})
                                .has_value());
                const auto cur = tx_src.relation_ref(mv3::RelationSubject{*par_ord});
                ASSERT_TRUE(cur.has_value());
                EXPECT_EQ(cur->sequence, pre_rel_ref->sequence);
                EXPECT_EQ(cur->head_id, pre_rel_ref->head_id);
            }
        };
        const auto res = commit_sqlite_stage(db, stage, opts);
        ASSERT_TRUE(res.ok()) << res.verdict.detail;

        const std::vector<SqliteWriteStep> expected_steps = {
            SqliteWriteStep::AfterRunSegment,
            SqliteWriteStep::AfterLineageSegment,
            SqliteWriteStep::AfterRelationSegment,
            SqliteWriteStep::AfterIndexRows,
            SqliteWriteStep::AfterRunRefMove,
            SqliteWriteStep::AfterLineageRefMove,
            SqliteWriteStep::AfterRelationRefMove,
            SqliteWriteStep::BeforeCommit,
        };
        EXPECT_EQ(steps, expected_steps);
    }

    EXPECT_EQ(source.run_ref(*child_ord)->sequence, 2U);
    EXPECT_EQ(source.lineage_ref(*lin_ord)->sequence, 2U);
    EXPECT_EQ(source.relation_ref(mv3::RelationSubject{*par_ord})->sequence, 2U);
}

TEST(SqliteV3WriterTest, LineageAndRelationRefUpdatesRequireExpectedHeadIdInPredicateAndAnswerConflictOnMismatch) {
    struct CasTraceState {
        std::string_view   statement;  // the store's compare-and-swap statement text
        std::optional<int> cas_changes;
    };
    const auto trace_cas_cb = [](unsigned mask, void* ctx, void* p, void*) -> int {
        if (mask == SQLITE_TRACE_PROFILE && p != nullptr) {
            auto*       st   = static_cast<CasTraceState*>(ctx);
            auto*       stmt = static_cast<sqlite3_stmt*>(p);
            const char* sql  = sqlite3_sql(stmt);
            if (sql != nullptr && std::string_view(sql) == st->statement &&
                !st->cas_changes.has_value()) {
                st->cas_changes = sqlite3_changes(sqlite3_db_handle(stmt));
            }
        }
        return 0;
    };

    // 1. lineage_ref update: change stored head_id at unchanged sequence in before_cas -> 0 rows, rollback, Conflict.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("lineage-head-id-cas.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store_a(db_path, v3_options());
        SQLiteProgramTransitionStore               store_b(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store_a);
        ASSERT_NE(db, nullptr);

        auto start = mv3::first_pub("lin-cas-run", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(start);
        ASSERT_EQ(store_a.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);

        auto cand_a = mv3::next_pub(start, 20);
        mv3::attach_same_generation_lineage(cand_a, *start.run_lineage);
        auto cand_b = mv3::next_pub(start, 21);
        mv3::attach_same_generation_lineage(cand_b, *start.run_lineage);

        SqliteStoreShadowAccess::set_next_write_plan_hook(store_a, [&](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.run_moves.size(), 1U);
            ASSERT_EQ(plan.lineage_moves.size(), 1U);
            ASSERT_TRUE(plan.lineage_moves[0].expected.has_value());
            shift_plan_segments_and_edges(plan, 3);
            plan.run_moves[0].expected          = mv3::RefTuple{2, 1, cand_b.journal_record.id};
            plan.run_moves[0].next.sequence     = 3;
            plan.lineage_moves[0].expected      = mv3::RefTuple{2, std::nullopt, cand_b.run_lineage->id()};
            plan.lineage_moves[0].next.sequence = 3;
        });

        std::string snap_after_b;
        SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(store_a, [&] {
            ASSERT_EQ(store_b.compare_publish_sync(kOwner, start.journal_record.id, 1, cand_b),
                      ProgramTransitionPublishResult::Published);
            snap_after_b = digest_all_tables(db);
        });

        CasTraceState trace_state{neograph::program::detail::sqlite_v3::schema::kUpdateLineageRefCasSql, std::nullopt};
        struct TraceReset {
            sqlite3* db;
            ~TraceReset() { sqlite3_trace_v2(db, 0, nullptr, nullptr); }
        } trace_reset{db};

        bool before_cas_ran = false;
        SqliteStoreShadowAccess::set_next_before_cas_hook(store_a, [&](sqlite3* tx_db) {
            before_cas_ran = true;
            ASSERT_EQ(sqlite3_get_autocommit(tx_db), 0);
            const std::int64_t seq_before = query_i64(tx_db, "SELECT sequence FROM lineage_ref");
            ASSERT_EQ(seq_before, 2);
            const std::string other_head = mv3::digest('e');
            ASSERT_NE(other_head, cand_b.run_lineage->id());
            exec_sql(tx_db, "UPDATE lineage_ref SET head_id = '" + other_head + "' WHERE sequence = 2;");
            EXPECT_EQ(sqlite3_changes(tx_db), 1);
            EXPECT_EQ(query_i64(tx_db, "SELECT sequence FROM lineage_ref"), seq_before);
            sqlite3_trace_v2(tx_db, SQLITE_TRACE_PROFILE, +trace_cas_cb, &trace_state);
        });

        const auto res = store_a.compare_publish_sync(kOwner, start.journal_record.id, 1, cand_a);
        sqlite3_trace_v2(db, 0, nullptr, nullptr);

        EXPECT_TRUE(before_cas_ran);
        EXPECT_EQ(trace_state.cas_changes, std::optional<int>{0});
        EXPECT_EQ(res, ProgramTransitionPublishResult::Conflict);
        EXPECT_NE(sqlite3_get_autocommit(db), 0);
        EXPECT_EQ(SqliteStoreShadowAccess::last_stage_committed(store_a), std::optional<bool>{false});
        EXPECT_EQ(digest_all_tables(db), snap_after_b);
        EXPECT_EQ(store_a.latest_sync(kOwner, "lin-cas-run")->id, cand_b.journal_record.id);
        EXPECT_EQ(store_a.load_lineage_sync(kOwner, start.run_lineage->lineage_id())->id(), cand_b.run_lineage->id());
    }

    // 2. relation_ref update: change stored head_id at unchanged sequence in before_cas -> 0 rows, rollback, Conflict.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
        const std::string                          db_path = dir.file("relation-head-id-cas.db");
        ShadowHookGuard                            guard(db_path);
        SQLiteProgramTransitionStore               store_a(db_path, v3_options());
        SQLiteProgramTransitionStore               store_b(db_path, v3_options());
        sqlite3*                                   db = SqliteStoreShadowAccess::database_handle(store_a);
        ASSERT_NE(db, nullptr);

        const auto par = mv3::first_pub("rel-cas-par", mv3::parent_budget(), 10);
        ASSERT_EQ(store_a.compare_publish_sync(kOwner, {}, 1, par), ProgramTransitionPublishResult::Published);

        const auto x1 = mv3::child_record("x1", mv3::leaf_grant(), "rel-cas-par", 1, ProgramChildState::Publishing);
        ASSERT_EQ(store_a.insert_child_relation_sync(kOwner, "rel-cas-par", 1, x1).status,
                  ProgramChildRelationStatus::Applied);
        auto dispatched  = x1;
        dispatched.state = ProgramChildState::Dispatched;
        ASSERT_EQ(store_a.update_child_relation_sync(kOwner, "rel-cas-par", 1, std::nullopt, dispatched).status,
                  ProgramChildRelationStatus::Applied);
        auto cancelled            = x1;
        cancelled.state           = ProgramChildState::Cancelled;
        cancelled.terminal_result = ::record_v3_cases::relation_child_result("x1", ProgramTerminalStatus::Cancelled);
        ASSERT_EQ(store_a.update_child_relation_sync(kOwner, "rel-cas-par", 1, std::nullopt, cancelled).status,
                  ProgramChildRelationStatus::Applied);

        const auto par_done_a = mv3::terminal_pub(par, 30);
        const auto par_step_b = mv3::next_pub(par, 20);

        std::string expected_rel_head;
        SqliteStoreShadowAccess::set_next_write_plan_hook(store_a, [&](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.run_moves.size(), 1U);
            ASSERT_EQ(plan.relation_moves.size(), 1U);
            ASSERT_TRUE(plan.relation_moves[0].expected.has_value());
            expected_rel_head = plan.relation_moves[0].expected->head_id;
            shift_plan_segments_and_edges(plan, 3, record_v3::StreamKind::Run);
            plan.run_moves[0].expected      = mv3::RefTuple{2, 1, par_step_b.journal_record.id};
            plan.run_moves[0].next.sequence = 3;
        });

        std::string snap_after_b;
        SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(store_a, [&] {
            ASSERT_EQ(store_b.compare_publish_sync(kOwner, par.journal_record.id, 1, par_step_b),
                      ProgramTransitionPublishResult::Published);
            snap_after_b = digest_all_tables(db);
        });

        CasTraceState trace_state{neograph::program::detail::sqlite_v3::schema::kUpdateRelationRefCasSql, std::nullopt};
        struct TraceReset {
            sqlite3* db;
            ~TraceReset() { sqlite3_trace_v2(db, 0, nullptr, nullptr); }
        } trace_reset{db};

        bool before_cas_ran = false;
        SqliteStoreShadowAccess::set_next_before_cas_hook(store_a, [&](sqlite3* tx_db) {
            before_cas_ran = true;
            ASSERT_EQ(sqlite3_get_autocommit(tx_db), 0);
            const std::int64_t seq_before = query_i64(tx_db, "SELECT sequence FROM relation_ref");
            ASSERT_EQ(seq_before, 3);
            const std::string other_head = mv3::digest('d');
            ASSERT_NE(other_head, expected_rel_head);
            exec_sql(tx_db, "UPDATE relation_ref SET head_id = '" + other_head + "' WHERE sequence = 3;");
            EXPECT_EQ(sqlite3_changes(tx_db), 1);
            EXPECT_EQ(query_i64(tx_db, "SELECT sequence FROM relation_ref"), seq_before);
            sqlite3_trace_v2(tx_db, SQLITE_TRACE_PROFILE, +trace_cas_cb, &trace_state);
        });

        const auto res = store_a.compare_publish_sync(kOwner, par.journal_record.id, 1, par_done_a);
        sqlite3_trace_v2(db, 0, nullptr, nullptr);

        EXPECT_TRUE(before_cas_ran);
        EXPECT_EQ(trace_state.cas_changes, std::optional<int>{0});
        EXPECT_EQ(res, ProgramTransitionPublishResult::Conflict);
        EXPECT_NE(sqlite3_get_autocommit(db), 0);
        EXPECT_EQ(SqliteStoreShadowAccess::last_stage_committed(store_a), std::optional<bool>{false});
        EXPECT_EQ(digest_all_tables(db), snap_after_b);
        EXPECT_EQ(store_a.latest_sync(kOwner, "rel-cas-par")->id, par_step_b.journal_record.id);
    }
}

int deny_codec_profile_read_once_authorizer(void* user_data, int action_code, const char* arg1, const char*,
                                            const char*, const char*) {
    auto* remaining_denials = static_cast<int*>(user_data);
    if (*remaining_denials > 0 && action_code == SQLITE_READ && arg1 && std::string_view(arg1) == "codec_profile") {
        --(*remaining_denials);
        return SQLITE_DENY;
    }
    return SQLITE_OK;
}

class ExclusiveBlockerGuard final {
public:
    explicit ExclusiveBlockerGuard(const std::string& db_path) {
        if (sqlite3_open_v2(db_path.c_str(), &db_, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            const std::string err = db_ ? sqlite3_errmsg(db_) : "sqlite3_open_v2 failed";
            if (db_) {
                sqlite3_close(db_);
                db_ = nullptr;
            }
            throw std::runtime_error(err);
        }
        exec_sql(db_, "BEGIN EXCLUSIVE;");
        locked_ = true;
    }

    ~ExclusiveBlockerGuard() { release(); }

    void release() noexcept {
        if (db_ && locked_) {
            (void)sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
            locked_ = false;
        }
        if (db_) {
            (void)sqlite3_close(db_);
            db_ = nullptr;
        }
    }

    ExclusiveBlockerGuard(const ExclusiveBlockerGuard&)            = delete;
    ExclusiveBlockerGuard& operator=(const ExclusiveBlockerGuard&) = delete;

private:
    sqlite3* db_     = nullptr;
    bool     locked_ = false;
};

TEST(SqliteV3WriterTest, FailedProfileReloadAfterOuterCommitLeavesCodecAbleToReloadOnNextUse) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("profile-reload-recovery.db");
    ShadowHookGuard                            guard(db_path);

    auto opts         = v3_options();
    opts.journal_mode = SQLiteProgramTransitionStore::JournalMode::Rollback;
    SQLiteProgramTransitionStore store(db_path, opts);
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);
    ASSERT_EQ(sqlite3_busy_timeout(db, 0), SQLITE_OK);
    const SqliteLayoutSource source(db);

    const auto stage_first_run = [&](const SqliteV3Codec& codec, const std::string& run_id,
                                     bool manage_tx) -> ProgramTransitionPublication {
        auto pub = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(pub);
        const std::string           bytes = pub.serialize_canonical();
        const tr::TransitionRequest req{kOwner, {}, 1, pub, bytes, nullptr, nullptr, nullptr, nullptr, false};
        tr::TransitionPlan          tplan;
        tplan.own_relation_read = tr::TransitionPlan::RelationHeadRead{std::nullopt};

        SqliteStage stage(db);
        const auto  plan = mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
            return mv3::plan_v3_publication(
                stage, scoped_layout, codec.write_env(), mv3::PublicationWrite{req, tplan, std::nullopt, std::nullopt});
        });
        mv3::apply_v3_write_plan(stage, plan);

        SqliteWriteOptions write_opts;
        write_opts.manage_transaction = manage_tx;
        const auto commit_res         = commit_sqlite_stage(db, stage, write_opts);
        EXPECT_TRUE(commit_res.ok()) << commit_res.verdict.detail;
        if (!manage_tx) {
            exec_sql(db, "COMMIT;");
            stage.complete_commit();
        }
        return pub;
    };

    // 1. Register profile 1 inside an outer transaction that commits, fail the post-commit reload once
    //    because the database is exclusively locked, then verify subsequent autocommit writes recover.
    exec_sql(db, "BEGIN IMMEDIATE;");
    SqliteV3Codec tx_codec(db, mv3::config_with_k(4), true);
    ASSERT_EQ(tx_codec.optional_write_profile_id(), std::optional<std::uint64_t>(1U));
    const auto pub_1 = stage_first_run(tx_codec, "run-1", false);

    {
        ExclusiveBlockerGuard blocker(db_path);
        expect_sqlite_v3_error("write_env while database is busy", SqliteV3ErrorReason::CodecProfileMismatch,
                               [&] { (void)tx_codec.write_env(); });
        blocker.release();
    }

    const auto pub_2 = stage_first_run(tx_codec, "run-2", true);
    EXPECT_EQ(tx_codec.optional_write_profile_id(), std::optional<std::uint64_t>(1U));
    ASSERT_TRUE(store.latest_sync(kOwner, "run-1").has_value());
    EXPECT_EQ(store.latest_sync(kOwner, "run-1")->id, pub_1.journal_record.id);
    ASSERT_TRUE(store.latest_sync(kOwner, "run-2").has_value());
    EXPECT_EQ(store.latest_sync(kOwner, "run-2")->id, pub_2.journal_record.id);
    const mv3::V3Reader reader(tx_codec.env(), source);
    ASSERT_TRUE(reader.latest(kOwner, "run-1").has_value());
    EXPECT_EQ(reader.latest(kOwner, "run-1")->id, pub_1.journal_record.id);
    ASSERT_TRUE(reader.latest(kOwner, "run-2").has_value());
    EXPECT_EQ(reader.latest(kOwner, "run-2")->id, pub_2.journal_record.id);

    // 2. Register profile 2 inside an outer transaction that commits, deny the codec_profile read once,
    //    then verify recovery even when the next use starts inside a new caller transaction.
    exec_sql(db, "BEGIN IMMEDIATE;");
    SqliteV3Codec auth_codec(db, mv3::config_with_k(3), true);
    ASSERT_EQ(auth_codec.optional_write_profile_id(), std::optional<std::uint64_t>(2U));
    exec_sql(db, "COMMIT;");

    int              remaining_denials = 1;
    ScopedAuthorizer auth_guard(db, &deny_codec_profile_read_once_authorizer, &remaining_denials);
    expect_sqlite_v3_error("write_env on one-shot reload denial", SqliteV3ErrorReason::CodecProfileMismatch,
                           [&] { (void)auth_codec.write_env(); });
    EXPECT_EQ(remaining_denials, 0);

    exec_sql(db, "BEGIN IMMEDIATE;");
    const auto pub_3 = stage_first_run(auth_codec, "run-3", false);
    auth_guard.clear();
    EXPECT_EQ(auth_codec.optional_write_profile_id(), std::optional<std::uint64_t>(2U));
    ASSERT_TRUE(store.latest_sync(kOwner, "run-3").has_value());
    EXPECT_EQ(store.latest_sync(kOwner, "run-3")->id, pub_3.journal_record.id);

    // 3. Reconfigure store codec inside an outer transaction that commits, fail compare_publish_sync once
    //    due to a busy database across WriteInMemoryRollbackGuard, then verify recovery on the next call.
    exec_sql(db, "BEGIN IMMEDIATE;");
    SqliteStoreShadowAccess::reconfigure_write_codec(store, mv3::config_with_k(2), true);
    exec_sql(db, "COMMIT;");

    auto pub_4 = mv3::first_pub("run-4", mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(pub_4);
    {
        ExclusiveBlockerGuard blocker(db_path);
        EXPECT_THROW((void)store.compare_publish_sync(kOwner, {}, 1, pub_4), std::runtime_error);
        blocker.release();
    }

    const auto recovered = SqliteStoreShadowAccess::codec_profile_state(store);
    EXPECT_EQ(recovered.profiles.size(), 4U);
    EXPECT_EQ(recovered.write_profile_id, std::optional<std::uint64_t>(3U));
    EXPECT_EQ(store.compare_publish_sync(kOwner, {}, 1, pub_4), ProgramTransitionPublishResult::Published);
    ASSERT_TRUE(store.latest_sync(kOwner, "run-4").has_value());
    EXPECT_EQ(store.latest_sync(kOwner, "run-4")->id, pub_4.journal_record.id);
}

TEST(SqliteV3WriterTest, BothStoresCommitMatchingExpectationAndMoveAndRefuseConflictingExpectationWithoutWriting) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("store.db");
    ShadowHookGuard                            guard(db_path);

    struct MemPlanHookGuard {
        InMemoryProgramTransitionStore& store;
        explicit MemPlanHookGuard(InMemoryProgramTransitionStore& s) : store(s) {}
        ~MemPlanHookGuard() { InMemoryStoreShadowAccess::set_plan_hook(store, {}); }
    };

    auto                           mem_store = InMemoryStoreShadowAccess::make_store(
        InMemoryStoreShadowAccess::InternalOptions{true});
    MemPlanHookGuard               mem_guard(mem_store);
    SQLiteProgramTransitionStore   sql_store(db_path, v3_options());
    sqlite3*                       db = SqliteStoreShadowAccess::database_handle(sql_store);
    ASSERT_NE(db, nullptr);

    const auto add_matching_move_expectations = [](mv3::WritePlan& plan) {
        for (const auto& m : plan.run_moves) {
            plan.read_refs.push_back(mv3::PlannedReadRef{record_v3::StreamKind::Run, m.run, m.expected});
            plan.read_refs.push_back(mv3::PlannedReadRef{record_v3::StreamKind::Run, m.run, m.expected});
        }
        for (const auto& m : plan.lineage_moves) {
            plan.read_refs.push_back(mv3::PlannedReadRef{record_v3::StreamKind::Lineage, m.lineage, m.expected});
        }
        for (const auto& m : plan.relation_moves) {
            plan.read_refs.push_back(mv3::PlannedReadRef{record_v3::StreamKind::Relation, m.subject.ordinal, m.expected});
        }
    };

    // Part 1: Matching expectation and move on the same ref commit on both stores.
    auto start = mv3::first_pub("run-1", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(start);
    const std::string lineage_id = start.run_lineage->lineage_id();

    InMemoryStoreShadowAccess::set_plan_hook(mem_store, add_matching_move_expectations);
    SqliteStoreShadowAccess::set_next_write_plan_hook(sql_store, add_matching_move_expectations);
    ASSERT_EQ(mem_store.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(sql_store.compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);

    auto step2 = mv3::next_pub(start, 20);
    mv3::attach_same_generation_lineage(step2, *start.run_lineage);
    SqliteStoreShadowAccess::set_next_write_plan_hook(sql_store, add_matching_move_expectations);
    ASSERT_EQ(mem_store.compare_publish_sync(kOwner, start.journal_record.id, 1, step2),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(sql_store.compare_publish_sync(kOwner, start.journal_record.id, 1, step2),
              ProgramTransitionPublishResult::Published);

    SqliteStoreShadowAccess::set_next_write_plan_hook(sql_store, add_matching_move_expectations);
    ASSERT_EQ(mem_store.compare_publish_takeover_sync(kOwner, "run-1", step2.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(sql_store.compare_publish_takeover_sync(kOwner, "run-1", step2.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);

    const auto child1_pub =
        mv3::child_record("child-1", mv3::leaf_grant(), "run-1", 1, ProgramChildState::Publishing);
    SqliteStoreShadowAccess::set_next_write_plan_hook(sql_store, add_matching_move_expectations);
    ASSERT_EQ(mem_store.insert_child_relation_sync(kOwner, "run-1", 2, child1_pub).status,
              ProgramChildRelationStatus::Applied);
    ASSERT_EQ(sql_store.insert_child_relation_sync(kOwner, "run-1", 2, child1_pub).status,
              ProgramChildRelationStatus::Applied);

    auto child1_disp  = child1_pub;
    child1_disp.state = ProgramChildState::Dispatched;
    SqliteStoreShadowAccess::set_next_write_plan_hook(sql_store, add_matching_move_expectations);
    ASSERT_EQ(mem_store.update_child_relation_sync(kOwner, "run-1", 2, 1, child1_disp).status,
              ProgramChildRelationStatus::Applied);
    ASSERT_EQ(sql_store.update_child_relation_sync(kOwner, "run-1", 2, 1, child1_disp).status,
              ProgramChildRelationStatus::Applied);

    const auto child2_pub =
        mv3::child_record("child-2", mv3::leaf_grant(), "run-1", 1, ProgramChildState::Publishing);
    SqliteStoreShadowAccess::set_next_write_plan_hook(sql_store, add_matching_move_expectations);
    ASSERT_EQ(mem_store.insert_child_relation_sync(kOwner, "run-1", 2, child2_pub).status,
              ProgramChildRelationStatus::Applied);
    ASSERT_EQ(sql_store.insert_child_relation_sync(kOwner, "run-1", 2, child2_pub).status,
              ProgramChildRelationStatus::Applied);

    InMemoryStoreShadowAccess::set_plan_hook(mem_store, {});

    const auto taken_run     = sql_store.load_sync(kOwner, "run-1");
    const auto taken_journal = sql_store.latest_sync(kOwner, "run-1");
    const auto taken_lineage = sql_store.load_run_lineage_sync(kOwner, "run-1");
    ASSERT_TRUE(taken_run.has_value());
    ASSERT_TRUE(taken_journal.has_value());
    ASSERT_TRUE(taken_lineage.has_value());

    test_support::ShadowSubjects subjects;
    subjects.owner                       = std::string(kOwner);
    subjects.runs                        = {"run-1"};
    subjects.lineages                    = {lineage_id};
    subjects.lineage_heads[lineage_id]   = {start.run_lineage->id(), step2.run_lineage->id(), taken_lineage->id()};
    subjects.children                    = {"child-1", "child-2"};
    compare_store_public_reads(mem_store, sql_store, subjects, "after matching expectation commits");

    // Part 2: Different expectation and move on the same ref are refused before writing on both stores.
    const auto expect_mem_refused = [&](std::string_view label, auto&& fn) {
        bool caught = false;
        try {
            (void)fn();
            ADD_FAILURE() << label << ": expected ShadowDisagreement, succeeded";
        } catch (const ShadowDisagreement& err) {
            caught = true;
            EXPECT_EQ(err.failure(), ShadowFailure::StageVerdict) << label << ": " << err.what();
            EXPECT_EQ(err.verdict(), std::optional<mv3::VerdictKind>{mv3::VerdictKind::ConflictingRefExpectation})
                << label << ": " << err.what();
        } catch (const std::exception& err) {
            ADD_FAILURE() << label << ": expected ShadowDisagreement, caught: " << err.what();
        }
        EXPECT_TRUE(caught) << label;
    };

    const auto verify_refused_both = [&](std::string_view label,
                                         const SqliteStoreShadowAccess::WritePlanHook& conflict_hook,
                                         auto&& mem_fn, auto&& sql_fn) {
        const std::string mem_fp_before  = test_support::fingerprint(mem_store, subjects);
        const std::string sql_dig_before = digest_all_tables(db);

        InMemoryStoreShadowAccess::set_plan_hook(mem_store, conflict_hook);
        expect_mem_refused(label, mem_fn);
        InMemoryStoreShadowAccess::set_plan_hook(mem_store, {});
        EXPECT_EQ(test_support::fingerprint(mem_store, subjects), mem_fp_before) << label;

        bool stage_hook_ran = false;
        SqliteStoreShadowAccess::set_next_write_plan_hook(sql_store, conflict_hook);
        SqliteStoreShadowAccess::set_next_stage_hook(sql_store, [&](SqliteStage& stage) {
            stage_hook_ran = true;
            SqliteStoreShadowAccess::reset_statement_count(sql_store);
            const auto check_verdict = stage.check();
            EXPECT_FALSE(check_verdict.ok()) << label;
            EXPECT_EQ(check_verdict.kind, mv3::VerdictKind::ConflictingRefExpectation) << label;
            EXPECT_EQ(SqliteStoreShadowAccess::statement_count(sql_store), 0U) << label;
            SqliteStoreShadowAccess::reset_statement_count(sql_store);
        });
        expect_sqlite_stage_refused(label, mv3::VerdictKind::ConflictingRefExpectation, sql_fn);
        EXPECT_TRUE(stage_hook_ran) << label;
        EXPECT_EQ(SqliteStoreShadowAccess::statement_count(sql_store), 1U) << label;
        EXPECT_NE(sqlite3_get_autocommit(db), 0) << label;
        EXPECT_EQ(SqliteStoreShadowAccess::last_stage_committed(sql_store), std::optional<bool>{false}) << label;
        EXPECT_EQ(digest_all_tables(db), sql_dig_before) << label;
    };

    auto step4 = mv3::next_pub(ProgramTransitionPublication{*taken_run, *taken_journal, {}, {}}, 40);
    mv3::attach_same_generation_lineage(step4, *taken_lineage);
    verify_refused_both(
        "publication conflicting run expectation",
        [](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.run_moves.size(), 1U);
            ASSERT_TRUE(plan.run_moves[0].expected.has_value());
            mv3::RefTuple wrong = *plan.run_moves[0].expected;
            wrong.fence         = *wrong.fence + 1;
            plan.read_refs.push_back(mv3::PlannedReadRef{record_v3::StreamKind::Run, plan.run_moves[0].run, wrong});
        },
        [&] { return mem_store.compare_publish_sync(kOwner, taken_journal->id, 2, step4); },
        [&] { return sql_store.compare_publish_sync(kOwner, taken_journal->id, 2, step4); });

    verify_refused_both(
        "takeover conflicting lineage expectation",
        [](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.lineage_moves.size(), 1U);
            ASSERT_TRUE(plan.lineage_moves[0].expected.has_value());
            plan.read_refs.push_back(
                mv3::PlannedReadRef{record_v3::StreamKind::Lineage, plan.lineage_moves[0].lineage, std::nullopt});
        },
        [&] { return mem_store.compare_publish_takeover_sync(kOwner, "run-1", taken_journal->id, 2); },
        [&] { return sql_store.compare_publish_takeover_sync(kOwner, "run-1", taken_journal->id, 2); });

    auto child2_disp  = child2_pub;
    child2_disp.state = ProgramChildState::Dispatched;
    verify_refused_both(
        "relation update conflicting relation expectation",
        [](mv3::WritePlan& plan) {
            ASSERT_EQ(plan.relation_moves.size(), 1U);
            ASSERT_TRUE(plan.relation_moves[0].expected.has_value());
            mv3::RefTuple wrong = *plan.relation_moves[0].expected;
            wrong.sequence += 1;
            plan.read_refs.push_back(
                mv3::PlannedReadRef{record_v3::StreamKind::Relation, plan.relation_moves[0].subject.ordinal, wrong});
        },
        [&] { return mem_store.update_child_relation_sync(kOwner, "run-1", 2, 1, child2_disp); },
        [&] { return sql_store.update_child_relation_sync(kOwner, "run-1", 2, 1, child2_disp); });

    compare_store_public_reads(mem_store, sql_store, subjects, "after refused conflicting expectations");
}

TEST(SqliteV3WriterTest, ArmedFaultsOnSeparateStoresAndDatabasesFailIndependently) {
    // Two file-backed databases, each with its own store and armed fault.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-fault-iso-");
        const std::string                          path_a = dir.file("store-a.db");
        const std::string                          path_b = dir.file("store-b.db");
        ShadowHookGuard                            guard_a(path_a);
        ShadowHookGuard                            guard_b(path_b);

        SQLiteProgramTransitionStore store_a(path_a, v3_options());
        SQLiteProgramTransitionStore store_b(path_b, v3_options());
        sqlite3*                     db_a = SqliteStoreShadowAccess::database_handle(store_a);
        sqlite3*                     db_b = SqliteStoreShadowAccess::database_handle(store_b);

        const auto start_a = mv3::first_pub("run-a", mv3::solo_budget(), 10);
        const auto start_b = mv3::first_pub("run-b", mv3::solo_budget(), 10);
        ASSERT_EQ(store_a.compare_publish_sync(kOwner, {}, 1, start_a), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store_b.compare_publish_sync(kOwner, {}, 1, start_b), ProgramTransitionPublishResult::Published);
        const std::string snap_a = digest_all_tables(db_a);

        // A fault armed on store_a never fires on store_b.
        SqliteStoreShadowAccess::arm_v3_fault(store_a, ProgramTransitionFaultPoint::AfterRunSegment);
        EXPECT_TRUE(SqliteStoreShadowAccess::has_armed_v3_fault(store_a));
        EXPECT_FALSE(SqliteStoreShadowAccess::has_armed_v3_fault(store_b));

        const auto step2_b = mv3::next_pub(start_b, 20);
        ASSERT_EQ(store_b.compare_publish_sync(kOwner, start_b.journal_record.id, 1, step2_b),
                  ProgramTransitionPublishResult::Published);
        EXPECT_TRUE(SqliteStoreShadowAccess::has_armed_v3_fault(store_a));
        const std::string snap_b = digest_all_tables(db_b);

        // Arm a distinct fault on store_b while store_a remains armed; each fails at its own point independently.
        SqliteStoreShadowAccess::arm_v3_fault(store_b, ProgramTransitionFaultPoint::BeforeCommit);
        EXPECT_TRUE(SqliteStoreShadowAccess::has_armed_v3_fault(store_a));
        EXPECT_TRUE(SqliteStoreShadowAccess::has_armed_v3_fault(store_b));

        const auto step3_b = mv3::next_pub(step2_b, 30);
        try {
            (void)store_b.compare_publish_sync(kOwner, step2_b.journal_record.id, 1, step3_b);
            FAIL() << "expected ProgramTransitionInjectedFault on store_b";
        } catch (const ProgramTransitionInjectedFault& err) {
            EXPECT_EQ(err.point(), ProgramTransitionFaultPoint::BeforeCommit);
        }
        EXPECT_FALSE(SqliteStoreShadowAccess::has_armed_v3_fault(store_b));
        EXPECT_TRUE(SqliteStoreShadowAccess::has_armed_v3_fault(store_a));
        EXPECT_NE(sqlite3_get_autocommit(db_b), 0);
        EXPECT_EQ(digest_all_tables(db_b), snap_b);

        const auto step2_a = mv3::next_pub(start_a, 20);
        try {
            (void)store_a.compare_publish_sync(kOwner, start_a.journal_record.id, 1, step2_a);
            FAIL() << "expected ProgramTransitionInjectedFault on store_a";
        } catch (const ProgramTransitionInjectedFault& err) {
            EXPECT_EQ(err.point(), ProgramTransitionFaultPoint::AfterRunSegment);
        }
        EXPECT_FALSE(SqliteStoreShadowAccess::has_armed_v3_fault(store_a));
        EXPECT_NE(sqlite3_get_autocommit(db_a), 0);
        EXPECT_EQ(digest_all_tables(db_a), snap_a);

        ASSERT_EQ(store_a.compare_publish_sync(kOwner, start_a.journal_record.id, 1, step2_a),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store_b.compare_publish_sync(kOwner, step2_b.journal_record.id, 1, step3_b),
                  ProgramTransitionPublishResult::Published);
    }

    // Two private in-memory databases share the exact path ":memory:" (including after path normalization),
    // yet each store owns its own fault state and fails independently.
    {
        SQLiteProgramTransitionStore mem_a(":memory:", v3_options());
        SQLiteProgramTransitionStore mem_b(":memory:", v3_options());
        sqlite3*                     db_a = SqliteStoreShadowAccess::database_handle(mem_a);
        sqlite3*                     db_b = SqliteStoreShadowAccess::database_handle(mem_b);

        const auto start_a = mv3::first_pub("run-a", mv3::solo_budget(), 10);
        const auto start_b = mv3::first_pub("run-b", mv3::solo_budget(), 10);
        ASSERT_EQ(mem_a.compare_publish_sync(kOwner, {}, 1, start_a), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(mem_b.compare_publish_sync(kOwner, {}, 1, start_b), ProgramTransitionPublishResult::Published);
        const std::string snap_a = digest_all_tables(db_a);

        SqliteStoreShadowAccess::arm_v3_fault(mem_a, ProgramTransitionFaultPoint::AfterRunSegment);
        EXPECT_TRUE(SqliteStoreShadowAccess::has_armed_v3_fault(mem_a));
        EXPECT_FALSE(SqliteStoreShadowAccess::has_armed_v3_fault(mem_b));

        const auto step2_b = mv3::next_pub(start_b, 20);
        EXPECT_NO_THROW({
            EXPECT_EQ(mem_b.compare_publish_sync(kOwner, start_b.journal_record.id, 1, step2_b),
                      ProgramTransitionPublishResult::Published);
        });
        EXPECT_TRUE(SqliteStoreShadowAccess::has_armed_v3_fault(mem_a));
        const std::string snap_b = digest_all_tables(db_b);

        SqliteStoreShadowAccess::arm_v3_fault(mem_b, ProgramTransitionFaultPoint::BeforeCommit);
        EXPECT_TRUE(SqliteStoreShadowAccess::has_armed_v3_fault(mem_a));
        EXPECT_TRUE(SqliteStoreShadowAccess::has_armed_v3_fault(mem_b));

        const auto step2_a = mv3::next_pub(start_a, 20);
        try {
            (void)mem_a.compare_publish_sync(kOwner, start_a.journal_record.id, 1, step2_a);
            FAIL() << "expected ProgramTransitionInjectedFault on mem_a";
        } catch (const ProgramTransitionInjectedFault& err) {
            EXPECT_EQ(err.point(), ProgramTransitionFaultPoint::AfterRunSegment);
        }
        EXPECT_FALSE(SqliteStoreShadowAccess::has_armed_v3_fault(mem_a));
        EXPECT_TRUE(SqliteStoreShadowAccess::has_armed_v3_fault(mem_b));
        EXPECT_EQ(digest_all_tables(db_a), snap_a);

        const auto step3_b = mv3::next_pub(step2_b, 30);
        try {
            (void)mem_b.compare_publish_sync(kOwner, step2_b.journal_record.id, 1, step3_b);
            FAIL() << "expected ProgramTransitionInjectedFault on mem_b";
        } catch (const ProgramTransitionInjectedFault& err) {
            EXPECT_EQ(err.point(), ProgramTransitionFaultPoint::BeforeCommit);
        }
        EXPECT_FALSE(SqliteStoreShadowAccess::has_armed_v3_fault(mem_b));
        EXPECT_EQ(digest_all_tables(db_b), snap_b);

        ASSERT_EQ(mem_a.compare_publish_sync(kOwner, start_a.journal_record.id, 1, step2_a),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(mem_b.compare_publish_sync(kOwner, step2_b.journal_record.id, 1, step3_b),
                  ProgramTransitionPublishResult::Published);
        EXPECT_FALSE(mem_a.load_sync(kOwner, "run-b").has_value());
        EXPECT_FALSE(mem_b.load_sync(kOwner, "run-a").has_value());
    }
}

TEST(SqliteV3WriterTest, OlderBinaryGuardTriggersRefuseUnstampedWritesAndV2RelationChildTargetsV3) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-");
    const std::string                          db_path = dir.file("guard.db");
    ShadowHookGuard                            guard(db_path);

    SQLiteProgramTransitionStore::Options v2_opts;
    v2_opts.write_format = 2;
    {
        SQLiteProgramTransitionStore store(db_path, v2_opts);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("v2-parent", mv3::parent_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
    }

    struct RawSqliteClose {
        sqlite3* db = nullptr;
        ~RawSqliteClose() { close(); }
        void close() noexcept {
            if (db) {
                sqlite3_close(db);
                db = nullptr;
            }
        }
    };

    const auto run_raw = [](sqlite3* db, std::string_view sql) -> std::pair<int, std::string> {
        sqlite3_stmt* stmt = nullptr;
        const int     prep = sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &stmt, nullptr);
        if (prep != SQLITE_OK) {
            std::string msg = sqlite3_errmsg(db) ? sqlite3_errmsg(db) : "";
            if (stmt) sqlite3_finalize(stmt);
            return {prep, msg};
        }
        const int   step = sqlite3_step(stmt);
        std::string msg  = sqlite3_errmsg(db) ? sqlite3_errmsg(db) : "";
        sqlite3_finalize(stmt);
        return {step, msg};
    };

    {
        RawSqliteClose raw;
        ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &raw.db, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
        ASSERT_NE(raw.db, nullptr);

        EXPECT_EQ(query_i64(raw.db,
                            "SELECT COUNT(*) FROM sqlite_master "
                            "WHERE type = 'trigger' AND name LIKE 'neograph_guard_v2_%'"),
                  static_cast<std::int64_t>(schema::kCreateOlderBinaryGuardTriggerStatements.size()));
        EXPECT_EQ(schema::kCreateOlderBinaryGuardTriggerStatements.size(), 48U);

        const std::string snap = digest_all_tables(raw.db);
        EXPECT_EQ(query_i64(raw.db, "SELECT COUNT(*) FROM program_transition_run_heads_v2"), 1);

        const char* kInsertSql =
            "INSERT INTO program_execution_leases_v1(owner_scope, run_id, lease_id, lease_bytes) "
            "VALUES('guard-owner', 'v2-parent', 'lease-1', X'01');";
        const char* kUpdateSql = "UPDATE program_transition_run_heads_v2 SET migration_plan_bytes = X'00';";
        const char* kDeleteSql = "DELETE FROM program_transition_run_heads_v2;";

        // (a) Unstamped raw connection without neograph_writer_generation() fails INSERT/UPDATE/DELETE.
        for (const char* sql : {kInsertSql, kUpdateSql, kDeleteSql}) {
            const auto [rc, err] = run_raw(raw.db, sql);
            EXPECT_EQ(rc & 0xff, SQLITE_ERROR) << sql << " (" << err << ")";
        }
        EXPECT_EQ(digest_all_tables(raw.db), snap);

        // (b) Stale generation (0) fails with SQLITE_CONSTRAINT + guard message; current generation succeeds.
        const std::string fn_name(schema::kWriterGenerationFunctionName);
        ASSERT_EQ(sqlite3_create_function_v2(
                      raw.db, fn_name.c_str(), 0, SQLITE_UTF8, nullptr,
                      [](sqlite3_context* ctx, int, sqlite3_value**) { sqlite3_result_int64(ctx, 0); }, nullptr,
                      nullptr, nullptr),
                  SQLITE_OK);
        for (const char* sql : {kInsertSql, kUpdateSql, kDeleteSql}) {
            const auto [rc, err] = run_raw(raw.db, sql);
            EXPECT_EQ(rc & 0xff, SQLITE_CONSTRAINT) << sql << " (" << err << ")";
            EXPECT_NE(err.find("neograph: database requires a newer NeoGraph binary"), std::string::npos) << err;
        }
        EXPECT_EQ(digest_all_tables(raw.db), snap);

        SqliteStoreShadowAccess::register_writer_generation(raw.db);
        {
            const auto [rc, err] = run_raw(raw.db, kInsertSql);
            EXPECT_EQ(rc, SQLITE_DONE) << err;
        }
        {
            const auto [rc, err] = run_raw(raw.db,
                                           "UPDATE program_execution_leases_v1 SET lease_id = 'lease-2' "
                                           "WHERE owner_scope = 'guard-owner' AND run_id = 'v2-parent';");
            EXPECT_EQ(rc, SQLITE_DONE) << err;
        }
        {
            const auto [rc, err] = run_raw(raw.db,
                                           "DELETE FROM program_execution_leases_v1 "
                                           "WHERE owner_scope = 'guard-owner' AND run_id = 'v2-parent';");
            EXPECT_EQ(rc, SQLITE_DONE) << err;
        }
        EXPECT_EQ(digest_all_tables(raw.db), snap);

        // (c) Dropping all 48 triggers heals cleanly on reopen.
        std::vector<std::string> trigger_names;
        sqlite3_stmt*            qstmt = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(raw.db,
                                     "SELECT name FROM sqlite_master "
                                     "WHERE type = 'trigger' AND name LIKE 'neograph_guard_v2_%' ORDER BY name;",
                                     -1, &qstmt, nullptr),
                  SQLITE_OK);
        while (sqlite3_step(qstmt) == SQLITE_ROW) {
            const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(qstmt, 0));
            if (txt) trigger_names.emplace_back(txt);
        }
        sqlite3_finalize(qstmt);
        ASSERT_EQ(trigger_names.size(), 48U);
        for (const auto& name : trigger_names) {
            exec_sql(raw.db, "DROP TRIGGER IF EXISTS main.\"" + name + "\";");
        }
        EXPECT_EQ(query_i64(raw.db,
                            "SELECT COUNT(*) FROM sqlite_master "
                            "WHERE type = 'trigger' AND name LIKE 'neograph_guard_v2_%'"),
                  0);
        raw.close();
    }

    {
        SQLiteProgramTransitionStore reopened(db_path, v2_opts);
        EXPECT_EQ(query_i64(SqliteStoreShadowAccess::database_handle(reopened),
                            "SELECT COUNT(*) FROM sqlite_master "
                            "WHERE type = 'trigger' AND name LIKE 'neograph_guard_v2_%'"),
                  48);
    }

    // (d) write_format=2 relation/publication touching a v3 child run or v3 lineage refuses cleanly.
    const std::string path2 = dir.file("v2-rel-child-v3.db");
    ShadowHookGuard   guard2(path2);
    {
        SQLiteProgramTransitionStore v3_store(path2, v3_options());
        ASSERT_EQ(
            v3_store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("v3-child-nolin", mv3::solo_budget(), 10)),
            ProgramTransitionPublishResult::Published);
        auto v3_child_pub = mv3::first_pub("v3-child", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(v3_child_pub);
        ASSERT_EQ(v3_store.compare_publish_sync(kOwner, {}, 1, v3_child_pub), ProgramTransitionPublishResult::Published);
        const auto v3_spawn_target = mv3::with_run_data(
            mv3::first_pub("v3-spawn-target", mv3::leaf_grant(), 10), [](ProgramRunRecordData& data) {
                auto inv          = data.invocation;
                inv.parent_run_id = "v2-parent-2";
                data.invocation   = std::move(inv);
                data.child_depth  = 1;
            });
        ASSERT_EQ(v3_store.compare_publish_sync(kOwner, {}, 1, v3_spawn_target),
                  ProgramTransitionPublishResult::Published);
    }

    SQLiteProgramTransitionStore v2_store(path2, v2_opts);
    sqlite3*                     db2 = SqliteStoreShadowAccess::database_handle(v2_store);
    ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("v2-parent", mv3::parent_budget(), 10)),
              ProgramTransitionPublishResult::Published);

    const std::string snap1 = digest_all_tables(db2);
    expect_sqlite_v3_error("insert relation targeting v3 child without lineage",
                           SqliteV3ErrorReason::V3StreamUnderWriteFormat2, [&] {
                               (void)v2_store.insert_child_relation_sync(
                                   kOwner, "v2-parent", 1,
                                   mv3::child_record("v3-child-nolin", mv3::leaf_grant(), "v2-parent", 1,
                                                     ProgramChildState::Publishing));
                           });
    EXPECT_EQ(digest_all_tables(db2), snap1);

    expect_sqlite_v3_error("insert relation targeting v3 child with lineage",
                           SqliteV3ErrorReason::V3StreamUnderWriteFormat2, [&] {
                               (void)v2_store.insert_child_relation_sync(
                                   kOwner, "v2-parent", 1,
                                   mv3::child_record("v3-child", mv3::leaf_grant(), "v2-parent", 1,
                                                     ProgramChildState::Publishing));
                           });
    EXPECT_EQ(digest_all_tables(db2), snap1);

    const auto parent2_pub = mv3::first_pub("v2-parent-2", mv3::parent_budget(), 10);
    ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, parent2_pub), ProgramTransitionPublishResult::Published);
    const auto child2_row =
        mv3::child_record("v2-child-2", mv3::leaf_grant(), "v2-parent-2", 1, ProgramChildState::Publishing);
    ASSERT_EQ(v2_store.insert_child_relation_sync(kOwner, "v2-parent-2", 1, child2_row).status,
              ProgramChildRelationStatus::Applied);
    const auto child2_start =
        mv3::with_run_data(mv3::first_pub("v2-child-2", mv3::leaf_grant(), 10), [](ProgramRunRecordData& data) {
            auto inv          = data.invocation;
            inv.parent_run_id = "v2-parent-2";
            data.invocation   = std::move(inv);
            data.child_depth  = 1;
        });
    ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, child2_start), ProgramTransitionPublishResult::Published);

    // Inject a v3-only lineage stream associated with v2-child-2 while v2-parent-2 holds an open relation to it.
    {
        SqliteV3Codec      codec(db2, mv3::config_with_k(8), false);
        SqliteLayoutSource source(db2);
        auto               child_lin_pub = mv3::first_pub("v2-child-2", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(child_lin_pub);
        child_lin_pub.run_generation.reset();
        const std::string           pub_bytes = child_lin_pub.serialize_canonical();
        const tr::TransitionRequest req{kOwner, {}, 1, child_lin_pub, pub_bytes, nullptr, nullptr, nullptr, nullptr,
                                        false};
        tr::TransitionPlan          tplan;
        tplan.own_relation_read = tr::TransitionPlan::RelationHeadRead{std::nullopt};
        const mv3::PublicationWrite pw{req, tplan, std::nullopt, std::nullopt};

        SqliteStage    stage(db2);
        mv3::WritePlan wp = mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
            return mv3::plan_v3_publication(stage, scoped_layout, codec.write_env(), pw);
        });
        wp.segments.erase(
            std::remove_if(wp.segments.begin(), wp.segments.end(),
                           [](const mv3::PlannedSegment& seg) {
                               return seg.key.kind != record_v3::StreamKind::Lineage;
                           }),
            wp.segments.end());
        for (auto& seg : wp.segments) {
            seg.columns.generation_ordinal.reset();
            seg.columns.peers.clear();
        }
        wp.run_moves.clear();
        wp.effect_rows.clear();
        wp.capsule_rows.clear();
        wp.synthesis_rows.clear();
        wp.generation_rows.clear();
        wp.child_rows.clear();
        wp.relation_moves.clear();
        wp.read_refs.clear();
        wp.edges.clear();
        mv3::apply_v3_write_plan(stage, wp);
        const auto res = commit_sqlite_stage(db2, stage);
        ASSERT_TRUE(res.ok()) << res.verdict.detail;
    }

    const std::string snap2 = digest_all_tables(db2);
    expect_sqlite_v3_error("non-terminal update_child_relation_sync on child with v3 lineage",
                           SqliteV3ErrorReason::V3StreamUnderWriteFormat2, [&] {
                               (void)v2_store.update_child_relation_sync(
                                   kOwner, "v2-parent-2", 1, 1,
                                   mv3::child_record("v2-child-2", mv3::leaf_grant(), "v2-parent-2", 1,
                                                     ProgramChildState::Dispatched));
                           });
    EXPECT_EQ(digest_all_tables(db2), snap2);

    {
        auto child2_done                  = mv3::terminal_pub(child2_start, 20);
        auto c_completed                  = child2_row;
        c_completed.state                 = ProgramChildState::Completed;
        c_completed.terminal_result       = child2_done.run_record.terminal_result();
        child2_done.child_relations       = ProgramChildRelationPart{};
        child2_done.child_relations->completion =
            ProgramChildRelationCompletion{"v2-parent-2", 1, std::nullopt, c_completed};
        expect_sqlite_v3_error("write_format=2 completion publication for child having v3 lineage",
                               SqliteV3ErrorReason::V3StreamUnderWriteFormat2, [&] {
                                   (void)v2_store.compare_publish_sync(kOwner, child2_start.journal_record.id, 1,
                                                                       child2_done);
                               });
        EXPECT_EQ(digest_all_tables(db2), snap2);

        auto v3_spawn_pub =
            mv3::with_run_data(mv3::first_pub("v3-spawn-target", mv3::leaf_grant(), 21),
                               [](ProgramRunRecordData& data) {
                                   auto inv          = data.invocation;
                                   inv.parent_run_id = "v2-parent-2";
                                   data.invocation   = std::move(inv);
                                   data.child_depth  = 1;
                               });
        v3_spawn_pub.child_relations        = ProgramChildRelationPart{};
        v3_spawn_pub.child_relations->spawn = ProgramChildRelationSpawn{
            "v2-parent-2", 1,
            mv3::child_record("v3-spawn-target", mv3::leaf_grant(), "v2-parent-2", 1, ProgramChildState::Dispatched)};
        expect_sqlite_v3_error("write_format=2 spawn publication for child in v3",
                               SqliteV3ErrorReason::V3StreamUnderWriteFormat2, [&] {
                                   (void)v2_store.compare_publish_sync(kOwner, {}, 1, v3_spawn_pub);
                               });
        EXPECT_EQ(digest_all_tables(db2), snap2);
    }
}

TEST(SqliteV3WriterTest, SeededRunContinuationTakeoverChildCloseRelationDuplicateEffectAndFaultRollback) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-writer-seed-");
    const std::string                          db_path = dir.file("seed-deep.db");
    ShadowHookGuard                            guard(db_path);

    SQLiteProgramTransitionStore::Options v2_opts;
    v2_opts.write_format = 2;

    // Seed fixtures prepared under write_format = 2:
    auto cont1 = mv3::first_pub("v2-cont", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(cont1);
    auto cont2 = mv3::next_pub(cont1, 20);
    mv3::attach_same_generation_lineage(cont2, *cont1.run_lineage);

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

    const auto eff1     = mv3::first_pub("v2-eff", mv3::solo_budget(), 10);
    const auto eff2     = interrupted_effect_with_id(eff1, "effect-one", 20);
    const auto eff2_res = resume_after_effect(eff2, 25);

    auto tk1 = mv3::with_run_data(mv3::first_pub("v2-tk-lease", mv3::solo_budget(), 10),
                                  [](ProgramRunRecordData& d) { d.recorded_binding_set_fingerprint = mv3::digest('4'); });
    mv3::attach_initial_lineage(tk1);
    const auto tk_lease = mv3::lease_for(tk1, mv3::digest('6'));

    const auto tk_int1 = mv3::first_pub("v2-tk-interrupted", mv3::solo_budget(), 10);
    const auto tk_int2 = mv3::interrupted_effect_pub(tk_int1);

    auto rel_par = mv3::first_pub("v2-rel-par", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(rel_par);
    const auto rel_kid_row =
        mv3::child_record("v2-rel-kid1", mv3::leaf_grant(), "v2-rel-par", 1, ProgramChildState::Dispatched);
    auto rel_kid = mv3::with_run_data(mv3::first_pub("v2-rel-kid1", mv3::leaf_grant(), 20, "v2-rel-par", 1),
                                      [](ProgramRunRecordData&) {});
    attach_initial_lineage_with_depth(rel_kid);
    const auto rel_stand_par = mv3::first_pub("v2-standalone-par", mv3::parent_budget(), 10);
    const auto rel_stand_row =
        mv3::child_record("v2-standalone-kid", mv3::leaf_grant(), "v2-standalone-par", 1, ProgramChildState::Dispatched);

    auto own_par = mv3::first_pub("v2-own-close-par", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(own_par);
    const auto own_kid_row =
        mv3::child_record("v2-own-kid", mv3::leaf_grant(), "v2-own-close-par", 1, ProgramChildState::Dispatched);
    auto own_kid_done = mv3::child_record("v2-own-kid", mv3::leaf_grant(), "v2-own-close-par", 1, ProgramChildState::Cancelled);
    own_kid_done.terminal_result = record_v3_cases::relation_child_result("v2-own-kid", ProgramTerminalStatus::Cancelled);

    auto fault1 = mv3::first_pub("v2-fault", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(fault1);

    {
        SQLiteProgramTransitionStore v2_store(db_path, v2_opts);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, cont1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, cont1.journal_record.id, 1, cont2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, eff1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, eff1.journal_record.id, 1, eff2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, eff2.journal_record.id, 1, eff2_res),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_execution_sync(kOwner, {}, 1, tk1, std::nullopt, tk_lease),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, tk_int1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, tk_int1.journal_record.id, 1, tk_int2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, rel_par), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.insert_child_relation_sync(kOwner, "v2-rel-par", 1, rel_kid_row).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, rel_kid), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, rel_stand_par),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.insert_child_relation_sync(kOwner, "v2-standalone-par", 1, rel_stand_row).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, own_par), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.insert_child_relation_sync(kOwner, "v2-own-close-par", 1, own_kid_row).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v2_store.update_child_relation_sync(kOwner, "v2-own-close-par", 1, std::nullopt, own_kid_done).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, fault1), ProgramTransitionPublishResult::Published);
    }

    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path, [](record_v3::Configuration& cfg) { cfg.restart_frame_k = 2; });
    SQLiteProgramTransitionStore store(db_path, v3_options());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);

    // 1. Multi-step continuation (seed + 2 continuations across K=2 frame boundary), hints, and from_v2 invariants.
    {
        auto cont3 = mv3::next_pub(cont2, 30);
        mv3::attach_same_generation_lineage(cont3, *cont2.run_lineage);
        auto cont4 = mv3::next_pub(cont3, 40);
        mv3::attach_same_generation_lineage(cont4, *cont3.run_lineage);
        auto cont5 = mv3::next_pub(cont4, 50);
        mv3::attach_same_generation_lineage(cont5, *cont4.run_lineage);

        ASSERT_EQ(store.compare_publish_sync(kOwner, cont2.journal_record.id, 1, cont3),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(kOwner, cont3.journal_record.id, 1, cont4),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(kOwner, cont4.journal_record.id, 1, cont5),
                  ProgramTransitionPublishResult::Published);
        ASSERT_TRUE(store.own_head_hint(kOwner, "v2-cont").has_value());
        EXPECT_EQ(store.own_head_hint(kOwner, "v2-cont")->journal_record.id, cont5.journal_record.id);
        EXPECT_EQ(query_i64(db,
                            "SELECT from_v2 FROM run_ref WHERE run_ordinal = "
                            "(SELECT ordinal FROM run WHERE run_id = 'v2-cont')"),
                  1);
        EXPECT_EQ(query_i64(db,
                            "SELECT MIN(sequence) FROM run_segment WHERE run_ordinal = "
                            "(SELECT ordinal FROM run WHERE run_id = 'v2-cont')"),
                  3);
        EXPECT_EQ(query_i64(db,
                            "SELECT MAX(sequence) FROM run_segment WHERE run_ordinal = "
                            "(SELECT ordinal FROM run WHERE run_id = 'v2-cont')"),
                  5);
        EXPECT_EQ(query_i64(db,
                            "SELECT from_v2 FROM lineage_ref WHERE lineage_ordinal = "
                            "(SELECT ordinal FROM lineage WHERE lineage_id = '" +
                                cont2.run_lineage->lineage_id() + "')"),
                  1);
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "v2-cont"));
    }

    // 2. Duplicate v2 effect_id rejected across v2->v3 seam; new effect_id succeeds and cannot be repeated in v3.
    {
        const auto eff_dup = interrupted_effect_with_id(eff2_res, "effect-one", 30);
        EXPECT_EQ(store.compare_publish_sync(kOwner, eff2_res.journal_record.id, 1, eff_dup),
                  ProgramTransitionPublishResult::Conflict);

        const auto eff3 = interrupted_effect_with_id(eff2_res, "eff-v3-2", 31);
        ASSERT_EQ(store.compare_publish_sync(kOwner, eff2_res.journal_record.id, 1, eff3),
                  ProgramTransitionPublishResult::Published);

        const auto eff3_res = resume_after_effect(eff3, 32);
        ASSERT_EQ(store.compare_publish_sync(kOwner, eff3.journal_record.id, 1, eff3_res),
                  ProgramTransitionPublishResult::Published);

        const auto eff4_dup = interrupted_effect_with_id(eff3_res, "eff-v3-2", 33);
        EXPECT_EQ(store.compare_publish_sync(kOwner, eff3_res.journal_record.id, 1, eff4_dup),
                  ProgramTransitionPublishResult::Conflict);
    }

    // 3. Takeover seeding with kept v2 lease + v2 lineage, and takeover seeding with v2 terminal_result.
    {
        EXPECT_EQ(store.compare_publish_takeover_sync(kOwner, "v2-tk-lease", tk1.journal_record.id, 1),
                  ProgramTransitionPublishResult::Conflict);
        ASSERT_EQ(store.compare_publish_takeover_execution_sync(kOwner, "v2-tk-lease", tk1.journal_record.id, 1, tk_lease),
                  ProgramTransitionPublishResult::Published);
        EXPECT_FALSE(store.load_execution_lease_sync(kOwner, "v2-tk-lease").has_value());
        const auto loaded = store.load_sync(kOwner, "v2-tk-lease");
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(loaded->continuation().fence, 2U);
        EXPECT_EQ(query_i64(db,
                            "SELECT from_v2 FROM run_ref WHERE run_ordinal = "
                            "(SELECT ordinal FROM run WHERE run_id = 'v2-tk-lease')"),
                  1);
        EXPECT_EQ(query_i64(db,
                            "SELECT from_v2 FROM lineage_ref WHERE lineage_ordinal = "
                            "(SELECT ordinal FROM lineage WHERE lineage_id = '" +
                                tk1.run_lineage->lineage_id() + "')"),
                  1);
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "v2-tk-lease"));

        ASSERT_EQ(store.compare_publish_takeover_sync(kOwner, "v2-tk-interrupted", tk_int2.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
        const auto loaded_int = store.load_sync(kOwner, "v2-tk-interrupted");
        ASSERT_TRUE(loaded_int.has_value());
        EXPECT_EQ(loaded_int->continuation().fence, 2U);
        ASSERT_TRUE(loaded_int->terminal_result().has_value());
        EXPECT_EQ(loaded_int->terminal_result()->id(), tk_int2.run_record.terminal_result()->id());
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "v2-tk-interrupted"));
    }

    // 4. Closing a v2-open child under v3 (parent_run_is_v2), standalone relation seeding, and OwnClosedRelation seeding.
    {
        auto kid_done = mv3::terminal_pub(rel_kid, 30);
        mv3::attach_same_generation_lineage(kid_done, *rel_kid.run_lineage);
        auto kid_closed_row =
            mv3::child_record("v2-rel-kid1", mv3::leaf_grant(), "v2-rel-par", 1, ProgramChildState::Completed);
        kid_closed_row.terminal_result     = kid_done.run_record.terminal_result();
        kid_done.child_relations           = ProgramChildRelationPart{};
        kid_done.child_relations->completion =
            ProgramChildRelationCompletion{"v2-rel-par", 1, std::nullopt, kid_closed_row};
        ASSERT_EQ(store.compare_publish_sync(kOwner, rel_kid.journal_record.id, 1, kid_done),
                  ProgramTransitionPublishResult::Published);

        // Parent run stayed in v2 while its relation stream seeded to v3.
        EXPECT_EQ(query_i64(db,
                            "SELECT COUNT(*) FROM run_ref WHERE run_ordinal = "
                            "(SELECT ordinal FROM run WHERE run_id = 'v2-rel-par')"),
                  0);
        EXPECT_EQ(query_i64(db,
                            "SELECT from_v2 FROM relation_ref WHERE parent_run_ordinal = "
                            "(SELECT ordinal FROM run WHERE run_id = 'v2-rel-par')"),
                  1);

        // Standalone relation update on v2-standalone-par while its parent run is still v2 (parent_run_is_v2).
        auto stand_done = mv3::child_record("v2-standalone-kid", mv3::leaf_grant(), "v2-standalone-par", 1,
                                            ProgramChildState::Cancelled);
        stand_done.terminal_result =
            record_v3_cases::relation_child_result("v2-standalone-kid", ProgramTerminalStatus::Cancelled);
        ASSERT_EQ(store.update_child_relation_sync(kOwner, "v2-standalone-par", 1, std::nullopt, stand_done).status,
                  ProgramChildRelationStatus::Applied);
        EXPECT_EQ(query_i64(db,
                            "SELECT COUNT(*) FROM run_ref WHERE run_ordinal = "
                            "(SELECT ordinal FROM run WHERE run_id = 'v2-standalone-par')"),
                  0);
        EXPECT_EQ(query_i64(db,
                            "SELECT from_v2 FROM relation_ref WHERE parent_run_ordinal = "
                            "(SELECT ordinal FROM run WHERE run_id = 'v2-standalone-par')"),
                  1);

        // OwnClosedRelation seeding: v2-own-close-par terminates and closes its own v2 relation head.
        auto own_done = mv3::terminal_pub(own_par, 40);
        mv3::attach_same_generation_lineage(own_done, *own_par.run_lineage);
        ASSERT_EQ(store.compare_publish_sync(kOwner, own_par.journal_record.id, 1, own_done),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(query_i64(db,
                            "SELECT from_v2 FROM relation_ref WHERE parent_run_ordinal = "
                            "(SELECT ordinal FROM run WHERE run_id = 'v2-own-close-par')"),
                  1);
        const auto closed_head = store.load_child_relation_head_sync(kOwner, "v2-own-close-par");
        ASSERT_TRUE(closed_head.has_value());
        EXPECT_TRUE(closed_head->closed());
    }

    // 5. Fault injection during seeding leaves database in pure v2 (zero v3 rows for v2-fault), then clean retry succeeds.
    {
        auto fault2 = mv3::next_pub(fault1, 20);
        mv3::attach_same_generation_lineage(fault2, *fault1.run_lineage);
        const std::string v2_snap = digest_all_tables(db);

        const std::array<ProgramTransitionFaultPoint, 8> seed_points = {
            ProgramTransitionFaultPoint::AfterValidate,
            ProgramTransitionFaultPoint::AfterEncode,
            ProgramTransitionFaultPoint::AfterRunSegment,
            ProgramTransitionFaultPoint::AfterLineageSegment,
            ProgramTransitionFaultPoint::AfterIndexRows,
            ProgramTransitionFaultPoint::AfterRunRefMove,
            ProgramTransitionFaultPoint::AfterLineageRefMove,
            ProgramTransitionFaultPoint::BeforeCommit,
        };
        for (const auto point : seed_points) {
            SqliteStoreShadowAccess::arm_v3_fault(store, point);
            EXPECT_THROW((void)store.compare_publish_sync(kOwner, fault1.journal_record.id, 1, fault2),
                         ProgramTransitionInjectedFault);
            EXPECT_NE(sqlite3_get_autocommit(db), 0);
            EXPECT_EQ(digest_all_tables(db), v2_snap);
            EXPECT_EQ(query_i64(db,
                                "SELECT COUNT(*) FROM run_ref WHERE run_ordinal = "
                                "(SELECT ordinal FROM run WHERE run_id = 'v2-fault')"),
                      0);
        }
        ASSERT_EQ(store.compare_publish_sync(kOwner, fault1.journal_record.id, 1, fault2),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(query_i64(db,
                            "SELECT from_v2 FROM run_ref WHERE run_ordinal = "
                            "(SELECT ordinal FROM run WHERE run_id = 'v2-fault')"),
                  1);
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "v2-fault"));
    }
}

}  // namespace
}  // namespace neograph::program::detail::sqlite_v3

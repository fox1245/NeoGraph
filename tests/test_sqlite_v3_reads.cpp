#include "fixtures/memory_v3_reads_fixtures.h"
#include "fixtures/sqlite_v3_reads_helper.h"

#include "../core/sha256.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_error.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_writer.h"
#include "transition_validator.h"

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <cstdint>
#include <memory>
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
using test_reads_helper::ParsedLayout;
using test_reads_helper::QueryStmt;
using test_reads_helper::SqliteReadsDb;
using test_reads_helper::compare_sqlite_and_memory_all_reads;
using test_reads_helper::describe_sqlite_v3_layout;
using test_reads_helper::parse_layout_description;
using test_reads_helper::sync_layout_delta_to_sqlite;

constexpr std::string_view kOwner = "owner-a";

struct BothHooksGuard {
    mv3::BothHooks saved;
    BothHooksGuard() : saved(mv3::both_hooks()) {}
    ~BothHooksGuard() { mv3::both_hooks() = saved; }
    BothHooksGuard(const BothHooksGuard&)            = delete;
    BothHooksGuard& operator=(const BothHooksGuard&) = delete;
};

std::string sha256_raw(std::string_view value) {
    const auto d = neograph::detail::sha256_digest(value);
    return std::string(reinterpret_cast<const char*>(d.data()), d.size());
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

void exec_sql_with_two_blobs(sqlite3* db, std::string_view sql, std::string_view blob1, std::string_view blob2) {
    sqlite3_stmt* stmt = nullptr;
    const std::string copy(sql);
    if (sqlite3_prepare_v2(db, copy.c_str(), static_cast<int>(copy.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const char* p1 = blob1.empty() ? "" : blob1.data();
    const char* p2 = blob2.empty() ? "" : blob2.data();
    if (sqlite3_bind_blob(stmt, 1, p1, static_cast<int>(blob1.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_blob(stmt, 2, p2, static_cast<int>(blob2.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

void exec_sql_with_text(sqlite3* db, std::string_view sql, std::string_view text) {
    sqlite3_stmt* stmt = nullptr;
    const std::string copy(sql);
    if (sqlite3_prepare_v2(db, copy.c_str(), static_cast<int>(copy.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const char* ptr = text.empty() ? "" : text.data();
    if (sqlite3_bind_text(stmt, 1, ptr, static_cast<int>(text.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

void exec_sql_with_three_blobs(sqlite3*                           db,
                               std::string_view                   sql,
                               std::string_view                   blob1,
                               std::string_view                   blob2,
                               const std::optional<std::string>&  blob3) {
    sqlite3_stmt* stmt = nullptr;
    const std::string copy(sql);
    if (sqlite3_prepare_v2(db, copy.c_str(), static_cast<int>(copy.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const char* p1 = blob1.empty() ? "" : blob1.data();
    const char* p2 = blob2.empty() ? "" : blob2.data();
    const int   b1 = sqlite3_bind_blob(stmt, 1, p1, static_cast<int>(blob1.size()), SQLITE_TRANSIENT);
    const int   b2 = sqlite3_bind_blob(stmt, 2, p2, static_cast<int>(blob2.size()), SQLITE_TRANSIENT);
    const int   b3 = blob3 ? sqlite3_bind_blob(stmt, 3, blob3->empty() ? "" : blob3->data(),
                                               static_cast<int>(blob3->size()), SQLITE_TRANSIENT)
                           : sqlite3_bind_null(stmt, 3);
    if (b1 != SQLITE_OK || b2 != SQLITE_OK || b3 != SQLITE_OK) {
        sqlite3_finalize(stmt);
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

mv3::WritePlan plan_unchecked_sql(SqliteStage&                        stage,
                                  const SqliteLayoutSource&           source,
                                  const SqliteV3Codec&                codec,
                                  std::string_view                    owner_scope,
                                  std::string_view                    expected_head,
                                  const ProgramTransitionPublication& pub,
                                  const ProgramExecutionLease*        expected_lease = nullptr,
                                  const ProgramExecutionLease*        next_lease     = nullptr,
                                  const GraphMigrationCapsule*        capsule        = nullptr) {
    const std::string                   exp(expected_head);
    const std::string                   bytes = pub.serialize_canonical();
    const transition::TransitionRequest req{owner_scope,
                                            exp,
                                            pub.run_record.continuation().fence,
                                            pub,
                                            bytes,
                                            nullptr,
                                            capsule,
                                            expected_lease,
                                            next_lease,
                                            true};
    transition::TransitionPlan tx;
    tx.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
    return mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) {
        return mv3::plan_v3_publication(stage, scoped_layout, codec.env(), {req, tx, std::nullopt, std::nullopt});
    });
}

mv3::WritePlan plan_unchecked_mem(mv3::Stage&                         stage,
                                  const mv3::MemoryV3Layout&          layout,
                                  const mv3::MemoryV3Codec&           codec,
                                  std::string_view                    owner_scope,
                                  std::string_view                    expected_head,
                                  const ProgramTransitionPublication& pub,
                                  const ProgramExecutionLease*        expected_lease = nullptr,
                                  const ProgramExecutionLease*        next_lease     = nullptr,
                                  const GraphMigrationCapsule*        capsule        = nullptr) {
    const std::string                   exp(expected_head);
    const std::string                   bytes = pub.serialize_canonical();
    const transition::TransitionRequest req{owner_scope,
                                            exp,
                                            pub.run_record.continuation().fence,
                                            pub,
                                            bytes,
                                            nullptr,
                                            capsule,
                                            expected_lease,
                                            next_lease,
                                            true};
    transition::TransitionPlan tx;
    tx.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
    mv3::MemoryV3StageAdapter  sa(stage);
    mv3::MemoryV3LayoutAdapter la(layout);
    return mv3::with_v3_read_scope(la, [&](mv3::V3ScopedLayout scoped_layout) {
        return mv3::plan_v3_publication(sa, scoped_layout, mv3::make_v3_codec_env(codec),
                                        {req, tx, std::nullopt, std::nullopt});
    });
}

template <class Fn>
std::optional<mv3::CorruptReason> corrupt_reason_of(Fn&& fn) {
    try {
        fn();
        return std::nullopt;
    } catch (const mv3::StoredSegmentCorrupt& e) {
        return e.reason();
    }
}

template <class Fn>
std::optional<rv3::RecordV3ErrorCode> record_error_of(Fn&& fn) {
    try {
        fn();
        return std::nullopt;
    } catch (const rv3::RecordV3Error& e) {
        return e.code();
    }
}

template <class Fn>
std::optional<mv3::HistoryReason> history_reason_of(Fn&& fn) {
    try {
        fn();
        return std::nullopt;
    } catch (const mv3::HistoryCorrupt& e) {
        return e.reason();
    }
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
    ed.run_id            = run_id;
    ed.sequence          = sequence;
    ed.predecessor_id    = std::move(predecessor_id);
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

struct DualPlannerWorld {
    std::uint64_t                    k;
    mv3::MemoryV3Storage             mem;
    SqliteReadsDb                    db;
    SqliteV3Codec                    sql_codec;
    SqliteLayoutSource               sql_source;
    std::string                      owner = std::string(kOwner);
    test_support::ShadowSubjects     subjects;

    explicit DualPlannerWorld(std::uint64_t frame_k)
        : k(frame_k),
          mem(mv3::config_with_k(frame_k), mv3::LayoutOptions{3}, mv3::kFixtureKeptScopes),
          sql_codec(db.db, mv3::config_with_k(frame_k), true),
          sql_source(db.db) {
        subjects.owner = owner;
        subjects.afters = {0, 1, 2, 3, 4, 1000};
    }

    std::string head_id(const std::string& run_id) const {
        const mv3::V3Reader reader(sql_codec.env(), sql_source);
        const auto           j = reader.latest(owner, run_id);
        return j ? j->id : std::string();
    }

    void track_pub(const ProgramTransitionPublication& pub) {
        subjects.runs.insert(pub.run_record.run_id());
        if (pub.run_lineage) {
            subjects.lineages.insert(pub.run_lineage->lineage_id());
            subjects.lineage_heads[pub.run_lineage->lineage_id()].insert(pub.run_lineage->id());
        }
        if (pub.fork_source_lineage) {
            subjects.lineages.insert(pub.fork_source_lineage->lineage_id());
            subjects.lineage_heads[pub.fork_source_lineage->lineage_id()].insert(pub.fork_source_lineage->id());
        }
        if (pub.recorded_replay_source_lineage) {
            subjects.lineages.insert(pub.recorded_replay_source_lineage->lineage_id());
            subjects.lineage_heads[pub.recorded_replay_source_lineage->lineage_id()].insert(
                pub.recorded_replay_source_lineage->id());
        }
        for (const auto& ef : pub.effects) {
            subjects.effect_ids.insert(ef.effect().effect_id());
        }
        if (pub.child_relations) {
            if (pub.child_relations->spawn) {
                subjects.runs.insert(pub.child_relations->spawn->parent_run_id);
                subjects.children.insert(pub.child_relations->spawn->child.child_run_id);
            }
            if (pub.child_relations->completion) {
                subjects.runs.insert(pub.child_relations->completion->parent_run_id);
                subjects.children.insert(pub.child_relations->completion->child.child_run_id);
            }
        }
    }

    void write_publication(const std::string&                  step_name,
                           const ProgramTransitionPublication& pub,
                           const ProgramExecutionLease*        expected_lease = nullptr,
                           const ProgramExecutionLease*        next_lease     = nullptr) {
        track_pub(pub);
        const mv3::MemoryV3Reader m_reader(mem);
        const std::string         expected_head = head_id(pub.run_record.run_id());
        const std::uint64_t       fence         = pub.run_record.continuation().fence;
        const auto                bytes =
            transition::prepare_transition(owner, expected_head, fence, pub, nullptr, nullptr, expected_lease, next_lease);
        ASSERT_TRUE(bytes.has_value()) << step_name;

        const auto current_m =
            m_reader.current_run(owner, pub.run_record.run_id(), pub.journal_record.id, true);
        std::optional<transition::CurrentHead> head_m;
        if (current_m) head_m.emplace(current_m->head());
        mv3::MemoryV3Reads                m_reads(mem, owner);
        const transition::TransitionRequest req{
            owner, expected_head, fence, pub, *bytes, nullptr, nullptr, expected_lease, next_lease, true};
        transition::TransitionPlan tx_plan;
        const auto                 verdict = transition::validate_transition(
            req, head_m ? &*head_m : nullptr,
            (current_m && current_m->lease) ? &*current_m->lease : nullptr, m_reads, tx_plan);
        ASSERT_EQ(verdict, transition::TransitionVerdict::Proceed) << step_name;

        std::optional<ProgramChildRelationHead> parent_rel_before;
        std::optional<ProgramChildRelationHead> own_rel_before;
        if (tx_plan.relation_head) {
            parent_rel_before =
                m_reads.relation_head(tx_plan.relation_head->data().parent_run_id,
                                      transition::TransitionReads::Lock::None);
        }
        if (tx_plan.closed_relation_head) {
            own_rel_before =
                m_reads.relation_head(tx_plan.closed_relation_head->data().parent_run_id,
                                      transition::TransitionReads::Lock::None);
        }
        const mv3::PublicationWrite pw{req, tx_plan, parent_rel_before, own_rel_before};

        mv3::Stage                 m_stage_raw = mem.layout().begin_stage();
        mv3::MemoryV3StageAdapter  m_stage(m_stage_raw);
        mv3::MemoryV3LayoutAdapter m_layout(mem.layout());
        const mv3::WritePlan       m_plan = mv3::with_v3_read_scope(m_layout, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(m_stage, scoped_layout, mv3::make_v3_codec_env(mem.codec()), pw);
        });
        mv3::apply_v3_write_plan(m_stage, m_plan);
        ASSERT_TRUE(m_stage_raw.check().ok()) << step_name;
        ASSERT_TRUE(m_stage_raw.commit()) << step_name;

        SqliteStage          s_stage(db.db);
        const mv3::WritePlan s_plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(s_stage, scoped_layout, sql_codec.env(), pw);
        });
        mv3::apply_v3_write_plan(s_stage, s_plan);
        const auto res = commit_sqlite_stage(db.db, s_stage);
        ASSERT_TRUE(res.ok()) << step_name << ": " << res.verdict.detail;
    }

    void write_publication_unchecked(const std::string&                  step_name,
                                     const ProgramTransitionPublication& pub,
                                     const ProgramExecutionLease*        expected_lease = nullptr,
                                     const ProgramExecutionLease*        next_lease     = nullptr,
                                     const GraphMigrationCapsule*        capsule        = nullptr) {
        track_pub(pub);
        const std::string         bytes         = pub.serialize_canonical();
        const std::string         expected_head = head_id(pub.run_record.run_id());
        const transition::TransitionRequest req{
            owner, expected_head, pub.run_record.continuation().fence, pub, bytes, nullptr,
            capsule, expected_lease, next_lease, true};
        transition::TransitionPlan tx_plan;
        const mv3::PublicationWrite pw{req, tx_plan, std::nullopt, std::nullopt};

        mv3::Stage                 m_stage_raw = mem.layout().begin_stage();
        mv3::MemoryV3StageAdapter  m_stage(m_stage_raw);
        mv3::MemoryV3LayoutAdapter m_layout(mem.layout());
        const mv3::WritePlan       m_plan = mv3::with_v3_read_scope(m_layout, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(m_stage, scoped_layout, mv3::make_v3_codec_env(mem.codec()), pw);
        });
        mv3::apply_v3_write_plan(m_stage, m_plan);
        ASSERT_TRUE(m_stage_raw.check().ok()) << step_name;
        ASSERT_TRUE(m_stage_raw.commit()) << step_name;

        SqliteStage          s_stage(db.db);
        const mv3::WritePlan s_plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(s_stage, scoped_layout, sql_codec.env(), pw);
        });
        mv3::apply_v3_write_plan(s_stage, s_plan);
        const auto res = commit_sqlite_stage(db.db, s_stage);
        ASSERT_TRUE(res.ok()) << step_name << ": " << res.verdict.detail;
    }

    void write_takeover(const std::string&                        step_name,
                        const std::string&                        run_id,
                        const ProgramExecutionLease*              expected_lease = nullptr,
                        const std::function<void(mv3::WritePlan&)>& tamper_both  = {}) {
        subjects.runs.insert(run_id);
        const mv3::MemoryV3Reader m_reader(mem);
        const auto                run     = m_reader.run(owner, run_id);
        const auto                journal = m_reader.latest(owner, run_id);
        ASSERT_TRUE(run.has_value() && journal.has_value());
        const auto lin = m_reader.run_lineage(owner, run_id);
        const auto tk  = transition::prepare_takeover(owner, run_id, journal->id, run->continuation().fence, *run,
                                                      *journal, lin);
        ASSERT_TRUE(tk.has_value());
        if (tk->run_lineage) {
            subjects.lineages.insert(tk->run_lineage->lineage_id());
            subjects.lineage_heads[tk->run_lineage->lineage_id()].insert(tk->run_lineage->id());
        }
        const mv3::TakeoverWrite tw{owner, journal->id, run->continuation().fence, *tk, expected_lease};

        mv3::Stage                 m_stage_raw = mem.layout().begin_stage();
        mv3::MemoryV3StageAdapter  m_stage(m_stage_raw);
        mv3::MemoryV3LayoutAdapter m_layout(mem.layout());
        mv3::WritePlan             m_plan = mv3::with_v3_read_scope(m_layout, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_takeover(m_stage, scoped_layout, mv3::make_v3_codec_env(mem.codec()), tw);
        });
        if (tamper_both) tamper_both(m_plan);
        mv3::apply_v3_write_plan(m_stage, m_plan);
        ASSERT_TRUE(m_stage_raw.check().ok()) << step_name;
        ASSERT_TRUE(m_stage_raw.commit()) << step_name;

        SqliteStage    s_stage(db.db);
        mv3::WritePlan s_plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_takeover(s_stage, scoped_layout, sql_codec.env(), tw);
        });
        if (tamper_both) tamper_both(s_plan);
        mv3::apply_v3_write_plan(s_stage, s_plan);
        const auto res = commit_sqlite_stage(db.db, s_stage);
        ASSERT_TRUE(res.ok()) << step_name << ": " << res.verdict.detail;
    }

    void write_relation(const std::string&        step_name,
                        const std::string&        parent_run_id,
                        bool                      is_insert,
                        const ProgramChildRecord& child) {
        subjects.runs.insert(parent_run_id);
        subjects.children.insert(child.child_run_id);
        mv3::MemoryV3Reads         m_reads(mem, owner);
        const mv3::MemoryV3Reader  m_reader(mem);
        const auto                 parent_run = m_reader.run(owner, parent_run_id);
        ASSERT_TRUE(parent_run.has_value());
        const auto planned =
            is_insert
                ? transition::plan_relation_insert(m_reads, owner, parent_run_id, parent_run->continuation().fence,
                                                   child, false)
                : transition::plan_relation_update(m_reads, owner, parent_run_id, parent_run->continuation().fence,
                                                   std::nullopt, child, nullptr);
        ASSERT_EQ(planned.status, ProgramChildRelationStatus::Applied) << step_name;
        const auto head_before = m_reader.child_relation_head(owner, parent_run_id);
        const mv3::RelationWrite rw{owner, *planned.row, *planned.head, head_before, planned.parent_read};

        mv3::Stage                 m_stage_raw = mem.layout().begin_stage();
        mv3::MemoryV3StageAdapter  m_stage(m_stage_raw);
        mv3::MemoryV3LayoutAdapter m_layout(mem.layout());
        const mv3::WritePlan       m_plan = mv3::with_v3_read_scope(m_layout, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(m_stage, scoped_layout, mv3::make_v3_codec_env(mem.codec()), rw);
        });
        mv3::apply_v3_write_plan(m_stage, m_plan);
        ASSERT_TRUE(m_stage_raw.check().ok()) << step_name;
        ASSERT_TRUE(m_stage_raw.commit()) << step_name;

        SqliteStage          s_stage(db.db);
        const mv3::WritePlan s_plan = mv3::with_v3_read_scope(sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(s_stage, scoped_layout, sql_codec.env(), rw);
        });
        mv3::apply_v3_write_plan(s_stage, s_plan);
        const auto res = commit_sqlite_stage(db.db, s_stage);
        ASSERT_TRUE(res.ok()) << step_name << ": " << res.verdict.detail;
    }

    void check_parity(const std::string& step_name) {
        const std::string mem_desc = mem.layout().describe();
        const std::string sql_desc = describe_sqlite_v3_layout(db.db);
        ASSERT_EQ(sql_desc, mem_desc) << step_name;
        compare_sqlite_and_memory_all_reads(mem, sql_codec, sql_source, parse_layout_description(mem_desc), &subjects,
                                            step_name);
    }
};

// ---------------------------------------------------------------------------------------------------------------------
// Shared script differential across restart frame sizes 1, 2 and 8
// ---------------------------------------------------------------------------------------------------------------------

class SqliteV3ReadsDifferential : public ::testing::TestWithParam<std::uint64_t> {};

TEST_P(SqliteV3ReadsDifferential, SharedStepScriptsMatchMemoryByteForByteAndAcrossAllReads) {
    const std::uint64_t frame_k = GetParam();
    const BothHooksGuard guard;

    for (const mv3::DifferentialScript& script : mv3::differential_scripts()) {
        SCOPED_TRACE(std::string(script.name) + " (k=" + std::to_string(frame_k) + ")");

        const mv3::Both*                    active_both = nullptr;
        std::unique_ptr<SqliteReadsDb>      db;
        std::unique_ptr<SqliteV3Codec>      sql_codec;
        std::unique_ptr<SqliteLayoutSource> sql_source;
        ParsedLayout                        prev_parsed;

        mv3::both_hooks().on_step = [&](mv3::Both& b, const std::string& label) {
            if (&b != active_both) {
                active_both = &b;
                db          = std::make_unique<SqliteReadsDb>();
                sql_codec   = std::make_unique<SqliteV3Codec>(db->db, mv3::config_with_k(frame_k), true);
                sql_source  = std::make_unique<SqliteLayoutSource>(db->db);
                prev_parsed = ParsedLayout{};
            }
            const ParsedLayout cur_parsed = parse_layout_description(b.v3.layout().describe());
            sync_layout_delta_to_sqlite(db->db, prev_parsed, cur_parsed);
            prev_parsed = cur_parsed;

            EXPECT_EQ(describe_sqlite_v3_layout(db->db), cur_parsed.raw_text) << script.name << " after: " << label;
            const auto subjects = mv3::subjects_of_both(b);
            compare_sqlite_and_memory_all_reads(b.v3, *sql_codec, *sql_source, cur_parsed, &subjects,
                                                std::string(script.name) + " after: " + label);
            if (label == "the end of the pair") {
                active_both = nullptr;
            }
        };

        std::unique_ptr<mv3::ScopedSimulatedClock> clock;
        if (script.needs_simulated_clock) {
            clock = std::make_unique<mv3::ScopedSimulatedClock>();
        }
        script.run(frame_k);
    }
}

INSTANTIATE_TEST_SUITE_P(FrameSizes, SqliteV3ReadsDifferential, ::testing::Values(1ULL, 2ULL, 8ULL));

// ---------------------------------------------------------------------------------------------------------------------
// Direct SQLite planning & atomic commit parity across restart frame sizes 1, 2 and 8
// ---------------------------------------------------------------------------------------------------------------------

class SqliteV3ReadsPlannerDifferential : public ::testing::TestWithParam<std::uint64_t> {};

TEST_P(SqliteV3ReadsPlannerDifferential, DirectSqlitePlannerMatchesMemoryAcrossMultiGenerationAndFrameBoundaries) {
    const std::uint64_t frame_k = GetParam();
    mv3::ScopedSimulatedClock clock;
    DualPlannerWorld          w(frame_k);

    // 1. Parent run with initial lineage + execution lease.
    auto par1 = mv3::with_run_data(mv3::first_pub("par-1", mv3::parent_budget(), 10), [](ProgramRunRecordData& d) {
        d.recorded_binding_set_fingerprint = mv3::digest('4');
    });
    mv3::attach_initial_lineage(par1);
    const auto par_lease = mv3::lease_for(par1, mv3::digest('6'));
    w.write_publication("1: parent first with lineage and lease", par1, nullptr, &par_lease);
    w.check_parity("1: parent first with lineage and lease");

    // 2. Command increment keeping lease + context publication.
    auto par2                = mv3::next_pub(par1, 20);
    par2.commands            = {mv3::command_for("par-1", 1)};
    par2.context_publication = make_context_pub("par-1", 1);
    mv3::attach_same_generation_lineage(par2, *par1.run_lineage);
    w.write_publication("2: command increment + context + kept lease", par2, &par_lease, &par_lease);
    w.check_parity("2: command increment + context + kept lease");

    // 3. Standalone relation insert.
    const auto x1 = mv3::child_record("child-x1", mv3::leaf_grant(), "par-1", 1, ProgramChildState::Publishing);
    w.write_relation("3: standalone relation insert", "par-1", true, x1);
    w.check_parity("3: standalone relation insert");

    // 4. Child first publication with spawn row + child completion publication.
    auto child_first  = mv3::first_pub("child-p", mv3::child_grant(), 25, "par-1", 1);
    const auto c_row  = mv3::child_record("child-p", mv3::child_grant(), "par-1", 1, ProgramChildState::Dispatched);
    child_first.child_relations        = ProgramChildRelationPart{};
    child_first.child_relations->spawn = ProgramChildRelationSpawn{"par-1", 1, c_row};
    w.write_publication("4a: child spawn publication", child_first);
    w.check_parity("4a: child spawn publication");

    auto child_done                    = mv3::terminal_pub(child_first, 35);
    auto c_done_row                    = c_row;
    c_done_row.state                   = ProgramChildState::Completed;
    c_done_row.terminal_result         = child_done.run_record.terminal_result();
    child_done.child_relations         = ProgramChildRelationPart{};
    child_done.child_relations->completion = ProgramChildRelationCompletion{"par-1", 1, std::nullopt, c_done_row};
    w.write_publication("4b: child completion publication", child_done);
    w.check_parity("4b: child completion publication");

    // 5. Takeover on parent run ending lease while Running.
    w.write_takeover("5: takeover ending lease", "par-1", &par_lease);
    w.check_parity("5: takeover ending lease");

    // 6. Post-takeover increments crossing frame boundaries for k=1, 2, 8.
    ProgramTransitionPublication prev = par2;
    {
        const mv3::V3Reader r(w.sql_codec.env(), w.sql_source);
        const auto          tk_run = *r.run(w.owner, "par-1");
        const auto          tk_j   = *r.latest(w.owner, "par-1");
        prev.run_record            = tk_run;
        prev.journal_record        = tk_j;
        prev.run_lineage           = r.lineage(w.owner, par1.run_lineage->lineage_id());
    }
    for (int i = 2; i <= 9; ++i) {
        auto nxt = mv3::keep_pub(prev, 600 + i * 10, static_cast<std::uint64_t>(i));
        mv3::attach_same_generation_lineage(nxt, *prev.run_lineage);
        w.write_publication("6." + std::to_string(i) + ": post-takeover command increment", nxt);
        w.check_parity("6." + std::to_string(i) + ": post-takeover command increment");
        prev = nxt;
    }

    // 7. Effect increment (interrupted) after post-takeover commands.
    {
        auto             pending = mv3::pending_effect("effect-par-1");
        const auto&      p_run   = prev.run_record;
        const auto       kept    = p_run.remaining_budget();
        const auto       cp      = mv3::checkpoint_of("par-1");
        const auto       fence   = p_run.continuation().fence;
        const auto       attempt = p_run.continuation().attempt;
        auto             journal = ProgramJournalRecord::create(
            {prev.journal_record.id, "par-1", mv3::digest('1'), mv3::digest('2'), prev.journal_record.sequence + 1,
             {"root", ContinuationState::Interrupted, attempt, fence}, kept, {}, cp, 750});

        ProgramResultData result_data;
        result_data.status             = ProgramTerminalStatus::Interrupted;
        result_data.run_id             = "par-1";
        result_data.program_version_id = mv3::digest('1');
        result_data.bundle_id          = mv3::digest('2');
        result_data.attempt            = attempt;
        result_data.output             = neograph::json::object();
        result_data.remaining_budget   = kept;
        result_data.checkpoint         = cp;
        result_data.interrupt          = ProgramInterrupt{"main", pending.core_interrupt_value(), std::nullopt, pending};

        auto data               = mv3::copy_run_record_data(p_run);
        data.continuation       = journal.continuation;
        data.exact_checkpoint   = cp;
        data.pending_effect     = pending;
        data.terminal_result    = ProgramResult::create(std::move(result_data));
        data.journal_head       = journal.id;
        const auto ev_seq       = p_run.event_sequence() + 1;
        const auto ef_seq       = p_run.effect_sequence() + 1;
        data.event_sequence     = ev_seq;
        data.effect_sequence    = ef_seq;
        data.updated_at_ms      = 750;
        ProgramTransitionPublication par_eff{
            ProgramRunRecord::create(std::move(data)),
            std::move(journal),
            {mv3::make_event("par-1", ev_seq, ProgramEventKind::Terminal,
                             ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 750, attempt)},
            {{ef_seq, std::move(pending)}}};
        mv3::attach_same_generation_lineage(par_eff, *prev.run_lineage);
        w.write_publication("7: effect increment (interrupted)", par_eff);
        w.check_parity("7: effect increment (interrupted)");
    }

    // 8. Successor generation (gen = 2) on a new run in the same lineage.
    auto succ = mv3::first_pub("par-2", mv3::parent_budget(), 800);
    {
        const mv3::V3Reader r(w.sql_codec.env(), w.sql_source);
        const auto          lin_prev = *r.lineage(w.owner, par1.run_lineage->lineage_id());
        const auto&         run      = succ.run_record;
        ProgramReplacementReceiptData rd;
        rd.owner_scope                  = std::string(kOwner);
        rd.lineage_id                   = lin_prev.lineage_id();
        rd.source_generation            = lin_prev.active_generation();
        rd.source_generation_id         = lin_prev.active_generation_id();
        rd.source_lineage_head_id       = lin_prev.id();
        rd.source_run_id                = "par-1";
        rd.source_run_record_id         = lin_prev.active_run_record_id();
        rd.source_journal_head          = lin_prev.active_journal_head();
        rd.source_program_version_id    = mv3::digest('1');
        rd.source_bundle_id             = mv3::digest('2');
        rd.checkpoint_coordinate_id     = mv3::digest('8');
        rd.checkpoint_entry_id          = mv3::digest('9');
        rd.handoff_value_identity       = mv3::digest('a');
        rd.target_generation            = lin_prev.active_generation() + 1;
        rd.target_run_id                = "par-2";
        rd.target_program_version_id    = mv3::digest('1');
        rd.target_bundle_id             = mv3::digest('2');
        rd.target_input_identity        = mv3::digest('d');
        rd.target_invocation_id         = mv3::digest('e');
        rd.target_binding_fingerprint   = mv3::digest('f');
        rd.target_initial_run_record_id = run.id();
        rd.target_initial_journal_head  = succ.journal_record.id;
        auto gen = ProgramRunGeneration::create(ProgramRunGenerationData{
            std::string(kOwner), lin_prev.lineage_id(), lin_prev.active_generation() + 1, "par-2", mv3::digest('1'),
            mv3::digest('2'), run.id(), succ.journal_record.id, lin_prev.active_generation_id(), run.created_at_ms(), 0,
            ProgramReplacementReceipt(std::move(rd))});
        succ.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
            std::string(kOwner), lin_prev.lineage_id(), lin_prev.root_run_id(), gen.generation(), gen.id(), run.id(),
            succ.journal_record.id, succ.journal_record.remaining_budget, succ.journal_record.inflight_reservation,
            lin_prev.id(), lin_prev.created_at_ms(), run.updated_at_ms()});
        succ.run_generation = std::move(gen);
    }
    w.write_publication_unchecked("8: successor generation 2", succ);
    w.check_parity("8: successor generation 2");
}

INSTANTIATE_TEST_SUITE_P(FrameSizes, SqliteV3ReadsPlannerDifferential, ::testing::Values(1ULL, 2ULL, 8ULL));

// ---------------------------------------------------------------------------------------------------------------------
// Codec profile table loading, profile id selection and missing profile refusal
// ---------------------------------------------------------------------------------------------------------------------

TEST(SqliteV3ReadsProfileTable, PlannerSelectsProfileIdFromStoredCodecProfileTableAndReaderUsesStoredProfiles) {
    SqliteReadsDb      db;
    SqliteLayoutSource source(db.db);

    const auto write_step = [&](const SqliteV3Codec& codec, const ProgramTransitionPublication& pub) {
        const mv3::V3Reader r(codec.env(), source);
        const auto          prev_j   = r.latest(kOwner, pub.run_record.run_id());
        const std::string   exp_head = prev_j ? prev_j->id : std::string();
        const auto bytes = transition::prepare_transition(kOwner, exp_head, pub.run_record.continuation().fence, pub,
                                                          nullptr, nullptr, nullptr, nullptr);
        ASSERT_TRUE(bytes.has_value());
        const transition::TransitionRequest req{kOwner,
                                                exp_head,
                                                pub.run_record.continuation().fence,
                                                pub,
                                                *bytes,
                                                nullptr,
                                                nullptr,
                                                nullptr,
                                                nullptr,
                                                true};
        transition::TransitionPlan tx;
        tx.own_relation_read = transition::TransitionPlan::RelationHeadRead{r.child_relation_head(kOwner, pub.run_record.run_id())};
        SqliteStage stage(db.db);
        const mv3::WritePlan plan = mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(stage, scoped_layout, codec.env(), {req, tx, std::nullopt, std::nullopt});
        });
        mv3::apply_v3_write_plan(stage, plan);
        ASSERT_TRUE(commit_sqlite_stage(db.db, stage).ok());
    };

    const auto p1 = mv3::first_pub("run-prof", mv3::solo_budget(), 10);
    {
        SqliteV3Codec c0(db.db, mv3::config_with_k(1), true);
        EXPECT_EQ(c0.write_profile_id(), 0u);
        write_step(c0, p1);
    }

    const auto p2 = mv3::with_run_data(mv3::next_pub(p1, 20), [](ProgramRunRecordData& d) { d.event_sequence = 2; });
    auto       p2_ev = p2;
    p2_ev.events     = {mv3::make_event("run-prof", 2, ProgramEventKind::Started,
                                    ProgramStartedEvent{mv3::solo_budget()}, 20, 1)};
    const auto p3    = mv3::next_pub(p2_ev, 30);
    {
        SqliteV3Codec c1(db.db, mv3::config_with_k(8), true);
        EXPECT_EQ(c1.write_profile_id(), 1u);
        write_step(c1, p2_ev);
        write_step(c1, p3);
    }

    std::vector<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>> headers;
    {
        QueryStmt q(db.db, "SELECT sequence, header FROM run_segment ORDER BY sequence ASC;");
        while (q.step()) {
            const rv3::SegmentHeader h = rv3::decode_segment_header(q.blob(1));
            headers.emplace_back(q.u64(0), h.profile_id, h.index_in_frame);
        }
    }
    ASSERT_EQ(headers.size(), 3u);
    EXPECT_EQ(headers[0], std::make_tuple(1ULL, 0ULL, 0ULL));
    EXPECT_EQ(headers[1], std::make_tuple(2ULL, 1ULL, 0ULL));
    EXPECT_EQ(headers[2], std::make_tuple(3ULL, 1ULL, 1ULL));

    // A reader-only codec constructed with a different write config still reads all stored segments using stored profiles.
    SqliteV3Codec        reader_codec(db.db, mv3::config_with_k(2), false);
    const mv3::V3Reader  reader(reader_codec.env(), source);
    EXPECT_EQ(reader_codec.profiles().profiles().size(), 2u);
    EXPECT_EQ(reader.events(kOwner, "run-prof", 0).size(), 2u);
    const auto head = reader.latest(kOwner, "run-prof");
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->id, p3.journal_record.id);
}

TEST(SqliteV3ReadsProfileTable, SegmentNamingMissingCodecProfileRowIsRefusedLikeMemory) {
    SqliteReadsDb      db;
    SqliteLayoutSource source(db.db);

    const auto p1 = mv3::first_pub("run-prof-miss", mv3::solo_budget(), 10);
    {
        SqliteV3Codec c0(db.db, mv3::config_with_k(1), true);
        SqliteStage   s(db.db);
        const auto    plan = plan_unchecked_sql(s, source, c0, kOwner, {}, p1);
        mv3::apply_v3_write_plan(s, plan);
        ASSERT_TRUE(commit_sqlite_stage(db.db, s).ok());
    }
    {
        SqliteV3Codec       c1(db.db, mv3::config_with_k(8), true);
        ASSERT_EQ(c1.write_profile_id(), 1u);
        const mv3::V3Reader r(c1.env(), source);
        const auto          prev_j = *r.latest(kOwner, "run-prof-miss");
        const auto          p2     = mv3::next_pub(p1, 20);
        SqliteStage         s(db.db);
        const auto          plan = plan_unchecked_sql(s, source, c1, kOwner, prev_j.id, p2);
        mv3::apply_v3_write_plan(s, plan);
        ASSERT_TRUE(commit_sqlite_stage(db.db, s).ok());
    }

    // Also prove memory refuses UnknownProfile identically when a segment references profile id 1 without table entry.
    mv3::MemoryV3Storage mem(mv3::config_with_k(1), mv3::LayoutOptions{3});
    {
        mv3::MemoryV3Codec other_codec(mv3::config_with_k(8));
        // Mirror first segment using profile 0, second using a custom header naming profile id 1.
        const mv3::MemoryV3Codec& c  = mem.codec();
        auto                      s1 = mem.layout().begin_stage();
        auto                      plan1 = plan_unchecked_mem(s1, mem.layout(), c, kOwner, {}, p1);
        c.apply_write_plan(s1, plan1);
        ASSERT_TRUE(s1.check().ok());
        ASSERT_TRUE(s1.commit());

        const mv3::MemoryV3Reader mr(mem);
        const auto pj    = *mr.latest(kOwner, "run-prof-miss");
        const auto p2    = mv3::next_pub(p1, 20);
        auto       s2    = mem.layout().begin_stage();
        const auto plan2 = plan_unchecked_mem(s2, mem.layout(), other_codec, kOwner, pj.id, p2);
        // `plan2` writes profile_id=0 with k=8, but mutate its segment header to name missing profile_id=1.
        auto               mutated = plan2;
        rv3::SegmentHeader hdr     = rv3::decode_segment_header(mutated.segments.at(0).segment.header);
        hdr.profile_id             = 1;
        mutated.segments.at(0).segment.header = rv3::encode_segment_header(hdr);
        c.apply_write_plan(s2, mutated);
        ASSERT_TRUE(s2.check().ok());
        ASSERT_TRUE(s2.commit());
    }

    db.exec("DELETE FROM codec_profile WHERE profile_id = 1;");
    SqliteV3Codec             reader_codec(db.db, mv3::config_with_k(1), false);
    const mv3::V3Reader       sql_reader(reader_codec.env(), source);
    const mv3::MemoryV3Reader mem_reader(mem);

    EXPECT_EQ(record_error_of([&] { (void)mem_reader.run(kOwner, "run-prof-miss"); }),
              std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::UnknownProfile));
    EXPECT_EQ(record_error_of([&] { (void)sql_reader.run(kOwner, "run-prof-miss"); }),
              std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::UnknownProfile));
}

TEST(SqliteV3ReadsProfileTable, InvalidStoredCodecProfileRowsAreRefused) {
    SqliteReadsDb db;
    db.exec("INSERT INTO codec_profile(profile_id, container_version, field_table_version, codec_id, restart_frame_k) "
            "VALUES(1, 1, 1, 99999, 1);");
    try {
        SqliteV3Codec codec(db.db, mv3::config_with_k(1), false);
        ADD_FAILURE() << "expected SqliteV3Error(CodecProfileMismatch) for non-dense or unknown codec profile";
    } catch (const SqliteV3Error& e) {
        EXPECT_EQ(e.reason(), SqliteV3ErrorReason::CodecProfileMismatch);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Tampered bytes, columns, refs, index rows and stream chains refused identically to memory
// ---------------------------------------------------------------------------------------------------------------------

TEST(SqliteV3ReadsCorruption, CorruptHeaderAndBodyAndPeersMatchMemoryRefusals) {
    // 1. Corrupted segment header (body_bytes mismatch) & body bytes -> RecordV3Error with same code.
    for (const bool corrupt_body : {false, true}) {
        DualPlannerWorld w(1);
        const auto       p1 = mv3::first_pub("run-c", mv3::solo_budget(), 10);
        w.write_publication("first", p1);

        {
            QueryStmt q(w.db.db, "SELECT header, body FROM run_segment WHERE sequence = 1;");
            ASSERT_TRUE(q.step());
            std::string hdr = q.blob(0);
            std::string bdy = q.blob(1);
            if (corrupt_body) {
                ASSERT_FALSE(bdy.empty());
                bdy.back() ^= static_cast<char>(0xffu);
                exec_sql_with_blob(w.db.db, "UPDATE run_segment SET body = ?1 WHERE sequence = 1;", bdy);
            } else {
                rv3::SegmentHeader decoded = rv3::decode_segment_header(hdr);
                decoded.body_length += 1;
                hdr = rv3::encode_segment_header(decoded);
                exec_sql_with_blob(w.db.db, "UPDATE run_segment SET header = ?1 WHERE sequence = 1;", hdr);
            }
        }
        // Build equivalent tampered memory layout.
        mv3::MemoryV3Storage mem2(mv3::config_with_k(1), mv3::LayoutOptions{3});
        {
            mv3::Stage                s = mem2.layout().begin_stage();
            mv3::MemoryV3StageAdapter sa(s);
            mv3::WritePlan            plan = plan_unchecked_mem(s, mem2.layout(), mem2.codec(), kOwner, {}, p1);
            if (corrupt_body) {
                plan.segments.at(0).segment.body.back() ^= static_cast<char>(0xffu);
            } else {
                rv3::SegmentHeader decoded = rv3::decode_segment_header(plan.segments.at(0).segment.header);
                decoded.body_length += 1;
                plan.segments.at(0).segment.header = rv3::encode_segment_header(decoded);
            }
            mv3::apply_v3_write_plan(sa, plan);
            ASSERT_TRUE(s.check().ok());
            ASSERT_TRUE(s.commit());
        }

        const mv3::MemoryV3Reader mr(mem2);
        const mv3::V3Reader       sr(w.sql_codec.env(), w.sql_source);
        const auto m_err = record_error_of([&] { (void)mr.run(kOwner, "run-c"); });
        const auto s_err = record_error_of([&] { (void)sr.run(kOwner, "run-c"); });
        ASSERT_TRUE(m_err.has_value());
        EXPECT_EQ(s_err, m_err);
    }

    // Raw invalid and wrong-shape CBOR bytes in SQLite header and peers columns match decode_segment_header / decode_transaction_peers.
    {
        const std::string bad_cbor(1, static_cast<char>(0xffu));
        const std::string wrong_shape_cbor(1, '\x00');
        {
            DualPlannerWorld w(1);
            w.write_publication("first", mv3::first_pub("run-raw-h", mv3::solo_budget(), 10));
            exec_sql_with_blob(w.db.db, "UPDATE run_segment SET header = ?1 WHERE sequence = 1;", bad_cbor);
            const mv3::V3Reader sr(w.sql_codec.env(), w.sql_source);
            EXPECT_EQ(record_error_of([&] { (void)sr.run(kOwner, "run-raw-h"); }),
                      record_error_of([&] { (void)rv3::decode_segment_header(bad_cbor); }));
            EXPECT_EQ(record_error_of([&] { (void)sr.run(kOwner, "run-raw-h"); }),
                      std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::IndefiniteLength));

            exec_sql_with_blob(w.db.db, "UPDATE run_segment SET header = ?1 WHERE sequence = 1;", wrong_shape_cbor);
            EXPECT_EQ(record_error_of([&] { (void)sr.run(kOwner, "run-raw-h"); }),
                      record_error_of([&] { (void)rv3::decode_segment_header(wrong_shape_cbor); }));
            EXPECT_EQ(record_error_of([&] { (void)sr.run(kOwner, "run-raw-h"); }),
                      std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::BadHeader));
        }
        {
            DualPlannerWorld w(1);
            auto             p1 = mv3::first_pub("run-raw-p", mv3::solo_budget(), 10);
            mv3::attach_initial_lineage(p1);
            w.write_publication("first with lineage", p1);
            exec_sql_with_blob(w.db.db, "UPDATE run_segment SET peers = ?1 WHERE sequence = 1;", bad_cbor);
            const mv3::V3Reader sr(w.sql_codec.env(), w.sql_source);
            EXPECT_EQ(record_error_of([&] { (void)sr.run(kOwner, "run-raw-p"); }),
                      record_error_of([&] { (void)rv3::decode_transaction_peers(bad_cbor); }));
            EXPECT_EQ(record_error_of([&] { (void)sr.run(kOwner, "run-raw-p"); }),
                      std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::IndefiniteLength));

            exec_sql_with_blob(w.db.db, "UPDATE run_segment SET peers = ?1 WHERE sequence = 1;", wrong_shape_cbor);
            EXPECT_EQ(record_error_of([&] { (void)sr.run(kOwner, "run-raw-p"); }),
                      record_error_of([&] { (void)rv3::decode_transaction_peers(wrong_shape_cbor); }));
            EXPECT_EQ(record_error_of([&] { (void)sr.run(kOwner, "run-raw-p"); }),
                      std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::BadPeers));
        }
    }

    // 2. Dropped peers blob -> RecordV3ErrorCode::MissingReference.
    {
        DualPlannerWorld w(1);
        auto             p1 = mv3::first_pub("run-lin", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(p1);
        w.write_publication("first with lineage", p1);

        w.db.exec("UPDATE run_segment SET peers = NULL WHERE sequence = 1;");

        mv3::MemoryV3Storage mem2(mv3::config_with_k(1), mv3::LayoutOptions{3});
        {
            mv3::Stage                s    = mem2.layout().begin_stage();
            mv3::MemoryV3StageAdapter sa(s);
            mv3::WritePlan            plan = plan_unchecked_mem(s, mem2.layout(), mem2.codec(), kOwner, {}, p1);
            for (mv3::PlannedSegment& seg : plan.segments) {
                if (seg.key.kind == rv3::StreamKind::Run) seg.columns.peers.clear();
            }
            mv3::apply_v3_write_plan(sa, plan);
            ASSERT_TRUE(s.check().ok());
            ASSERT_TRUE(s.commit());
        }

        const mv3::MemoryV3Reader mr(mem2);
        const mv3::V3Reader       sr(w.sql_codec.env(), w.sql_source);
        EXPECT_EQ(record_error_of([&] { (void)mr.run(kOwner, "run-lin"); }),
                  std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::MissingReference));
        EXPECT_EQ(record_error_of([&] { (void)sr.run(kOwner, "run-lin"); }),
                  std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::MissingReference));
    }

    // 3. Unused peer blob -> RecordV3ErrorCode::UnusedPeer.
    {
        DualPlannerWorld w(1);
        w.write_publication("parent", mv3::first_pub("par-p", mv3::parent_budget(), 10));
        auto c_first = mv3::first_pub("child-p", mv3::child_grant(), 20, "par-p", 1);
        c_first.child_relations = ProgramChildRelationPart{};
        c_first.child_relations->spawn =
            ProgramChildRelationSpawn{"par-p", 1, mv3::child_record("child-p", mv3::child_grant(), "par-p", 1, ProgramChildState::Dispatched)};
        w.write_publication("child", c_first);

        const std::uint64_t par_ord = *w.sql_source.find_run(*w.sql_source.find_owner(kOwner), "par-p");
        const std::string   unused_peers = rv3::encode_transaction_peers(
            std::vector<rv3::TransactionPeer>{{rv3::StreamKind::Relation, par_ord, 1}});
        const std::uint64_t child_ord = *w.sql_source.find_run(*w.sql_source.find_owner(kOwner), "child-p");
        exec_sql_with_blob(w.db.db,
                           "UPDATE run_segment SET peers = ?1 WHERE run_ordinal = " + std::to_string(child_ord) + ";",
                           unused_peers);

        const mv3::V3Reader sr(w.sql_codec.env(), w.sql_source);
        EXPECT_EQ(record_error_of([&] { (void)sr.run(kOwner, "child-p"); }),
                  std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::UnusedPeer));
    }
}

TEST(SqliteV3ReadsCorruption, RefColumnsAndTableColumnsMatchMemoryCorruptReasons) {
    mv3::ScopedSimulatedClock clock;
    const auto expect_corrupt = [&](mv3::CorruptReason want, auto mutate_sql, auto read_sql) {
        DualPlannerWorld w(1);
        auto p1 = mv3::with_run_data(mv3::first_pub("run-col", mv3::parent_budget(), 10), [](ProgramRunRecordData& d) {
            d.recorded_binding_set_fingerprint = mv3::digest('4');
        });
        mv3::attach_initial_lineage(p1);
        const auto lease1 = mv3::lease_for(p1, mv3::digest('6'));
        w.write_publication("p1", p1, nullptr, &lease1);

        auto p2     = mv3::next_pub(p1, 20);
        p2.commands = {mv3::command_for("run-col", 1)};
        mv3::attach_same_generation_lineage(p2, *p1.run_lineage);
        w.write_publication("p2", p2, &lease1, &lease1);

        const auto child = mv3::child_record("kid-1", mv3::leaf_grant(), "run-col", 1, ProgramChildState::Publishing);
        w.write_relation("rel1", "run-col", true, child);

        mutate_sql(w);
        const mv3::V3Reader sr(w.sql_codec.env(), w.sql_source);
        const mv3::V3Reads  sreads(w.sql_codec.env(), w.sql_source, kOwner);
        EXPECT_EQ(corrupt_reason_of([&] { read_sql(w, sr, sreads); }),
                  std::optional<mv3::CorruptReason>(want));
    };

    expect_corrupt(mv3::CorruptReason::RefHeadId,
                   [](DualPlannerWorld& w) {
                       exec_sql_with_text(w.db.db, "UPDATE run_ref SET head_id = ?1;", mv3::digest('e'));
                   },
                   [](DualPlannerWorld&, const mv3::V3Reader& sr, const mv3::V3Reads&) {
                       (void)sr.run_publication_head(kOwner, "run-col");
                   });

    expect_corrupt(mv3::CorruptReason::RefFence,
                   [](DualPlannerWorld& w) { w.db.exec("UPDATE run_ref SET fence = fence + 1;"); },
                   [](DualPlannerWorld&, const mv3::V3Reader& sr, const mv3::V3Reads&) {
                       (void)sr.run(kOwner, "run-col");
                   });

    expect_corrupt(mv3::CorruptReason::BeyondRef,
                   [](DualPlannerWorld& w) {
                       w.db.exec("UPDATE run_ref SET sequence = 1, latest_command_sequence = NULL;");
                   },
                   [](DualPlannerWorld& w, const mv3::V3Reader&, const mv3::V3Reads&) {
                       const auto run_ord = *w.sql_source.find_run(*w.sql_source.find_owner(kOwner), "run-col");
                       mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
                           (void)mv3::read_v3_run_segment(scoped_layout, w.sql_codec.env(), run_ord, 2);
                       });
                   });

    expect_corrupt(mv3::CorruptReason::SegmentNotHeld,
                   [](DualPlannerWorld& w) {
                       w.db.exec("PRAGMA foreign_keys = OFF;");
                       w.db.exec("UPDATE run_ref SET sequence = 99;");
                       w.db.exec("PRAGMA foreign_keys = ON;");
                   },
                   [](DualPlannerWorld&, const mv3::V3Reader& sr, const mv3::V3Reads&) {
                       (void)sr.run(kOwner, "run-col");
                   });

    expect_corrupt(mv3::CorruptReason::LeaseColumns,
                   [](DualPlannerWorld& w) {
                       exec_sql_with_text(w.db.db, "UPDATE run_ref SET lease_id = ?1;", mv3::digest('e'));
                   },
                   [](DualPlannerWorld&, const mv3::V3Reader& sr, const mv3::V3Reads&) {
                       (void)sr.execution_lease(kOwner, "run-col");
                   });

    expect_corrupt(mv3::CorruptReason::CommandColumn,
                   [](DualPlannerWorld& w) { w.db.exec("UPDATE run_ref SET latest_command_sequence = NULL;"); },
                   [](DualPlannerWorld&, const mv3::V3Reader& sr, const mv3::V3Reads&) {
                       (void)sr.command_publication_head(kOwner, "run-col");
                   });

    expect_corrupt(mv3::CorruptReason::RefHeadId,
                   [](DualPlannerWorld& w) {
                       exec_sql_with_text(w.db.db, "UPDATE lineage_ref SET head_id = ?1;", mv3::digest('e'));
                   },
                   [](DualPlannerWorld&, const mv3::V3Reader& sr, const mv3::V3Reads&) {
                       (void)sr.run_lineage(kOwner, "run-col");
                   });

    expect_corrupt(mv3::CorruptReason::RefHeadId,
                   [](DualPlannerWorld& w) {
                       exec_sql_with_text(w.db.db, "UPDATE relation_ref SET head_id = ?1;", mv3::digest('e'));
                   },
                   [](DualPlannerWorld&, const mv3::V3Reader& sr, const mv3::V3Reads&) {
                       (void)sr.child_relation_head(kOwner, "run-col");
                   });

    expect_corrupt(mv3::CorruptReason::NoTableRow,
                   [](DualPlannerWorld& w) {
                       w.db.exec("INSERT INTO lineage(ordinal, owner_ordinal, lineage_id) VALUES(99, 1, 'ghost-lin');");
                       w.db.exec("UPDATE run SET lineage_ordinal = 99;");
                   },
                   [](DualPlannerWorld&, const mv3::V3Reader& sr, const mv3::V3Reads&) {
                       (void)sr.run_lineage(kOwner, "run-col");
                   });

    expect_corrupt(mv3::CorruptReason::RunLineageColumn,
                   [](DualPlannerWorld& w) {
                       w.db.exec("UPDATE run SET lineage_ordinal = NULL;");
                   },
                   [](DualPlannerWorld&, const mv3::V3Reader& sr, const mv3::V3Reads&) {
                       (void)sr.run(kOwner, "run-col");
                   });
}

TEST(SqliteV3ReadsCorruption, SegmentAndIndexRowMismatchesMatchMemoryCorruptReasons) {
    // GenerationColumn & GenerationPeer & GenerationRow
    {
        DualPlannerWorld w(1);
        auto             p1 = mv3::first_pub("run-gen", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(p1);
        w.write_publication("p1", p1);
        auto p2 = mv3::next_pub(p1, 20);
        mv3::attach_same_generation_lineage(p2, *p1.run_lineage);
        w.write_publication("p2", p2);

        const std::uint64_t owner_ord = *w.sql_source.find_owner(kOwner);
        const std::uint64_t lin_ord   = *w.sql_source.find_lineage(owner_ord, p1.run_lineage->lineage_id());
        const mv3::V3Reader sr(w.sql_codec.env(), w.sql_source);

        // GenerationColumn: alter generation_ordinal column on segment 1 while leaving generation_index intact -> GenerationColumn.
        w.db.exec("UPDATE lineage_segment SET generation_ordinal = 9 WHERE sequence = 1;");
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_lineage_segment(scoped_layout, w.sql_codec.env(), lin_ord, 1);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::GenerationColumn));

        // GenerationRow: restore generation_ordinal = 1 and delete generation_index -> GenerationRow.
        w.db.exec("UPDATE lineage_segment SET generation_ordinal = 1 WHERE sequence = 1;");
        w.db.exec("DELETE FROM generation_index;");
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_lineage_segment(scoped_layout, w.sql_codec.env(), lin_ord, 1);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::GenerationRow));

        // GenerationPeer: point generation_index to sequence = 2 (whose generation_ordinal is NULL and isn't segment 1's peer).
        w.db.exec("INSERT INTO generation_index(owner_ordinal, lineage_ordinal, generation_ordinal, "
                  "lineage_segment_sequence, run_ordinal, run_segment_sequence) "
                  "VALUES(" + std::to_string(owner_ord) + ", " + std::to_string(lin_ord) + ", 1, 2, 1, 1);");
        EXPECT_EQ(corrupt_reason_of([&] { (void)sr.generation_initial_publication(kOwner, p1.run_lineage->lineage_id(), 1); }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::GenerationPeer));
    }

    // EffectRow & IndexRowRecord (effect_id_index)
    {
        DualPlannerWorld w(1);
        const auto       p1 = mv3::first_pub("run-eff", mv3::solo_budget(), 10);
        w.write_publication("p1", p1);
        const auto p2 = mv3::interrupted_effect_pub(p1);
        w.write_publication("p2", p2);
        const std::uint64_t owner_ord = *w.sql_source.find_owner(kOwner);
        const std::uint64_t run_ord   = *w.sql_source.find_run(owner_ord, "run-eff");
        const std::string   eff_id    = p2.effects.at(0).effect().effect_id();

        w.db.exec("UPDATE effect_id_index SET sequence = 1;");
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_by_effect_id(scoped_layout, w.sql_codec.env(), owner_ord, run_ord, eff_id);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::IndexRowRecord));

        w.db.exec("DELETE FROM effect_id_index;");
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_run_segment(scoped_layout, w.sql_codec.env(), run_ord, 2);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::EffectRow));
    }

    // SynthesisRow & IndexRowRecord (synthesis_head_index)
    {
        DualPlannerWorld w(1);
        w.owner          = "owner-golden";
        w.subjects.owner = "owner-golden";
        const auto  syn_pub = record_v3_cases::child_synthesis_publication(false);
        SqliteStage s(w.db.db);
        const auto  plan = plan_unchecked_sql(s, w.sql_source, w.sql_codec, "owner-golden", {}, syn_pub);
        mv3::apply_v3_write_plan(s, plan);
        ASSERT_TRUE(commit_sqlite_stage(w.db.db, s).ok());

        const std::uint64_t owner_ord = *w.sql_source.find_owner("owner-golden");
        const std::uint64_t run_ord   = *w.sql_source.find_run(owner_ord, syn_pub.run_record.run_id());

        exec_sql_with_blob(w.db.db, "UPDATE synthesis_head_index SET digest = ?1;", sha256_raw("wrong-synthesis-id"));
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_run_segment(scoped_layout, w.sql_codec.env(), run_ord, 1);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::SynthesisRow));
    }

    // Synthesis IndexRowRecord
    {
        DualPlannerWorld w(1);
        const auto       plain = mv3::first_pub("run-other", mv3::solo_budget(), 10);
        {
            SqliteStage s(w.db.db);
            const auto  p = plan_unchecked_sql(s, w.sql_source, w.sql_codec, kOwner, {}, plain);
            mv3::apply_v3_write_plan(s, p);
            ASSERT_TRUE(commit_sqlite_stage(w.db.db, s).ok());
        }
        const std::uint64_t owner_ord = *w.sql_source.find_owner(kOwner);
        const std::uint64_t run_ord   = *w.sql_source.find_run(owner_ord, "run-other");
        const std::string   head_id   = "missing-syn-head";
        const std::string   dig       = sha256_raw(head_id);
        exec_sql_with_blob(w.db.db,
                           "INSERT INTO synthesis_head_index(owner_ordinal, run_ordinal, digest, sequence) VALUES(" +
                               std::to_string(owner_ord) + ", " + std::to_string(run_ord) + ", ?1, 1);",
                           dig);
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_by_synthesis_head(scoped_layout, w.sql_codec.env(), owner_ord, run_ord,
                                                               head_id);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::IndexRowRecord));
    }

    // CapsuleRow & IndexRowRecord (capsule_index)
    {
        SqliteReadsDb      db;
        SqliteLayoutSource source(db.db);
        SqliteV3Codec      codec(db.db, mv3::config_with_k(1), true);
        auto               start = mv3::first_pub("run-cap", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(start);
        {
            SqliteStage s(db.db);
            const auto  plan = plan_unchecked_sql(s, source, codec, kOwner, {}, start);
            mv3::apply_v3_write_plan(s, plan);
            ASSERT_TRUE(commit_sqlite_stage(db.db, s).ok());
        }
        // Append a safe-point capsule in segment 2 using CheckedWrite directly or planned segment via a second run with capsule_index test:
        const std::uint64_t owner_ord = *source.find_owner(kOwner);
        const std::uint64_t run_ord   = *source.find_run(owner_ord, "run-cap");
        const std::string   src_head  = mv3::digest('e');
        exec_sql_with_blob(db.db,
                           "INSERT INTO capsule_index(owner_ordinal, run_ordinal, digest, sequence) VALUES(" +
                               std::to_string(owner_ord) + ", " + std::to_string(run_ord) + ", ?1, 1);",
                           sha256_raw(src_head));
        const mv3::V3Reader sr(codec.env(), source);
        EXPECT_EQ(corrupt_reason_of([&] { (void)sr.graph_migration_capsule(kOwner, "run-cap", src_head); }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::IndexRowRecord));
    }

    // ChildColumn, ChildRow, IndexRowRecord (child_index), and RelationEpoch
    {
        DualPlannerWorld w(1);
        w.write_publication("p1", mv3::first_pub("par-c", mv3::parent_budget(), 10));
        const auto kid1 = mv3::child_record("kid-1", mv3::leaf_grant(), "par-c", 1, ProgramChildState::Publishing);
        const auto kid2 = mv3::child_record("kid-2", mv3::leaf_grant(), "par-c", 1, ProgramChildState::Publishing);
        w.write_relation("ins kid1", "par-c", true, kid1);
        w.write_relation("ins kid2", "par-c", true, kid2);

        const std::uint64_t owner_ord = *w.sql_source.find_owner(kOwner);
        const std::uint64_t par_ord   = *w.sql_source.find_run(owner_ord, "par-c");
        const mv3::V3Reader sr(w.sql_codec.env(), w.sql_source);

        // IndexRowRecord: kid-2's child_index points to sequence 1 (which holds kid-1).
        w.db.exec("DELETE FROM child_index WHERE child_run_ordinal = (SELECT ordinal FROM run WHERE run_id = 'kid-2');");
        w.db.exec("INSERT INTO child_index(owner_ordinal, parent_run_ordinal, child_run_ordinal, sequence) "
                  "VALUES(" + std::to_string(owner_ord) + ", " + std::to_string(par_ord) +
                  ", (SELECT ordinal FROM run WHERE run_id = 'kid-2'), 1);");
        EXPECT_EQ(corrupt_reason_of([&] { (void)sr.child_relation(kOwner, "par-c", "kid-2"); }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::IndexRowRecord));

        // ChildRow: no row for sequence 2.
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_relation_segment(scoped_layout, w.sql_codec.env(),
                                                              mv3::RelationSubject{par_ord}, 2);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::ChildRow));

        // ChildColumn: change relation_segment.child_run_ordinal on seq 1 to par_ord -> ChildColumn.
        w.db.exec("UPDATE relation_segment SET child_run_ordinal = " + std::to_string(par_ord) + " WHERE sequence = 1;");
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_relation_segment(scoped_layout, w.sql_codec.env(),
                                                              mv3::RelationSubject{par_ord}, 1);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::ChildColumn));
    }

    // DuplicateEvent -> HistoryCorrupt(HistoryReason::EventSequence)
    {
        DualPlannerWorld w(1);
        const auto       p1 = mv3::first_pub("run-dup", mv3::solo_budget(), 10);
        w.write_publication("p1", p1);
        auto p2   = mv3::with_run_data(mv3::next_pub(p1, 20), [](ProgramRunRecordData& d) { d.event_sequence = 2; });
        p2.events = {mv3::make_event("run-dup", 2, ProgramEventKind::Started,
                                     ProgramStartedEvent{mv3::solo_budget()}, 20, 1)};
        w.write_publication("p2", p2);

        // Write a third publication that carries a duplicate event via unchecked WritePlan on both mem and SQLite.
        auto p3   = mv3::next_pub(p2, 30);
        p3.events = p2.events;
        w.write_publication_unchecked("p3", p3);
        const mv3::MemoryV3Reader mr(w.mem);
        const mv3::V3Reader       sr(w.sql_codec.env(), w.sql_source);
        EXPECT_EQ(history_reason_of([&] { (void)mr.events(kOwner, "run-dup", 0); }),
                  std::optional<mv3::HistoryReason>(mv3::HistoryReason::EventSequence));
        EXPECT_EQ(history_reason_of([&] { (void)sr.events(kOwner, "run-dup", 0); }),
                  std::optional<mv3::HistoryReason>(mv3::HistoryReason::EventSequence));
    }

    // JournalChain, FenceDecreased, RelationEpoch, and CapsuleRow
    {
        // JournalChain: replace seg 1's journal id / broken predecessor in SQLite & memory -> CorruptReason::JournalChain.
        DualPlannerWorld w(1);
        const auto       p1 = mv3::first_pub("run-jc", mv3::solo_budget(), 10);
        const auto       p2 = mv3::next_pub(p1, 20);
        w.write_publication("p1", p1);
        w.write_publication("p2", p2);

        // Build a synthetic journal chain break by swapping seg 2's body with another predecessor's publication.
        const auto p1_alt = mv3::first_pub("run-jc", mv3::solo_budget(), 11);
        const auto p2_alt = mv3::next_pub(p1_alt, 21);
        mv3::MemoryV3Storage tmp(mv3::config_with_k(1), mv3::LayoutOptions{3});
        {
            auto s1 = tmp.layout().begin_stage();
            tmp.codec().apply_write_plan(s1, plan_unchecked_mem(s1, tmp.layout(), tmp.codec(), kOwner, {}, p1_alt));
            ASSERT_TRUE(s1.check().ok());
            ASSERT_TRUE(s1.commit());
        }
        const auto alt_plan = [&] {
            const mv3::MemoryV3Reader mr(tmp);
            const auto                pj = *mr.latest(kOwner, "run-jc");
            auto                      s2 = tmp.layout().begin_stage();
            return plan_unchecked_mem(s2, tmp.layout(), tmp.codec(), kOwner, pj.id, p2_alt);
        }();
        const auto& bad_seg = alt_plan.segments.at(0).segment;
        exec_sql_with_two_blobs(w.db.db, "UPDATE run_segment SET header = ?1, body = ?2 WHERE sequence = 2;",
                                bad_seg.header, bad_seg.body);
        exec_sql_with_text(w.db.db, "UPDATE run_ref SET head_id = ?1;", p2_alt.journal_record.id);

        mv3::MemoryV3Storage mem_jc(mv3::config_with_k(1), mv3::LayoutOptions{3});
        {
            auto                      s1 = mem_jc.layout().begin_stage();
            mv3::MemoryV3StageAdapter sa1(s1);
            mv3::apply_v3_write_plan(sa1, plan_unchecked_mem(s1, mem_jc.layout(), mem_jc.codec(), kOwner, {}, p1));
            ASSERT_TRUE(s1.check().ok());
            ASSERT_TRUE(s1.commit());
        }
        {
            auto                      s2    = mem_jc.layout().begin_stage();
            mv3::MemoryV3StageAdapter sa2(s2);
            mv3::WritePlan            plan2 = plan_unchecked_mem(
                s2, mem_jc.layout(), mem_jc.codec(), kOwner, p1.journal_record.id, p2);
            plan2.segments.at(0).segment.header = bad_seg.header;
            plan2.segments.at(0).segment.body   = bad_seg.body;
            plan2.segments.at(0).kept.reset();
            ASSERT_EQ(plan2.run_moves.size(), 1u);
            plan2.run_moves.at(0).next.head_id = p2_alt.journal_record.id;
            mv3::apply_v3_write_plan(sa2, plan2);
            ASSERT_TRUE(s2.check().ok());
            ASSERT_TRUE(s2.commit());
        }
        const mv3::MemoryV3Reader mr(mem_jc);
        const mv3::V3Reader       sr(w.sql_codec.env(), w.sql_source);
        EXPECT_EQ(corrupt_reason_of([&] { (void)mr.context_publications(kOwner, "run-jc", 0); }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::JournalChain));
        EXPECT_EQ(corrupt_reason_of([&] { (void)sr.context_publications(kOwner, "run-jc", 0); }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::JournalChain));
    }

    // CapsuleRow + RelationEpoch
    {
        // CapsuleRow: write segment 2 with capsule via raw PlannedSegment/SegmentWriter on both memory and SQLite.
        SqliteReadsDb      db;
        SqliteLayoutSource source(db.db);
        SqliteV3Codec      codec(db.db, mv3::config_with_k(1), true);
        mv3::MemoryV3Storage mem(mv3::config_with_k(1), mv3::LayoutOptions{3});

        auto p1 = mv3::first_pub("run-cr", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(p1);
        {
            auto s1 = mem.layout().begin_stage();
            mem.codec().apply_write_plan(s1, plan_unchecked_mem(s1, mem.layout(), mem.codec(), kOwner, {}, p1));
            ASSERT_TRUE(s1.check().ok());
            ASSERT_TRUE(s1.commit());
        }
        // Sync to SQLite and check RelationEpoch via standalone write swap.
        const auto p1_desc = parse_layout_description(mem.layout().describe());
        sync_layout_delta_to_sqlite(db.db, ParsedLayout{}, p1_desc);

        // RelationEpoch: take epoch=2 relation segment from a 2-write store and overwrite sequence=1 in SQLite.
        const auto kid1 = mv3::child_record("k1", mv3::leaf_grant(), "run-cr", 1, ProgramChildState::Publishing);
        auto       kid1_done = kid1;
        kid1_done.state      = ProgramChildState::Dispatched;

        DualPlannerWorld helper_w(1);
        helper_w.write_publication("p1", mv3::first_pub("run-cr", mv3::parent_budget(), 10));
        helper_w.write_relation("r1", "run-cr", true, kid1);
        helper_w.write_relation("r2", "run-cr", false, kid1_done);

        // Now write r1 on (mem, db) and overwrite relation_segment seq=1 + relation_ref.head_id from helper_w's seq=2!
        {
            mv3::MemoryV3Reads         mreads(mem, kOwner);
            const mv3::MemoryV3Reader  mreader(mem);
            const auto                 planned = transition::plan_relation_insert(
                mreads, kOwner, "run-cr", 1, kid1, false);
            ASSERT_EQ(planned.status, ProgramChildRelationStatus::Applied);
            const mv3::RelationWrite rw{kOwner, *planned.row, *planned.head, std::nullopt, planned.parent_read};
            auto                     s = mem.layout().begin_stage();
            mem.codec().apply_write_plan(s, mem.codec().plan_relation(s, mem.layout(), rw));
            ASSERT_TRUE(s.check().ok());
            ASSERT_TRUE(s.commit());
        }
        sync_layout_delta_to_sqlite(db.db, p1_desc, parse_layout_description(mem.layout().describe()));

        std::string epoch2_hdr, epoch2_bdy, epoch2_head_id;
        {
            QueryStmt q(helper_w.db.db, "SELECT header, body FROM relation_segment WHERE sequence = 2;");
            ASSERT_TRUE(q.step());
            epoch2_hdr = q.blob(0);
            epoch2_bdy = q.blob(1);
            QueryStmt qr(helper_w.db.db, "SELECT head_id FROM relation_ref;");
            ASSERT_TRUE(qr.step());
            epoch2_head_id = qr.text(0);
        }
        exec_sql_with_two_blobs(db.db, "UPDATE relation_segment SET header = ?1, body = ?2 WHERE sequence = 1;",
                                epoch2_hdr, epoch2_bdy);
        exec_sql_with_text(db.db, "UPDATE relation_ref SET head_id = ?1;", epoch2_head_id);
        const mv3::V3Reader sr(codec.env(), source);
        EXPECT_EQ(corrupt_reason_of([&] { (void)sr.child_relation_head(kOwner, "run-cr"); }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::RelationEpoch));
    }

    // TakeoverLineage: alter lineage segment 2's active_journal_head on a takeover stream.
    {
        DualPlannerWorld w(1);
        auto             p1 = mv3::first_pub("run-tkl", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(p1);
        w.write_publication("p1", p1);
        w.write_takeover("tk1", "run-tkl");

        // Replace lineage_segment seq=2 body/header & lineage_ref head_id with lineage_segment seq=2 of an unrelated increment!
        DualPlannerWorld other(1);
        auto             op1 = mv3::first_pub("run-tkl", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(op1);
        other.write_publication("op1", op1);
        auto op2 = mv3::next_pub(op1, 15);
        mv3::attach_same_generation_lineage(op2, *op1.run_lineage);
        other.write_publication("op2", op2);

        std::string                l_hdr, l_bdy, l_head;
        std::optional<std::string> l_peers;
        {
            QueryStmt q(other.db.db, "SELECT header, body, peers FROM lineage_segment WHERE sequence = 2;");
            ASSERT_TRUE(q.step());
            l_hdr   = q.blob(0);
            l_bdy   = q.blob(1);
            l_peers = q.opt_blob(2);
            QueryStmt qr(other.db.db, "SELECT head_id FROM lineage_ref;");
            ASSERT_TRUE(qr.step());
            l_head = qr.text(0);
        }
        // Keep lineage_ref matching op2's head, run's peers unchanged? Peer points to (Lineage, 1, 2) regardless of content!
        exec_sql_with_three_blobs(
            w.db.db, "UPDATE lineage_segment SET header = ?1, body = ?2, peers = ?3 WHERE sequence = 2;",
            l_hdr, l_bdy, l_peers);
        exec_sql_with_text(w.db.db, "UPDATE lineage_ref SET head_id = ?1;", l_head);

        const std::uint64_t owner_ord = *w.sql_source.find_owner(kOwner);
        const std::uint64_t run_ord   = *w.sql_source.find_run(owner_ord, "run-tkl");
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_run_segment(scoped_layout, w.sql_codec.env(), run_ord, 2);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::TakeoverLineage));
    }

    // FenceDecreased on a 3-segment run where segment 2 takes fence 2 and segment 3 drops fence back to 1.
    {
        DualPlannerWorld w(1);
        w.write_publication("first", mv3::first_pub("run-fd", mv3::solo_budget(), 10));
        w.write_takeover("takeover", "run-fd");

        const mv3::MemoryV3Reader mr_before(w.mem);
        const auto                tk_run = *mr_before.run(kOwner, "run-fd");
        const auto                tk_j   = *mr_before.latest(kOwner, "run-fd");
        const auto                third  = mv3::next_pub(ProgramTransitionPublication{tk_run, tk_j, {}, {}}, 70);

        auto cont  = third.journal_record.continuation;
        cont.fence = 1;
        auto j3    = ProgramJournalRecord::create(
            {third.journal_record.previous_id, third.journal_record.run_id, third.journal_record.program_version_id,
             third.journal_record.bundle_id, third.journal_record.sequence, cont,
             third.journal_record.remaining_budget, third.journal_record.inflight_reservation,
             third.journal_record.core_checkpoint, third.journal_record.timestamp_ms});
        auto d3         = mv3::copy_run_record_data(third.run_record);
        d3.continuation = cont;
        d3.journal_head = j3.id;
        const ProgramTransitionPublication pub_f1{ProgramRunRecord::create(std::move(d3)), std::move(j3), {}, {}};

        const std::string                   exp_head = tk_j.id;
        const std::string                   bytes    = pub_f1.serialize_canonical();
        const transition::TransitionRequest req{
            kOwner, exp_head, 2, pub_f1, bytes, nullptr, nullptr, nullptr, nullptr, true};
        transition::TransitionPlan tx;
        tx.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
        {
            auto s = w.mem.layout().begin_stage();
            w.mem.codec().apply_write_plan(
                s, w.mem.codec().plan_publication(s, w.mem.layout(), {req, tx, std::nullopt, std::nullopt}));
            ASSERT_TRUE(s.check().ok());
            ASSERT_TRUE(s.commit());
        }
        {
            SqliteStage s(w.db.db);
            const auto  pl = mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
                return mv3::plan_v3_publication(
                    s, scoped_layout, w.sql_codec.env(), {req, tx, std::nullopt, std::nullopt});
            });
            mv3::apply_v3_write_plan(s, pl);
            ASSERT_TRUE(commit_sqlite_stage(w.db.db, s).ok());
        }

        const mv3::MemoryV3Reader mr(w.mem);
        const mv3::V3Reader       sr(w.sql_codec.env(), w.sql_source);
        EXPECT_EQ(corrupt_reason_of([&] { (void)mr.context_publications(kOwner, "run-fd", 0); }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::FenceDecreased));
        EXPECT_EQ(corrupt_reason_of([&] { (void)sr.context_publications(kOwner, "run-fd", 0); }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::FenceDecreased));
    }

    // CapsuleRow: write segment with safe-point capsule in SQLite and delete its capsule_index row.
    {
        DualPlannerWorld w(1);
        auto             p1 = mv3::first_pub("capsule-run", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(p1);
        const auto lease = mv3::lease_for(p1, mv3::digest('6'));
        w.write_publication_unchecked("p1", p1, nullptr, &lease);

        auto p2 = mv3::next_pub(p1, 20);
        mv3::attach_same_generation_lineage(p2, *p1.run_lineage);
        const auto cap = record_v3_cases::graph_migration_capsule();
        w.write_publication_unchecked("p2", p2, &lease, nullptr, &cap);

        const mv3::V3Reader sr(w.sql_codec.env(), w.sql_source);
        ASSERT_TRUE(sr.graph_migration_capsule(kOwner, "capsule-run", cap.source_lineage_head_id()).has_value());

        const std::uint64_t owner_ord = *w.sql_source.find_owner(kOwner);
        const std::uint64_t run_ord   = *w.sql_source.find_run(owner_ord, "capsule-run");
        w.db.exec("DELETE FROM capsule_index;");
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_run_segment(scoped_layout, w.sql_codec.env(), run_ord, 2);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::CapsuleRow));
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Stale fence check and broken context history check
// ---------------------------------------------------------------------------------------------------------------------

TEST(SqliteV3ReadsStale, WriterIsStaleMatchesMemoryReaderOnLowerFenceAndAbsentRun) {
    DualPlannerWorld w(2);

    const auto check_fences = [&](std::string_view owner_name, std::string_view run_id) {
        const mv3::MemoryV3Reader mr(w.mem);
        const mv3::V3Reader       sr(w.sql_codec.env(), w.sql_source);
        for (std::uint64_t expected_fence = 0; expected_fence <= 4; ++expected_fence) {
            EXPECT_EQ(sr.writer_is_stale(owner_name, run_id, expected_fence),
                      mr.writer_is_stale(owner_name, run_id, expected_fence))
                << "owner=" << owner_name << " run=" << run_id << " expected_fence=" << expected_fence;
        }
    };

    check_fences(kOwner, "run-stale");
    w.write_publication("first (fence 1)", mv3::first_pub("run-stale", mv3::solo_budget(), 10));
    {
        const mv3::V3Reader sr(w.sql_codec.env(), w.sql_source);
        EXPECT_TRUE(sr.writer_is_stale(kOwner, "run-stale", 0));
        EXPECT_FALSE(sr.writer_is_stale(kOwner, "run-stale", 1));
    }
    check_fences(kOwner, "run-stale");

    w.write_takeover("takeover 1 (fence 2)", "run-stale");
    {
        const mv3::V3Reader sr(w.sql_codec.env(), w.sql_source);
        EXPECT_TRUE(sr.writer_is_stale(kOwner, "run-stale", 0));
        EXPECT_TRUE(sr.writer_is_stale(kOwner, "run-stale", 1));
        EXPECT_FALSE(sr.writer_is_stale(kOwner, "run-stale", 2));
    }
    check_fences(kOwner, "run-stale");

    w.write_takeover("takeover 2 (fence 3)", "run-stale");
    {
        const mv3::V3Reader sr(w.sql_codec.env(), w.sql_source);
        EXPECT_TRUE(sr.writer_is_stale(kOwner, "run-stale", 0));
        EXPECT_TRUE(sr.writer_is_stale(kOwner, "run-stale", 1));
        EXPECT_TRUE(sr.writer_is_stale(kOwner, "run-stale", 2));
        EXPECT_FALSE(sr.writer_is_stale(kOwner, "run-stale", 3));
        EXPECT_FALSE(sr.writer_is_stale(kOwner, "run-stale", 4));
    }
    check_fences(kOwner, "run-stale");
    check_fences("other-owner", "run-stale");

    // Verify context_history_is_intact agrees on a broken context chain too.
    mv3::MemoryV3Reads mreads(w.mem, kOwner);
    mv3::V3Reads       sreads(w.sql_codec.env(), w.sql_source, kOwner);
    const ProgramContextPublication              ctx1        = make_context_pub("run-stale", 1);
    const ProgramContextPublication              broken_ctx2 = make_context_pub("run-stale", 3, mv3::digest('e'));
    const std::vector<ProgramContextPublication> broken{ctx1, broken_ctx2};
    EXPECT_EQ(sreads.context_history_is_intact(broken), mreads.context_history_is_intact(broken));
    EXPECT_FALSE(sreads.context_history_is_intact(broken));
}

TEST(SqliteV3Reads, TakeoverSegmentBeforeInitialLineageAdoptionReadsCleanlyWhilePostAdoptionTakeoverNeedsBindingHead) {
    DualPlannerWorld w(1);
    w.write_publication("start without lineage", mv3::first_pub("run-adopt", mv3::solo_budget(), 10));
    w.write_takeover("takeover before lineage", "run-adopt");

    const mv3::MemoryV3Reader m_reader(w.mem);
    const auto                r2 = m_reader.run(kOwner, "run-adopt");
    const auto                j2 = m_reader.latest(kOwner, "run-adopt");
    ASSERT_TRUE(r2.has_value() && j2.has_value());
    auto p3 = mv3::next_pub(ProgramTransitionPublication{*r2, *j2, {}, {}}, 30);
    mv3::attach_initial_lineage(p3);
    w.write_publication("adopt initial lineage", p3);

    const std::uint64_t m_owner = *w.mem.layout().find_owner(kOwner);
    const std::uint64_t m_run   = *w.mem.layout().find_run(m_owner, "run-adopt");
    const std::uint64_t s_owner = *w.sql_source.find_owner(kOwner);
    const std::uint64_t s_run   = *w.sql_source.find_run(s_owner, "run-adopt");

    EXPECT_NO_THROW({
        const auto seg2 = w.mem.codec().read_run_segment(w.mem.layout(), m_run, 2);
        EXPECT_TRUE(seg2.takeover.has_value());
    });
    EXPECT_NO_THROW({
        const auto replayed = w.mem.codec().replay_run_stream(w.mem.layout(), m_run);
        EXPECT_EQ(replayed.size(), 3u);
    });
    EXPECT_NO_THROW({
        const auto seg2 = mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::read_v3_run_segment(scoped_layout, w.sql_codec.env(), s_run, 2);
        });
        EXPECT_TRUE(seg2.takeover.has_value());
    });
    EXPECT_NO_THROW({
        const auto replayed = mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::replay_v3_run_stream(scoped_layout, w.sql_codec.env(), s_run);
        });
        EXPECT_EQ(replayed.size(), 3u);
    });
    w.check_parity("after takeover before initial lineage adoption");

    // A later takeover taken after the run holds the lineage writes lineage segment 2 and reads cleanly until tampered.
    w.write_takeover("takeover after lineage", "run-adopt");
    EXPECT_NO_THROW((void)w.mem.codec().read_run_segment(w.mem.layout(), m_run, 4));
    EXPECT_NO_THROW(mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
        (void)mv3::read_v3_run_segment(scoped_layout, w.sql_codec.env(), s_run, 4);
    }));
    w.check_parity("after takeover with lineage");

    DualPlannerWorld other(1);
    auto             op1 = mv3::first_pub("run-adopt", mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(op1);
    other.write_publication("op1", op1);
    auto op2 = mv3::next_pub(op1, 15);
    mv3::attach_same_generation_lineage(op2, *op1.run_lineage);
    other.write_publication("op2", op2);

    std::string                l_hdr, l_bdy, l_head;
    std::optional<std::string> l_peers;
    {
        QueryStmt q(other.db.db, "SELECT header, body, peers FROM lineage_segment WHERE sequence = 2;");
        ASSERT_TRUE(q.step());
        l_hdr   = q.blob(0);
        l_bdy   = q.blob(1);
        l_peers = q.opt_blob(2);
        QueryStmt qr(other.db.db, "SELECT head_id FROM lineage_ref;");
        ASSERT_TRUE(qr.step());
        l_head = qr.text(0);
    }
    exec_sql_with_three_blobs(
        w.db.db, "UPDATE lineage_segment SET header = ?1, body = ?2, peers = ?3 WHERE sequence = 2;",
        l_hdr, l_bdy, l_peers);
    exec_sql_with_text(w.db.db, "UPDATE lineage_ref SET head_id = ?1;", l_head);

    EXPECT_EQ(corrupt_reason_of([&] {
                  mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
                      (void)mv3::read_v3_run_segment(scoped_layout, w.sql_codec.env(), s_run, 4);
                  });
              }),
              std::optional<mv3::CorruptReason>(mv3::CorruptReason::TakeoverLineage));
}

TEST(SqliteV3Reads, TakeoverCarryingLineageOnRunWithoutLineageIsRefusedWithRunLineageDisagrees) {
    DualPlannerWorld w(1);
    const auto       p1 = mv3::first_pub("run-nolin", mv3::solo_budget(), 10);
    w.write_publication("start without lineage", p1);

    auto tk = transition::prepare_takeover(
        w.owner, "run-nolin", p1.journal_record.id, 1, p1.run_record, p1.journal_record, std::nullopt);
    ASSERT_TRUE(tk.has_value());
    const std::string lineage_id = program_run_lineage_id(w.owner, "run-nolin");
    const auto        generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        w.owner, lineage_id, 1, "run-nolin", tk->run_record.program_version_id(), tk->run_record.bundle_id(),
        tk->run_record.id(), tk->journal_record.id, std::nullopt, tk->run_record.created_at_ms()});
    tk->run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        w.owner, lineage_id, "run-nolin", 1, generation.id(), tk->run_record.id(), tk->journal_record.id,
        tk->journal_record.remaining_budget, tk->journal_record.inflight_reservation, std::nullopt,
        tk->run_record.created_at_ms(), tk->run_record.updated_at_ms()});

    const mv3::TakeoverWrite bad{w.owner, p1.journal_record.id, 1, *tk, nullptr};
    const auto check_refused = [&](const char* label, auto&& fn) {
        std::optional<mv3::RefusalReason> reason;
        std::optional<mv3::WritePlan>     planned;
        try {
            planned = fn();
        } catch (const mv3::WriteRefused& e) {
            reason = e.reason();
        }
        EXPECT_EQ(reason, std::optional<mv3::RefusalReason>(mv3::RefusalReason::RunLineageDisagrees))
            << label
            << (planned ? (" (planned instead: run_lineages=" + std::to_string(planned->run_lineages.size()) +
                           " lineage_moves=" + std::to_string(planned->lineage_moves.size()) +
                           " generation_rows=" + std::to_string(planned->generation_rows.size()) + ")")
                        : "");
    };

    mv3::Stage m_stage = w.mem.layout().begin_stage();
    check_refused("MemoryV3Codec::plan_takeover",
                  [&] { return w.mem.codec().plan_takeover(m_stage, w.mem.layout(), bad); });

    SqliteStage s_stage(w.db.db);
    check_refused("plan_v3_takeover", [&] {
        return mv3::with_v3_read_scope(w.sql_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_takeover(s_stage, scoped_layout, w.sql_codec.env(), bad);
        });
    });

    const std::uint64_t m_owner = *w.mem.layout().find_owner(w.owner);
    const std::uint64_t m_run   = *w.mem.layout().find_run(m_owner, "run-nolin");
    EXPECT_FALSE(w.mem.layout().run_lineage(m_run).has_value());

    const std::uint64_t s_owner = *w.sql_source.find_owner(w.owner);
    const std::uint64_t s_run   = *w.sql_source.find_run(s_owner, "run-nolin");
    EXPECT_FALSE(w.sql_source.run_lineage(s_run).has_value());
}

}  // namespace
}  // namespace neograph::program::detail::sqlite_v3

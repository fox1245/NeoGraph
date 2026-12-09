#include "fixtures/memory_v3_reads_fixtures.h"
#include "fixtures/sqlite_v3_reads_helper.h"
#include "fixtures/unique_temp_dir.h"

#include "memory_v3_codec.h"
#include "memory_v3_reads.h"
#include "publication_plan.h"
#include "record_v3_schema.h"
#include "record_v3_stream.h"
#include "sqlite_statement_cache.h"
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
#include <sqlite_v3_schema_generated.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <list>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define NEOGRAPH_KEPT_TEST_HAS_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(NEOGRAPH_KEPT_TEST_HAS_ASAN)
#define NEOGRAPH_KEPT_TEST_HAS_ASAN 1
#endif
#if defined(NEOGRAPH_KEPT_TEST_HAS_ASAN)
// The sanitizer runtime of every supported compiler exports the allocator statistics, but only some toolchains
// ship the header that declares them.
#if defined(__has_include) && __has_include(<sanitizer/allocator_interface.h>)
#include <sanitizer/allocator_interface.h>
#else
#include <cstddef>
extern "C" std::size_t __sanitizer_get_current_allocated_bytes(void);
#endif
#elif defined(__GLIBC__)
#include <malloc.h>
#elif defined(__APPLE__)
#include <malloc/malloc.h>
#endif

namespace neograph::program::detail::sqlite_v3 {
namespace {

namespace fs  = std::filesystem;
namespace mv3 = neograph::program::detail::memory_v3;
namespace rv3 = neograph::program::detail::record_v3;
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

struct ReadOnlySqlite {
    sqlite3* db = nullptr;

    explicit ReadOnlySqlite(const fs::path& path) {
        if (sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, nullptr) !=
            SQLITE_OK) {
            const std::string msg = db != nullptr ? sqlite3_errmsg(db) : "sqlite3_open_v2 failed";
            if (db != nullptr) {
                sqlite3_close(db);
                db = nullptr;
            }
            throw std::runtime_error("ReadOnlySqlite open failed: " + msg);
        }
        sqlite3_busy_timeout(db, 30000);
    }

    ~ReadOnlySqlite() {
        if (db != nullptr) {
            sqlite3_close(db);
            db = nullptr;
        }
    }

    ReadOnlySqlite(const ReadOnlySqlite&)            = delete;
    ReadOnlySqlite& operator=(const ReadOnlySqlite&) = delete;
};

struct ScopeDelta {
    std::uint64_t checks        = 0;
    std::uint64_t cold          = 0;
    std::uint64_t kept          = 0;
    std::uint64_t evicted       = 0;
    std::uint64_t released      = 0;
    std::size_t   kept_streams  = 0;
    std::size_t   kept_bytes    = 0;
    std::uint64_t digest_checks = 0;
    std::uint64_t digest_kept   = 0;
};

ScopeDelta delta_of(const mv3::ScopeStats& before, const mv3::ScopeStats& after) noexcept {
    return ScopeDelta{
        after.checks - before.checks,
        after.cold - before.cold,
        after.kept - before.kept,
        after.evicted - before.evicted,
        after.released - before.released,
        after.kept_streams,
        after.kept_bytes,
        after.digest_checks - before.digest_checks,
        after.digest_kept - before.digest_kept,
    };
}

SQLiteProgramTransitionStore::Options uncached_v3_options() {
    SQLiteProgramTransitionStore::Options opts;
    opts.write_format              = 3;
    opts.run_record_cache_capacity = 0;
    opts.generation_cache_capacity = 0;
    return opts;
}

SQLiteProgramTransitionStore::Options default_v3_options() {
    SQLiteProgramTransitionStore::Options opts;
    opts.write_format = 3;
    return opts;
}

rv3::Configuration config_with_budget(std::uint64_t frame_k, std::optional<std::int64_t> budget_bytes) {
    rv3::Configuration cfg = mv3::config_with_k(frame_k);
    if (budget_bytes.has_value()) {
        cfg.kept_scopes_budget_bytes = *budget_bytes;
    }
    return cfg;
}

std::uint64_t cold_frame_segments(std::uint64_t sequence, std::uint64_t frame_k) noexcept {
    if (sequence <= 1) return 0U;
    const std::uint64_t index       = (sequence - 1) % frame_k;
    const std::uint64_t frame_start = sequence - index;
    return index + (frame_start != 1 ? 1U : 0U);
}

struct PointReadRefStats {
    std::uint64_t checks = 0;
    std::uint64_t peers  = 0;
};

PointReadRefStats reference_point_read(const SqliteLayoutSource& source,
                                       const SqliteV3Codec&      codec,
                                       const rv3::SegmentKey&    key) {
    rv3::CheckCounter                   counter{0};
    const rv3::StreamReadEnv            env    = rv3::StreamReadEnv(codec.profiles(), codec.rules()).counting_checks(counter);
    std::unique_ptr<rv3::SegmentSource> seg_io = source.open_point_read_source(key);
    const rv3::PointRead                read   = rv3::assemble_point_read(env, *seg_io, key, nullptr);
    return PointReadRefStats{counter.load(), static_cast<std::uint64_t>(read.peers.size())};
}

std::uint64_t reference_write_scope_checks(const SqliteLayoutSource& source,
                                           const SqliteV3Codec&      codec,
                                           rv3::StreamKind           kind,
                                           std::uint64_t             subject,
                                           std::uint64_t             frame_k) {
    const auto head = source.head(kind, subject);
    if (!head.has_value()) return 0U;
    rv3::CheckCounter                     counter{0};
    const rv3::StreamReadEnv              env    = rv3::StreamReadEnv(codec.profiles(), codec.rules()).counting_checks(counter);
    const mv3::StreamId                   stream{kind, subject};
    std::unique_ptr<rv3::SegmentSource>   seg_io = source.open_write_source(std::span<const mv3::StreamId>(&stream, 1));
    (void)frame_k;
    (void)rv3::build_write_scope(env, *seg_io, kind, subject, head, codec.write_profile_id(), false);
    return counter.load();
}

std::uint64_t reference_replay_checks(const SqliteLayoutSource& source,
                                      const SqliteV3Codec&      codec,
                                      std::uint64_t             run_ordinal,
                                      std::uint64_t             head_sequence) {
    rv3::CheckCounter                   counter{0};
    const rv3::StreamReadEnv            env = rv3::StreamReadEnv(codec.profiles(), codec.rules()).counting_checks(counter);
    const mv3::StreamId                 stream{rv3::StreamKind::Run, run_ordinal};
    std::unique_ptr<rv3::SegmentSource> seg_io = source.open_write_source(std::span<const mv3::StreamId>(&stream, 1));
    rv3::StreamReplay                   replay(env, *seg_io, rv3::StreamKind::Run, run_ordinal, head_sequence);
    while (replay.next().has_value()) {
    }
    return counter.load();
}

ProgramTransitionPublication build_step_publication(const std::string&                  run_id,
                                                    const ProgramTransitionPublication& previous,
                                                    std::uint64_t                       sequence,
                                                    bool                                with_lineage) {
    auto pub = mv3::with_run_data(mv3::next_pub(previous, static_cast<std::int64_t>(10 * sequence)),
                                  [&](ProgramRunRecordData& data) { data.event_sequence = sequence; });
    pub.events = {mv3::make_event(run_id, sequence, ProgramEventKind::Started, ProgramStartedEvent{mv3::solo_budget()},
                                  static_cast<std::int64_t>(10 * sequence))};
    if (sequence == 2) {
        pub.commands = {mv3::command_for(run_id, 1)};
    }
    if (with_lineage) {
        mv3::attach_same_generation_lineage(pub, *previous.run_lineage);
    }
    return pub;
}

TEST(SqliteV3KeptStatistics, ColdHeadReadsReportScopeChecksFetchedSegmentsAndStatements) {
    for (const std::uint64_t frame_k : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{8}}) {
        for (const bool with_lineage : {false, true}) {
            SCOPED_TRACE("frame_k=" + std::to_string(frame_k) + " with_lineage=" + (with_lineage ? "true" : "false"));
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-kept-reads-");
            const fs::path                                     db_path = dir.path() / "store.db";
            const ShadowHookGuard                              hook_guard(db_path.string());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [frame_k](rv3::Configuration& cfg) {
                    cfg = config_with_budget(frame_k, 0);
                });
            SQLiteProgramTransitionStore store(db_path.string(), uncached_v3_options());

            const std::string   run_id = "run-head";
            const std::uint64_t total  = 3 * frame_k + 2;
            auto                first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
            if (with_lineage) {
                mv3::attach_initial_lineage(first);
            }
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);

            std::vector<ProgramTransitionPublication> chain;
            chain.push_back(std::move(first));
            for (std::uint64_t seq = 2; seq <= total; ++seq) {
                auto next = build_step_publication(run_id, chain.back(), seq, with_lineage);
                ASSERT_EQ(store.compare_publish_sync(kOwner, chain.back().journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                chain.push_back(std::move(next));
            }

            const std::string rel_parent = "run-rel-parent";
            auto              rel_start  = mv3::first_pub(rel_parent, mv3::parent_budget(), 10);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, rel_start), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(
                store.insert_child_relation_sync(
                    kOwner, rel_parent, 1,
                    mv3::child_record("child-1", mv3::leaf_grant(), rel_parent, 1, ProgramChildState::Publishing))
                    .status,
                ProgramChildRelationStatus::Applied);
            ASSERT_EQ(
                store.insert_child_relation_sync(
                    kOwner, rel_parent, 1,
                    mv3::child_record("child-2", mv3::leaf_grant(), rel_parent, 1, ProgramChildState::Publishing))
                    .status,
                ProgramChildRelationStatus::Applied);

            const ReadOnlySqlite     ro(db_path);
            const SqliteLayoutSource ro_source(ro.db);
            const SqliteV3Codec      ro_codec(ro.db, config_with_budget(frame_k, 0), false);
            const auto               owner_ord = ro_source.find_owner(kOwner);
            ASSERT_TRUE(owner_ord.has_value());
            const auto run_ord = ro_source.find_run(*owner_ord, run_id);
            ASSERT_TRUE(run_ord.has_value());
            const rv3::SegmentKey run_key{rv3::StreamKind::Run, *run_ord, total};
            const auto            run_ref_stats       = reference_point_read(ro_source, ro_codec, run_key);
            const std::uint64_t   expected_run_checks = run_ref_stats.checks;
            ASSERT_GT(expected_run_checks, 0U);
            const std::uint64_t   run_peers = run_ref_stats.peers;
            const std::uint64_t   expected_run_frame_segs =
                (1U + run_peers) * cold_frame_segments(total, frame_k);
            const std::uint64_t expected_run_segs = 1U + run_peers + expected_run_frame_segs;

            {
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                SqliteStoreShadowAccess::reset_statement_count(store);
                const auto latest = store.latest_sync(kOwner, run_id);
                const auto after  = SqliteStoreShadowAccess::scope_stats(store);
                const auto fetch  = SqliteStoreShadowAccess::segment_fetch_stats(store);
                const auto stmts  = SqliteStoreShadowAccess::statement_count(store);
                ASSERT_TRUE(latest.has_value());
                const auto delta = delta_of(before, after);
                ASSERT_EQ(delta.cold, 1U + run_peers) << "stmts=" << stmts;
                ASSERT_EQ(delta.kept, 0U) << "stmts=" << stmts;
                ASSERT_EQ(delta.kept_streams, 0U);
                ASSERT_EQ(delta.kept_bytes, 0U);
                ASSERT_EQ(delta.checks, expected_run_checks) << "stmts=" << stmts;
                ASSERT_EQ(fetch.frame_segments, expected_run_frame_segs) << "stmts=" << stmts;
                ASSERT_EQ(fetch.segments, expected_run_segs) << "stmts=" << stmts;
                ASSERT_GE(stmts, fetch.segments);
            }

            {
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                SqliteStoreShadowAccess::reset_statement_count(store);
                const auto loaded = store.load_sync(kOwner, run_id);
                const auto after  = SqliteStoreShadowAccess::scope_stats(store);
                const auto fetch  = SqliteStoreShadowAccess::segment_fetch_stats(store);
                const auto stmts  = SqliteStoreShadowAccess::statement_count(store);
                ASSERT_TRUE(loaded.has_value());
                const auto delta = delta_of(before, after);
                EXPECT_EQ(delta.cold, 1U + run_peers) << "stmts=" << stmts;
                EXPECT_EQ(delta.kept, 0U);
                EXPECT_EQ(delta.checks, expected_run_checks) << "stmts=" << stmts;
                EXPECT_EQ(fetch.frame_segments, expected_run_frame_segs) << "stmts=" << stmts;
                EXPECT_EQ(fetch.segments, expected_run_segs) << "stmts=" << stmts;
                EXPECT_GE(stmts, fetch.segments);
            }

            if (with_lineage) {
                const std::string lineage_id = chain.front().run_lineage->lineage_id();
                const auto        lin_ord    = ro_source.find_lineage(*owner_ord, lineage_id);
                ASSERT_TRUE(lin_ord.has_value());
                const rv3::SegmentKey lin_key{rv3::StreamKind::Lineage, *lin_ord, total};
                const std::uint64_t   expected_lin_checks =
                    reference_point_read(ro_source, ro_codec, lin_key).checks;
                ASSERT_GT(expected_lin_checks, 0U);
                const std::uint64_t expected_lin_frame_segs = cold_frame_segments(total, frame_k);
                const std::uint64_t expected_lin_segs       = 1U + expected_lin_frame_segs;

                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                SqliteStoreShadowAccess::reset_statement_count(store);
                const auto lin   = store.load_lineage_sync(kOwner, lineage_id);
                const auto after = SqliteStoreShadowAccess::scope_stats(store);
                const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
                const auto stmts = SqliteStoreShadowAccess::statement_count(store);
                ASSERT_TRUE(lin.has_value());
                const auto delta = delta_of(before, after);
                EXPECT_EQ(delta.cold, 1U) << "stmts=" << stmts;
                EXPECT_EQ(delta.kept, 0U);
                EXPECT_EQ(delta.checks, expected_lin_checks) << "stmts=" << stmts;
                EXPECT_EQ(fetch.frame_segments, expected_lin_frame_segs) << "stmts=" << stmts;
                EXPECT_EQ(fetch.segments, expected_lin_segs) << "stmts=" << stmts;
                EXPECT_GE(stmts, fetch.segments);
            }

            {
                const auto rel_parent_ord = ro_source.find_run(*owner_ord, rel_parent);
                ASSERT_TRUE(rel_parent_ord.has_value());
                const rv3::SegmentKey rel_key{rv3::StreamKind::Relation, *rel_parent_ord, 2};
                const std::uint64_t   expected_rel_checks =
                    reference_point_read(ro_source, ro_codec, rel_key).checks;
                ASSERT_GT(expected_rel_checks, 0U);
                const std::uint64_t expected_rel_frame_segs = cold_frame_segments(2, frame_k);
                const std::uint64_t expected_rel_segs       = 1U + expected_rel_frame_segs;

                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                SqliteStoreShadowAccess::reset_statement_count(store);
                const auto rel_head = store.load_child_relation_head_sync(kOwner, rel_parent);
                const auto after    = SqliteStoreShadowAccess::scope_stats(store);
                const auto fetch    = SqliteStoreShadowAccess::segment_fetch_stats(store);
                const auto stmts    = SqliteStoreShadowAccess::statement_count(store);
                ASSERT_TRUE(rel_head.has_value());
                const auto delta = delta_of(before, after);
                EXPECT_EQ(delta.cold, 1U) << "stmts=" << stmts;
                EXPECT_EQ(delta.kept, 0U);
                EXPECT_EQ(delta.checks, expected_rel_checks) << "stmts=" << stmts;
                EXPECT_EQ(fetch.frame_segments, expected_rel_frame_segs) << "stmts=" << stmts;
                EXPECT_EQ(fetch.segments, expected_rel_segs) << "stmts=" << stmts;
                EXPECT_GE(stmts, fetch.segments);
            }
        }
    }
}

TEST(SqliteV3KeptStatistics, ColdWritesReportScopeChecksFetchedFrameSegmentsAndStatements) {
    for (const std::uint64_t frame_k : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{8}}) {
        for (const bool with_lineage : {false, true}) {
            SCOPED_TRACE("frame_k=" + std::to_string(frame_k) + " with_lineage=" + (with_lineage ? "true" : "false"));
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-kept-writes-");
            const fs::path                                     db_path = dir.path() / "store.db";
            const ShadowHookGuard                              hook_guard(db_path.string());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [frame_k](rv3::Configuration& cfg) {
                    cfg = config_with_budget(frame_k, 0);
                });
            SQLiteProgramTransitionStore store(db_path.string(), uncached_v3_options());

            const std::string run_id = "run-write";
            auto              first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
            if (with_lineage) {
                mv3::attach_initial_lineage(first);
            }

            {
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                SqliteStoreShadowAccess::reset_statement_count(store);
                ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
                const auto after = SqliteStoreShadowAccess::scope_stats(store);
                const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
                const auto stmts = SqliteStoreShadowAccess::statement_count(store);
                const auto delta = delta_of(before, after);
                EXPECT_EQ(delta.checks, 0U) << "first_stmts=" << stmts;
                EXPECT_EQ(delta.cold, 0U);
                EXPECT_EQ(delta.kept, 0U);
                EXPECT_EQ(fetch.segments, 0U);
                EXPECT_EQ(fetch.frame_segments, 0U);
                EXPECT_GT(stmts, 0U);
            }

            const ReadOnlySqlite     ro(db_path);
            const SqliteLayoutSource ro_source(ro.db);
            const SqliteV3Codec      ro_codec(ro.db, config_with_budget(frame_k, 0), false);
            const auto               owner_ord = ro_source.find_owner(kOwner);
            ASSERT_TRUE(owner_ord.has_value());
            const auto run_ord = ro_source.find_run(*owner_ord, run_id);
            ASSERT_TRUE(run_ord.has_value());
            const std::optional<std::uint64_t> lin_ord =
                with_lineage ? ro_source.find_lineage(*owner_ord, first.run_lineage->lineage_id()) : std::nullopt;
            if (with_lineage) {
                ASSERT_TRUE(lin_ord.has_value());
            }

            std::vector<ProgramTransitionPublication> chain;
            chain.push_back(std::move(first));
            const std::uint64_t total = 3 * frame_k + 2;
            for (std::uint64_t seq = 2; seq <= total; ++seq) {
                const std::uint64_t prev_seq = seq - 1;
                const std::uint64_t read_run_checks =
                    reference_point_read(ro_source, ro_codec, rv3::SegmentKey{rv3::StreamKind::Run, *run_ord, prev_seq})
                        .checks;
                const std::uint64_t write_run_checks =
                    reference_write_scope_checks(ro_source, ro_codec, rv3::StreamKind::Run, *run_ord, frame_k);
                std::uint64_t write_lin_checks = 0;
                if (with_lineage) {
                    write_lin_checks = reference_write_scope_checks(
                        ro_source, ro_codec, rv3::StreamKind::Lineage, *lin_ord, frame_k);
                    ASSERT_GT(write_lin_checks, 0U);
                }
                ASSERT_GT(write_run_checks, 0U);

                auto next = build_step_publication(run_id, chain.back(), seq, with_lineage);

                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                SqliteStoreShadowAccess::reset_statement_count(store);
                ASSERT_EQ(store.compare_publish_sync(kOwner, chain.back().journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                const auto after = SqliteStoreShadowAccess::scope_stats(store);
                const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
                const auto stmts = SqliteStoreShadowAccess::statement_count(store);
                const auto delta = delta_of(before, after);

                EXPECT_EQ(delta.kept, 0U);
                EXPECT_EQ(delta.kept_streams, 0U);
                EXPECT_EQ(delta.kept_bytes, 0U);
                EXPECT_GT(stmts, fetch.segments);

                if (!with_lineage) {
                    const std::uint64_t expected_frame_segs =
                        cold_frame_segments(prev_seq, frame_k) + cold_frame_segments(seq, frame_k);
                    ASSERT_EQ(delta.cold, 2U) << "seq=" << seq << " stmts=" << stmts;
                    ASSERT_EQ(delta.checks, read_run_checks + write_run_checks)
                        << "seq=" << seq << " stmts=" << stmts;
                    ASSERT_EQ(fetch.frame_segments, expected_frame_segs) << "seq=" << seq << " stmts=" << stmts;
                    ASSERT_EQ(fetch.segments, 1U + expected_frame_segs) << "seq=" << seq << " stmts=" << stmts;
                } else {
                    ASSERT_GE(delta.cold, 2U) << "seq=" << seq << " stmts=" << stmts;
                    ASSERT_GE(delta.checks, write_run_checks + write_lin_checks)
                        << "seq=" << seq << " stmts=" << stmts;
                    ASSERT_GE(fetch.frame_segments, 2U * cold_frame_segments(seq, frame_k))
                        << "seq=" << seq << " stmts=" << stmts;
                    ASSERT_GE(fetch.segments, fetch.frame_segments + 1U);
                }
                chain.push_back(std::move(next));
            }
        }
    }
}

TEST(SqliteV3KeptStatistics, ReplayReportsChecksFetchedSegmentsAndStatementsAcrossFrames) {
    for (const std::uint64_t frame_k : {std::uint64_t{2}, std::uint64_t{8}}) {
        for (const bool with_lineage : {false, true}) {
            SCOPED_TRACE("frame_k=" + std::to_string(frame_k) + " with_lineage=" + (with_lineage ? "true" : "false"));
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-kept-replay-");
            const fs::path                                     db_path = dir.path() / "store.db";
            const ShadowHookGuard                              hook_guard(db_path.string());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [frame_k](rv3::Configuration& cfg) {
                    cfg = mv3::config_with_k(frame_k);
                });
            SQLiteProgramTransitionStore store(db_path.string(), default_v3_options());

            const std::string   run_id = "run-replay";
            const std::uint64_t total  = 3 * frame_k;
            auto                first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
            if (with_lineage) {
                mv3::attach_initial_lineage(first);
            }
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);

            std::vector<ProgramTransitionPublication> chain;
            chain.push_back(std::move(first));
            for (std::uint64_t seq = 2; seq <= total; ++seq) {
                auto next = build_step_publication(run_id, chain.back(), seq, with_lineage);
                ASSERT_EQ(store.compare_publish_sync(kOwner, chain.back().journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                chain.push_back(std::move(next));
            }

            const ReadOnlySqlite     ro(db_path);
            const SqliteLayoutSource ro_source(ro.db);
            const SqliteV3Codec      ro_codec(ro.db, mv3::config_with_k(frame_k), false);
            const auto               owner_ord = ro_source.find_owner(kOwner);
            ASSERT_TRUE(owner_ord.has_value());
            const auto run_ord = ro_source.find_run(*owner_ord, run_id);
            ASSERT_TRUE(run_ord.has_value());
            const std::uint64_t linear_run_checks =
                reference_replay_checks(ro_source, ro_codec, *run_ord, total);
            ASSERT_GT(linear_run_checks, 0U);

            {
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                SqliteStoreShadowAccess::reset_statement_count(store);
                const auto events = store.load_events_sync(kOwner, run_id, 0);
                const auto after  = SqliteStoreShadowAccess::scope_stats(store);
                const auto fetch  = SqliteStoreShadowAccess::segment_fetch_stats(store);
                const auto stmts  = SqliteStoreShadowAccess::statement_count(store);
                ASSERT_EQ(events.size(), total);
                const auto delta = delta_of(before, after);
                ASSERT_GE(delta.checks, linear_run_checks)
                    << "events_checks=" << delta.checks << " segs=" << fetch.segments
                    << " frame_segs=" << fetch.frame_segments << " stmts=" << stmts;
                ASSERT_GE(fetch.segments, total) << "stmts=" << stmts;
                ASSERT_GT(stmts, total);
            }

            {
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                SqliteStoreShadowAccess::reset_statement_count(store);
                store.verify_stored_history_sync(kOwner, run_id);
                const auto after = SqliteStoreShadowAccess::scope_stats(store);
                const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
                const auto stmts = SqliteStoreShadowAccess::statement_count(store);
                const auto delta = delta_of(before, after);
                ASSERT_GE(delta.checks, linear_run_checks)
                    << "verify_checks=" << delta.checks << " segs=" << fetch.segments
                    << " frame_segs=" << fetch.frame_segments << " stmts=" << stmts;
                ASSERT_GE(fetch.segments, total) << "stmts=" << stmts;
                ASSERT_GT(stmts, total);
            }
        }
    }
}

TEST(SqliteV3KeptStatistics, DefaultStoreTracksWorkAndStatementCountersAcrossOperations) {
    for (const bool with_lineage : {false, true}) {
        SCOPED_TRACE(std::string("with_lineage=") + (with_lineage ? "true" : "false"));
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-kept-default-");
        const fs::path                                     db_path = dir.path() / "store.db";
        SQLiteProgramTransitionStore                       store(db_path.string(), default_v3_options());

        const std::string   run_id = "run-default";
        const std::uint64_t total  = static_cast<std::uint64_t>(2 * rv3::schema_data().configuration.restart_frame_k);
        auto                first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        if (with_lineage) {
            mv3::attach_initial_lineage(first);
        }

        SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
        SqliteStoreShadowAccess::reset_statement_count(store);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
        const std::uint64_t first_stmts = SqliteStoreShadowAccess::statement_count(store);

        std::vector<ProgramTransitionPublication> chain;
        chain.push_back(std::move(first));
        std::uint64_t inc2_stmts  = 0;
        std::uint64_t inc16_stmts = 0;
        ScopeDelta    inc16_delta;
        SqliteStoreShadowAccess::SegmentFetchStats inc16_fetch;
        for (std::uint64_t seq = 2; seq <= total; ++seq) {
            auto       next   = build_step_publication(run_id, chain.back(), seq, with_lineage);
            const auto before = SqliteStoreShadowAccess::scope_stats(store);
            SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
            SqliteStoreShadowAccess::reset_statement_count(store);
            ASSERT_EQ(store.compare_publish_sync(kOwner, chain.back().journal_record.id, 1, next),
                      ProgramTransitionPublishResult::Published);
            const auto after = SqliteStoreShadowAccess::scope_stats(store);
            const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
            const auto stmts = SqliteStoreShadowAccess::statement_count(store);
            if (seq == 2) {
                inc2_stmts = stmts;
            }
            if (seq == total) {
                inc16_stmts = stmts;
                inc16_delta = delta_of(before, after);
                inc16_fetch = fetch;
            }
            chain.push_back(std::move(next));
        }

        const auto before_latest = SqliteStoreShadowAccess::scope_stats(store);
        SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
        SqliteStoreShadowAccess::reset_statement_count(store);
        ASSERT_TRUE(store.latest_sync(kOwner, run_id).has_value());
        const auto          latest_delta = delta_of(before_latest, SqliteStoreShadowAccess::scope_stats(store));
        const auto          latest_fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
        const std::uint64_t latest_stmts = SqliteStoreShadowAccess::statement_count(store);

        const auto before_load = SqliteStoreShadowAccess::scope_stats(store);
        SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
        SqliteStoreShadowAccess::reset_statement_count(store);
        ASSERT_TRUE(store.load_sync(kOwner, run_id).has_value());
        const auto          load_delta = delta_of(before_load, SqliteStoreShadowAccess::scope_stats(store));
        const auto          load_fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
        const std::uint64_t load_stmts = SqliteStoreShadowAccess::statement_count(store);

        const auto before_events = SqliteStoreShadowAccess::scope_stats(store);
        SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
        SqliteStoreShadowAccess::reset_statement_count(store);
        ASSERT_EQ(store.load_events_sync(kOwner, run_id, 0).size(), total);
        const auto          events_delta = delta_of(before_events, SqliteStoreShadowAccess::scope_stats(store));
        const auto          events_fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
        const std::uint64_t events_stmts = SqliteStoreShadowAccess::statement_count(store);

        const auto before_verify = SqliteStoreShadowAccess::scope_stats(store);
        SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
        SqliteStoreShadowAccess::reset_statement_count(store);
        store.verify_stored_history_sync(kOwner, run_id);
        const auto          verify_delta = delta_of(before_verify, SqliteStoreShadowAccess::scope_stats(store));
        const auto          verify_fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
        const std::uint64_t verify_stmts = SqliteStoreShadowAccess::statement_count(store);

        std::ostringstream summary;
        summary << "first_stmts=" << first_stmts
                << " inc2_stmts=" << inc2_stmts
                << " inc" << total << "=(checks=" << inc16_delta.checks << ",cold=" << inc16_delta.cold
                << ",kept=" << inc16_delta.kept << ",segs=" << inc16_fetch.segments
                << ",frame_segs=" << inc16_fetch.frame_segments << ",stmts=" << inc16_stmts << ")"
                << " latest=(checks=" << latest_delta.checks << ",kept=" << latest_delta.kept
                << ",segs=" << latest_fetch.segments << ",frame_segs=" << latest_fetch.frame_segments
                << ",stmts=" << latest_stmts << ")"
                << " load=(checks=" << load_delta.checks << ",kept=" << load_delta.kept
                << ",segs=" << load_fetch.segments << ",frame_segs=" << load_fetch.frame_segments
                << ",stmts=" << load_stmts << ")"
                << " events=(checks=" << events_delta.checks << ",segs=" << events_fetch.segments
                << ",stmts=" << events_stmts << ")"
                << " verify=(checks=" << verify_delta.checks << ",segs=" << verify_fetch.segments
                << ",stmts=" << verify_stmts << ")";

        EXPECT_GT(inc16_delta.checks + inc16_delta.kept, 0U) << summary.str();
        EXPECT_GT(latest_delta.checks + latest_delta.kept, 0U);
        EXPECT_GT(load_delta.checks + load_delta.kept, 0U);
        EXPECT_GT(events_delta.checks, 0U);
        EXPECT_GT(verify_delta.checks, 0U);

        SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
        SqliteStoreShadowAccess::reset_statement_count(store);
        EXPECT_EQ(SqliteStoreShadowAccess::segment_fetch_stats(store),
                  (SqliteStoreShadowAccess::SegmentFetchStats{0U, 0U}));
        EXPECT_EQ(SqliteStoreShadowAccess::statement_count(store), 0U);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Steady writes, byte-for-byte parity against zero-budget store, and uncommitted write isolation
// ---------------------------------------------------------------------------------------------------------------------

void expect_same_kept_table(const std::vector<mv3::KeptStream>& expected,
                            const std::vector<mv3::KeptStream>& actual,
                            std::string_view                    context) {
    ASSERT_EQ(actual.size(), expected.size()) << context;
    for (std::size_t i = 0; i < expected.size(); ++i) {
        SCOPED_TRACE(std::string(context) + " index=" + std::to_string(i));
        const auto& a = expected[i];
        const auto& b = actual[i];
        EXPECT_EQ(a.layout_serial, b.layout_serial);
        EXPECT_EQ(a.stream.kind, b.stream.kind);
        EXPECT_EQ(a.stream.subject, b.stream.subject);
        EXPECT_EQ(a.head_sequence, b.head_sequence);
        EXPECT_EQ(a.head_id, b.head_id);
        EXPECT_EQ(a.profile_id, b.profile_id);
        EXPECT_EQ(a.index_in_frame, b.index_in_frame);
        EXPECT_EQ(a.data_version, b.data_version);
        EXPECT_EQ(a.frame_digests, b.frame_digests);
        EXPECT_EQ(a.frame != nullptr, b.frame != nullptr);
        EXPECT_EQ(a.head_content != nullptr, b.head_content != nullptr);
        EXPECT_EQ(a.content_ref, b.content_ref);
        EXPECT_EQ(a.content_data_version, b.content_data_version);
        EXPECT_EQ(a.relation_content != nullptr, b.relation_content != nullptr);
        if (a.relation_content != nullptr && b.relation_content != nullptr) {
            EXPECT_EQ(a.relation_content->head.serialize_canonical(), b.relation_content->head.serialize_canonical());
        }
        EXPECT_EQ(a.relation_content_ref, b.relation_content_ref);
        EXPECT_EQ(a.byte_size(), b.byte_size());
    }
}

void compare_two_sql_stores_public_reads(const SQLiteProgramTransitionStore& lhs,
                                         const SQLiteProgramTransitionStore& rhs,
                                         const test_support::ShadowSubjects& subjects,
                                         const std::string&                  label) {
    SCOPED_TRACE("SQLite store public reads parity after: " + label);
    test_support::Differences           found;
    test_support::Diff                  diff(found);
    const std::string&                  owner       = subjects.owner;
    const std::array<std::uint64_t, 5>  afters      = {0, 1, 2, 3, 1000};
    const std::array<std::uint64_t, 4>  generations = {0, 1, 2, 3};

    for (const std::string& r : subjects.runs) {
        diff.set_context("owner '" + owner + "', run '" + r + "': ");
        diff.same(lhs.load_sync(owner, r), rhs.load_sync(owner, r), "load_sync");
        diff.same(lhs.latest_sync(owner, r), rhs.latest_sync(owner, r), "latest_sync");

        const auto l_pub = lhs.load_run_publication_head_sync(owner, r);
        const auto r_pub = rhs.load_run_publication_head_sync(owner, r);
        diff.check(l_pub.has_value() == r_pub.has_value(), "load_run_publication_head_sync presence");
        if (l_pub && r_pub) {
            diff.same(std::optional<ProgramRunRecord>(l_pub->run_record),
                      std::optional<ProgramRunRecord>(r_pub->run_record), "pub_head.run_record");
            diff.same(std::optional<ProgramJournalRecord>(l_pub->journal_record),
                      std::optional<ProgramJournalRecord>(r_pub->journal_record), "pub_head.journal_record");
        }

        const auto l_cmd = lhs.load_command_publication_head_sync(owner, r);
        const auto r_cmd = rhs.load_command_publication_head_sync(owner, r);
        diff.check(l_cmd.has_value() == r_cmd.has_value(), "load_command_publication_head_sync presence");
        if (l_cmd && r_cmd) {
            diff.same(std::optional<ProgramRunRecord>(l_cmd->run_record),
                      std::optional<ProgramRunRecord>(r_cmd->run_record), "cmd_head.run_record");
            diff.same(std::optional<ProgramJournalRecord>(l_cmd->journal_record),
                      std::optional<ProgramJournalRecord>(r_cmd->journal_record), "cmd_head.journal_record");
            diff.same(l_cmd->latest_command, r_cmd->latest_command, "cmd_head.latest_command");
        }

        for (const std::uint64_t after : afters) {
            diff.same(lhs.load_events_sync(owner, r, after), rhs.load_events_sync(owner, r, after),
                      "load_events_sync");
            diff.same(lhs.load_effects_sync(owner, r, after), rhs.load_effects_sync(owner, r, after),
                      "load_effects_sync");
            diff.same(lhs.load_javascript_commands_sync(owner, r, after),
                      rhs.load_javascript_commands_sync(owner, r, after), "load_javascript_commands_sync");
            diff.same(lhs.load_context_publications_sync(owner, r, after),
                      rhs.load_context_publications_sync(owner, r, after), "load_context_publications_sync");
        }
        diff.same(lhs.load_hook_outbox_entries_sync(owner, r), rhs.load_hook_outbox_entries_sync(owner, r),
                  "load_hook_outbox_entries_sync");
        diff.same(lhs.load_child_syntheses_sync(owner, r), rhs.load_child_syntheses_sync(owner, r),
                  "load_child_syntheses_sync");
        diff.same(lhs.load_migration_plan_sync(owner, r), rhs.load_migration_plan_sync(owner, r),
                  "load_migration_plan_sync");
        diff.same(lhs.load_run_lineage_sync(owner, r), rhs.load_run_lineage_sync(owner, r),
                  "load_run_lineage_sync");
        diff.same(lhs.load_execution_lease_sync(owner, r), rhs.load_execution_lease_sync(owner, r),
                  "load_execution_lease_sync");
        diff.same(lhs.load_child_relation_head_sync(owner, r), rhs.load_child_relation_head_sync(owner, r),
                  "load_child_relation_head_sync");
        diff.same(lhs.load_child_relations_sync(owner, r, false), rhs.load_child_relations_sync(owner, r, false),
                  "load_child_relations_sync(all)");
        diff.same(lhs.load_child_relations_sync(owner, r, true), rhs.load_child_relations_sync(owner, r, true),
                  "load_child_relations_sync(open)");
        for (const std::string& c : subjects.children) {
            diff.same(lhs.load_child_relation_sync(owner, r, c), rhs.load_child_relation_sync(owner, r, c),
                      "load_child_relation_sync");
        }
    }

    for (const std::string& l : subjects.lineages) {
        diff.set_context("owner '" + owner + "', lineage '" + l + "': ");
        diff.same(lhs.load_lineage_sync(owner, l), rhs.load_lineage_sync(owner, l), "load_lineage_sync");
        std::set<std::string> heads;
        if (const auto it = subjects.lineage_heads.find(l); it != subjects.lineage_heads.end()) {
            heads = it->second;
        }
        heads.insert("sha256:not-a-head");
        for (const std::string& h : heads) {
            diff.same(lhs.load_lineage_head_sync(owner, l, h), rhs.load_lineage_head_sync(owner, l, h),
                      "load_lineage_head_sync");
        }
        for (const std::uint64_t g : generations) {
            diff.same(lhs.load_generation_sync(owner, l, g), rhs.load_generation_sync(owner, l, g),
                      "load_generation_sync");
            const auto li = lhs.load_generation_initial_publication_sync(owner, l, g);
            const auto ri = rhs.load_generation_initial_publication_sync(owner, l, g);
            diff.check(li.has_value() == ri.has_value(), "load_generation_initial_publication_sync presence");
            if (li && ri) {
                diff.check(li->serialize_canonical() == ri->serialize_canonical(),
                           "load_generation_initial_publication_sync bytes");
            }
        }
    }

    for (const std::string& entry : found) {
        ADD_FAILURE() << entry;
    }
}

// Makes, on `db`, an empty table in the connection's temporary schema for every table of the layout and of the older
// layout, with the columns of the table of the main schema: a statement that leaves the schema of a table to name
// resolution reads or writes the empty one.
void shadow_layout_tables_in_temp_schema(sqlite3* db) {
    const auto shadow = [db](std::string_view table) {
        const std::string sql = "CREATE TEMP TABLE " + std::string(table) + " AS SELECT * FROM main." +
                                std::string(table) + " WHERE 0;";
        char* error = nullptr;
        if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
            const std::string message = error != nullptr ? error : "sqlite3_exec failed";
            sqlite3_free(error);
            throw std::runtime_error("cannot shadow " + std::string(table) + ": " + message);
        }
    };
    for (const auto& table : schema::kTables) shadow(table.name);
    for (const auto table : schema::kLegacyV2Tables) shadow(table);
}

struct KeptVsZeroPair {
    neograph::graph::test_support::UniqueTempDir kept_dir;
    neograph::graph::test_support::UniqueTempDir cold_dir;
    std::string                                kept_path;
    std::string                                cold_path;
    ShadowHookGuard                            kept_guard;
    ShadowHookGuard                            cold_guard;
    std::uint64_t                              frame_k;
    // With shadowing, the kept store's connection holds an empty temporary table of every layout table's name, every
    // table access of that connection that resolves to the temporary schema is recorded, and the test's own SQL on the
    // kept file goes through a second connection.
    bool                                       shadow_kept_tables;
    // When set, every publication the kept store committed is followed by a check of the head content its write kept.
    bool                                       check_seeded_content = false;
    std::vector<std::string>                   temp_schema_accesses;
    mv3::Both                                  mem;
    SQLiteProgramTransitionStore               kept_store;
    SQLiteProgramTransitionStore               cold_store;
    sqlite3*                                   kept_view = nullptr;

    // `cold_without_statement_cache` runs the budget-0 store with every statement prepared for its use, as with no
    // statement cache, so that the kept store (cached statements) is compared with a run that has none.
    explicit KeptVsZeroPair(std::uint64_t k, bool shadow = false, bool cold_without_statement_cache = false)
        : kept_dir("neograph-sqlite-kept-eq-"),
          cold_dir("neograph-sqlite-zero-eq-"),
          kept_path(kept_dir.file("store.db")),
          cold_path(cold_dir.file("store.db")),
          kept_guard(kept_path),
          cold_guard(cold_path),
          frame_k(k),
          shadow_kept_tables(shadow),
          mem(k),
          kept_store(kept_path, [this, k] {
              if (shadow_kept_tables) {
                  SqliteStoreShadowAccess::set_next_open_configuration_hook(
                      kept_path, [k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(k); });
                  { const SQLiteProgramTransitionStore create_the_tables(kept_path, default_v3_options()); }
                  SqliteStoreShadowAccess::set_next_open_pragma_hook(kept_path, &shadow_layout_tables_in_temp_schema);
              }
              SqliteStoreShadowAccess::set_next_open_configuration_hook(
                  kept_path, [k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(k); });
              return default_v3_options();
          }()),
          cold_store(cold_path, [this, k] {
              SqliteStoreShadowAccess::set_next_open_configuration_hook(
                  cold_path, [k](rv3::Configuration& cfg) { cfg = config_with_budget(k, 0); });
              return default_v3_options();
          }()) {
        if (cold_without_statement_cache) {
            SqliteStoreShadowAccess::set_statement_cache_enabled(cold_store, false);
        }
        if (shadow_kept_tables) {
            if (sqlite3_open_v2(kept_path.c_str(), &kept_view, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                nullptr) != SQLITE_OK) {
                throw std::runtime_error("cannot open a second connection to the kept store's file");
            }
            sqlite3_busy_timeout(kept_view, 30000);
            sqlite3_set_authorizer(kept_db(), &KeptVsZeroPair::record_temp_schema_access, this);
            if (sqlite3* reader_db = kept_reader_db(); reader_db != nullptr && reader_db != kept_db()) {
                sqlite3_set_authorizer(reader_db, &KeptVsZeroPair::record_temp_schema_access, this);
            }
        }
    }

    ~KeptVsZeroPair() {
        if (shadow_kept_tables) {
            sqlite3_set_authorizer(kept_db(), nullptr, nullptr);
            if (sqlite3* reader_db = kept_reader_db(); reader_db != nullptr && reader_db != kept_db()) {
                sqlite3_set_authorizer(reader_db, nullptr, nullptr);
            }
        }
        if (kept_view != nullptr) {
            sqlite3_close(kept_view);
        }
    }
    KeptVsZeroPair(const KeptVsZeroPair&)            = delete;
    KeptVsZeroPair& operator=(const KeptVsZeroPair&) = delete;

    static int record_temp_schema_access(void* self, int action, const char* first, const char* second,
                                         const char* database, const char*) {
        if (database != nullptr && std::string_view(database) == "temp") {
            static_cast<KeptVsZeroPair*>(self)->temp_schema_accesses.push_back(
                "action " + std::to_string(action) + " on " + (first != nullptr ? first : "") + "." +
                (second != nullptr ? second : ""));
        }
        return SQLITE_OK;
    }

    [[nodiscard]] sqlite3* kept_db() const noexcept {
        return SqliteStoreShadowAccess::database_handle(kept_store);
    }

    [[nodiscard]] sqlite3* kept_reader_db() const noexcept {
        return SqliteStoreShadowAccess::reader_database_handle(kept_store);
    }

    // The connection the test's own SQL on the kept file uses.
    [[nodiscard]] sqlite3* kept_test_db() const noexcept { return kept_view != nullptr ? kept_view : kept_db(); }

    [[nodiscard]] sqlite3* cold_db() const noexcept {
        return SqliteStoreShadowAccess::database_handle(cold_store);
    }

    // Reports the accesses recorded since the last report, under `label`.
    void expect_no_temp_schema_access(const std::string& label) {
        std::string listed;
        for (const std::string& access : temp_schema_accesses) listed += access + "; ";
        EXPECT_TRUE(temp_schema_accesses.empty()) << label << ": " << listed;
        temp_schema_accesses.clear();
    }

    [[nodiscard]] static std::string head_of(const SQLiteProgramTransitionStore& store, const std::string& run_id) {
        const auto latest = store.latest_sync(kOwner, run_id);
        return latest ? latest->id : std::string();
    }

    void assert_parity_and_reads(const std::string& label) {
        SCOPED_TRACE("Kept vs Zero-budget parity after: " + label + " (k=" + std::to_string(frame_k) + ")");
        const std::string kept_desc = test_reads_helper::describe_sqlite_v3_layout(kept_test_db());
        const std::string cold_desc = test_reads_helper::describe_sqlite_v3_layout(cold_db());
        ASSERT_EQ(kept_desc, cold_desc) << label;
        ASSERT_EQ(kept_desc, mem.v3.layout().describe()) << label;

        const auto subjects = mv3::subjects_of_both(mem);
        compare_two_sql_stores_public_reads(kept_store, cold_store, subjects, label);
        if (shadow_kept_tables) {
            expect_no_temp_schema_access(label);
        }
    }

    void assert_end_of_script(const std::string& label) {
        SCOPED_TRACE("End of script all-reads parity: " + label + " (k=" + std::to_string(frame_k) + ")");
        const std::string kept_desc = test_reads_helper::describe_sqlite_v3_layout(kept_test_db());
        const auto        subjects  = mv3::subjects_of_both(mem);
        const auto        parsed    = test_reads_helper::parse_layout_description(kept_desc);
        for (const std::string& r : subjects.runs) {
            kept_store.verify_stored_history_sync(subjects.owner, r);
            cold_store.verify_stored_history_sync(subjects.owner, r);
        }
        const SqliteV3Codec      kept_ro_codec(kept_db(), mv3::config_with_k(frame_k), false);
        const SqliteLayoutSource kept_ro_source(kept_db());
        test_reads_helper::compare_sqlite_and_memory_all_reads(
            mem.v3, kept_ro_codec, kept_ro_source, parsed, &subjects, label + " [kept]");
        const SqliteV3Codec      cold_ro_codec(cold_db(), config_with_budget(frame_k, 0), false);
        const SqliteLayoutSource cold_ro_source(cold_db());
        test_reads_helper::compare_sqlite_and_memory_all_reads(
            mem.v3, cold_ro_codec, cold_ro_source, parsed, &subjects, label + " [zero]");

        EXPECT_GT(SqliteStoreShadowAccess::scope_stats(kept_store).kept, 0U) << label;
        EXPECT_GT(SqliteStoreShadowAccess::scope_stats(kept_store).kept_streams, 0U) << label;
        EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(cold_store).kept, 0U) << label;
        EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(cold_store).kept_streams, 0U) << label;
        if (shadow_kept_tables) {
            expect_no_temp_schema_access(label);
        }
    }

    ProgramTransitionPublishResult publish(const std::string&                  label,
                                           const ProgramTransitionPublication& pub,
                                           mv3::Step                           step = {}) {
        const std::string   run_id        = pub.run_record.run_id();
        const std::string   kept_expected = step.expected_head ? *step.expected_head : head_of(kept_store, run_id);
        const std::string   cold_expected = step.expected_head ? *step.expected_head : head_of(cold_store, run_id);
        const std::uint64_t fence         = step.fence ? *step.fence : pub.run_record.continuation().fence;

        const auto mem_result  = mv3::step_publish(mem, label, pub, step);
        const auto kept_result = (step.expected_lease || step.next_lease)
            ? kept_store.compare_publish_execution_sync(
                  mem.owner, kept_expected, fence, pub, step.expected_lease, step.next_lease)
            : kept_store.compare_publish_sync(mem.owner, kept_expected, fence, pub);
        const auto cold_result = (step.expected_lease || step.next_lease)
            ? cold_store.compare_publish_execution_sync(
                  mem.owner, cold_expected, fence, pub, step.expected_lease, step.next_lease)
            : cold_store.compare_publish_sync(mem.owner, cold_expected, fence, pub);
        EXPECT_EQ(kept_result, mem_result) << label;
        EXPECT_EQ(cold_result, mem_result) << label;
        if (check_seeded_content && kept_result == ProgramTransitionPublishResult::Published) {
            expect_seeded_content_is_the_cold_content(label, pub);
        }
        assert_parity_and_reads(label);
        return kept_result;
    }

    // After a publication the kept store committed: the content its write kept beside the run's frame equals the one a
    // store that reads the same file cold builds from the stored bytes, and keys the stored ref row; the next head read
    // of the kept store is answered by it. A publication that ends the run or whose record carries what its bytes do not
    // keeps none.
    void expect_seeded_content_is_the_cold_content(const std::string& label, const ProgramTransitionPublication& pub) {
        SCOPED_TRACE("seeded content after: " + label);
        const std::string        run_id = pub.run_record.run_id();
        const SqliteLayoutSource layout(kept_test_db(), 1);
        const auto               owner_ord = layout.find_owner(mem.owner);
        ASSERT_TRUE(owner_ord.has_value());
        const auto run_ord = layout.find_run(*owner_ord, run_id);
        ASSERT_TRUE(run_ord.has_value());
        const auto entry_of = [&](const SQLiteProgramTransitionStore& store) -> std::optional<mv3::KeptStream> {
            for (const mv3::KeptStream& entry : SqliteStoreShadowAccess::kept_streams(store)) {
                if (entry.stream.kind == rv3::StreamKind::Run && entry.stream.subject == *run_ord) return entry;
            }
            return std::nullopt;
        };
        const auto seeded = entry_of(kept_store);
        const bool keeps_none = tr::is_final(pub.run_record.continuation().state) ||
                                pub.run_record.terminal_result().has_value() || pub.run_record.has_runtime_overlay();
        if (keeps_none) {
            EXPECT_TRUE(!seeded || seeded->head_content == nullptr);
            return;
        }
        ASSERT_TRUE(seeded.has_value());
        ASSERT_NE(seeded->head_content, nullptr);
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            kept_path, [k = frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(k); });
        const SQLiteProgramTransitionStore fresh(kept_path, default_v3_options());
        ASSERT_TRUE(fresh.latest_sync(mem.owner, run_id).has_value());
        const auto cold = entry_of(fresh);
        ASSERT_TRUE(cold.has_value());
        ASSERT_NE(cold->head_content, nullptr);
        const mv3::RunHeadContent& a = *seeded->head_content;
        const mv3::RunHeadContent& b = *cold->head_content;
        EXPECT_EQ(a.run_record.id(), b.run_record.id());
        EXPECT_EQ(a.run_record.serialize_canonical(), b.run_record.serialize_canonical());
        EXPECT_FALSE(a.run_record.has_runtime_overlay());
        EXPECT_EQ(a.journal_record.serialize_canonical(), b.journal_record.serialize_canonical());
        EXPECT_EQ(a.lease.has_value(), b.lease.has_value());
        if (a.lease && b.lease) EXPECT_EQ(a.lease->serialize_canonical(), b.lease->serialize_canonical());
        EXPECT_EQ(a.last_command.has_value(), b.last_command.has_value());
        if (a.last_command && b.last_command) {
            EXPECT_EQ(a.last_command->serialize_canonical(), b.last_command->serialize_canonical());
        }
        EXPECT_EQ(a.holds_publication, b.holds_publication);
        EXPECT_EQ(a.migration_plan.has_value(), b.migration_plan.has_value());
        if (a.migration_plan && b.migration_plan) {
            EXPECT_EQ(a.migration_plan->serialize_canonical(), b.migration_plan->serialize_canonical());
        }
        EXPECT_EQ(a.text_bytes, b.text_bytes);
        EXPECT_EQ(seeded->content_ref, cold->content_ref);
        const auto before = SqliteStoreShadowAccess::scope_stats(kept_store);
        EXPECT_EQ(head_of(kept_store, run_id), pub.journal_record.id);
        EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(kept_store).content_hits - before.content_hits, 1U);
    }

    ProgramTransitionPublishResult takeover(const std::string& label,
                                            const std::string& run_id,
                                            mv3::TakeoverStep  step = {}) {
        const std::string   kept_expected = step.expected_head ? *step.expected_head : head_of(kept_store, run_id);
        const std::string   cold_expected = step.expected_head ? *step.expected_head : head_of(cold_store, run_id);
        const auto          current       = kept_store.load_sync(mem.owner, run_id);
        const std::uint64_t fence         = step.fence ? *step.fence
                                                       : (current ? current->continuation().fence : 1);

        const auto mem_result  = mv3::step_takeover(mem, label, run_id, step);
        const auto kept_result = step.expected_lease
            ? kept_store.compare_publish_takeover_execution_sync(
                  mem.owner, run_id, kept_expected, fence, *step.expected_lease)
            : kept_store.compare_publish_takeover_sync(mem.owner, run_id, kept_expected, fence);
        const auto cold_result = step.expected_lease
            ? cold_store.compare_publish_takeover_execution_sync(
                  mem.owner, run_id, cold_expected, fence, *step.expected_lease)
            : cold_store.compare_publish_takeover_sync(mem.owner, run_id, cold_expected, fence);
        EXPECT_EQ(kept_result, mem_result) << label;
        EXPECT_EQ(cold_result, mem_result) << label;
        assert_parity_and_reads(label);
        return kept_result;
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
        const ProgramChildRelationOutcome kept_out = op == mv3::RelationOp::Insert
            ? kept_store.insert_child_relation_sync(mem.owner, parent, fence, child)
            : kept_store.update_child_relation_sync(mem.owner, parent, fence, expected_row_version, child);
        const ProgramChildRelationOutcome cold_out = op == mv3::RelationOp::Insert
            ? cold_store.insert_child_relation_sync(mem.owner, parent, fence, child)
            : cold_store.update_child_relation_sync(mem.owner, parent, fence, expected_row_version, child);
        EXPECT_EQ(kept_out.status, expect_status) << label;
        EXPECT_EQ(kept_out.refusal, expect_refusal) << label;
        EXPECT_EQ(cold_out.status, expect_status) << label;
        EXPECT_EQ(cold_out.refusal, expect_refusal) << label;
        assert_parity_and_reads(label);
    }
};

ProgramContextPublication make_context_pub(const std::string&           run_id,
                                           std::uint64_t                sequence,
                                           std::optional<std::string>   predecessor_id = std::nullopt) {
    neograph::ContextArtifactData ad;
    ad.kind          = neograph::ContextArtifactKind::RequiredSkill;
    ad.producer_id   = "skill-loader";
    ad.source_digest = mv3::digest('1');
    ad.media_type    = "text/markdown";
    ad.placement     = neograph::ContextPlacement::BeforeHistory;
    ad.priority      = 100;
    ad.required      = true;
    ad.content       = neograph::json{{"skill", "notes"}, {"text", "check"}, {"seq", sequence}};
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

neograph::HookOutboxEntry make_pending_hook(std::string_view run_id) {
    const auto runtime = neograph::RuntimeEvent::create(
        {{}, 1, neograph::HookPhase::BeforeTerminalPublication, "program_terminal", std::string(kOwner),
         std::string(run_id), neograph::json::object()});
    const auto invocation = neograph::HookInvocation::create(
        {{}, mv3::digest('d'), runtime.id(), "audit", neograph::HookPhase::BeforeTerminalPublication,
         neograph::HookDelivery::BlockingMandatory, neograph::HookFailureMode::FailClosed,
         neograph::HookIdempotency::NonIdempotent, neograph::ToolEffectClass::ExternalWrite, {}, {},
         neograph::json::object()});
    return neograph::HookOutboxEntry::create(
        {invocation, runtime, neograph::HookExecutionState::Pending, 0, 2,
         std::chrono::system_clock::time_point(std::chrono::milliseconds(1000000))});
}

neograph::HookOutboxEntry advance_hook_dispatched(const neograph::HookOutboxEntry& prev) {
    auto data             = prev.data();
    data.state            = neograph::HookExecutionState::Dispatched;
    data.attempt_count    = prev.data().attempt_count + 1;
    data.fencing_token    = prev.data().fencing_token + 1;
    data.lease_expires_at = data.deadline;
    return neograph::HookOutboxEntry::create(std::move(data));
}

neograph::HookOutboxEntry advance_hook_succeeded(const neograph::HookOutboxEntry& dispatched) {
    auto data             = dispatched.data();
    data.state            = neograph::HookExecutionState::Succeeded;
    data.attempt_count    = 1;
    data.fencing_token    = 1;
    data.lease_expires_at = {};
    data.receipt          = neograph::HookExecutionReceipt::create(
        {data.invocation.id(), 1, neograph::HookExecutionState::Succeeded, {"effect", true, true, {}}, {}});
    return neograph::HookOutboxEntry::create(std::move(data));
}

int abort_commit_once_hook(void* arg) noexcept {
    auto* armed = static_cast<bool*>(arg);
    if (armed != nullptr && *armed) {
        *armed = false;
        return 1;
    }
    return 0;
}

TEST(SqliteV3KeptSteadyWrites, AfterFirstWriteIncrementsCheckNothingAndFetchZeroFrameSegments) {
    for (const std::uint64_t frame_k : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{8}}) {
        for (const bool with_lineage : {false, true}) {
            SCOPED_TRACE("frame_k=" + std::to_string(frame_k) + " with_lineage=" + (with_lineage ? "true" : "false"));
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-kept-writes-");
            const fs::path                                     db_path = dir.path() / "store.db";
            const ShadowHookGuard                              hook_guard(db_path.string());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
            SQLiteProgramTransitionStore store(db_path.string(), default_v3_options());

            const std::string run_id = "run-steady-write";
            auto              last   = mv3::first_pub(run_id, mv3::solo_budget(), 10);
            if (with_lineage) {
                mv3::attach_initial_lineage(last);
            }
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, last), ProgramTransitionPublishResult::Published);

            std::uint64_t event_seq = 2;
            std::uint64_t cmd_seq   = 1;
            const auto    next_step = [&](bool add_command) {
                auto pub = mv3::with_run_data(mv3::next_pub(last, static_cast<std::int64_t>(10 * event_seq)),
                                              [&](ProgramRunRecordData& data) { data.event_sequence = event_seq; });
                pub.events = {mv3::make_event(run_id, event_seq, ProgramEventKind::Started,
                                              ProgramStartedEvent{mv3::solo_budget()},
                                              static_cast<std::int64_t>(10 * event_seq))};
                if (add_command) {
                    pub.commands = {cmd_seq == 1 ? mv3::command_for(run_id, 1) : mv3::await_for(cmd_seq)};
                    ++cmd_seq;
                }
                if (with_lineage) {
                    mv3::attach_same_generation_lineage(pub, *last.run_lineage);
                }
                ++event_seq;
                return pub;
            };

            const auto check_steady_publish = [&](const std::string& label, ProgramTransitionPublication pub,
                                                  std::uint64_t fence) {
                SCOPED_TRACE(label);
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                ASSERT_EQ(store.compare_publish_sync(kOwner, last.journal_record.id, fence, pub),
                          ProgramTransitionPublishResult::Published);
                const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
                const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
                EXPECT_EQ(delta.checks, 0U);
                EXPECT_EQ(fetch.frame_segments, 0U);
                EXPECT_GT(delta.kept, 0U);
                last = std::move(pub);
            };

            check_steady_publish("event-only increment after start", next_step(false), 1);
            check_steady_publish("first command increment", next_step(true), 1);
            check_steady_publish("consecutive command increment", next_step(true), 1);
            for (std::uint64_t gap = 0; gap < frame_k + 2; ++gap) {
                check_steady_publish("event-only gap increment " + std::to_string(gap), next_step(false), 1);
            }
            check_steady_publish("command increment after event-only gap", next_step(true), 1);
            check_steady_publish("second consecutive command increment", next_step(true), 1);
            check_steady_publish("trailing event-only increment", next_step(false), 1);

            {
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                ASSERT_EQ(store.compare_publish_takeover_sync(kOwner, run_id, last.journal_record.id, 1),
                          ProgramTransitionPublishResult::Published);
                const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
                const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
                EXPECT_EQ(delta.checks, 0U);
                EXPECT_EQ(fetch.frame_segments, 0U);
                EXPECT_GT(delta.kept, 0U);
            }

            {
                EXPECT_FALSE(store.own_head_hint(kOwner, run_id).has_value());
                const auto                   taken_run = store.load_sync(kOwner, run_id);
                const auto                   taken_j   = store.latest_sync(kOwner, run_id);
                ASSERT_TRUE(taken_run.has_value());
                ASSERT_TRUE(taken_j.has_value());
                std::optional<ProgramRunLineage> taken_lin;
                if (with_lineage) {
                    taken_lin = store.load_lineage_sync(kOwner, last.run_lineage->lineage_id());
                    ASSERT_TRUE(taken_lin.has_value());
                }
                last = ProgramTransitionPublication{*taken_run, *taken_j, {}, {}};
                last.run_lineage = std::move(taken_lin);
                auto reestablish = next_step(true);
                ASSERT_EQ(store.compare_publish_sync(kOwner, last.journal_record.id, 2, reestablish),
                          ProgramTransitionPublishResult::Published);
                ASSERT_TRUE(store.own_head_hint(kOwner, run_id).has_value());
                last = std::move(reestablish);
                check_steady_publish("post-takeover steady event-only increment", next_step(false), 2);
                check_steady_publish("post-takeover steady command increment", next_step(true), 2);
            }

            const std::string rel_parent = "run-steady-rel-parent";
            RunBudget         rel_budget = mv3::parent_budget();
            rel_budget.max_total_children = 32;
            auto              rel_start  = mv3::first_pub(rel_parent, rel_budget, 10);
            if (with_lineage) {
                mv3::attach_initial_lineage(rel_start);
            }
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, rel_start), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(
                store.insert_child_relation_sync(
                    kOwner, rel_parent, 1,
                    mv3::child_record("child-first", mv3::leaf_grant(), rel_parent, 1, ProgramChildState::Publishing))
                    .status,
                ProgramChildRelationStatus::Applied);

            for (std::uint64_t idx = 0; idx < frame_k + 3; ++idx) {
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                const std::string child_id = "child-seq-" + std::to_string(idx);
                ASSERT_EQ(store.insert_child_relation_sync(
                              kOwner, rel_parent, 1,
                              mv3::child_record(child_id, mv3::leaf_grant(), rel_parent, 1,
                                                ProgramChildState::Publishing))
                              .status,
                          ProgramChildRelationStatus::Applied);
                const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
                const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
                EXPECT_EQ(delta.checks, 0U);
                EXPECT_EQ(fetch.frame_segments, 0U);
                EXPECT_GT(delta.kept, 0U);
            }

            const std::string head_child = "child-seq-" + std::to_string(frame_k + 2);
            {
                auto upd_dispatched  = mv3::child_record(head_child, mv3::leaf_grant(), rel_parent, 1,
                                                         ProgramChildState::Publishing);
                upd_dispatched.state = ProgramChildState::Dispatched;
                const auto before    = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                ASSERT_EQ(store.update_child_relation_sync(kOwner, rel_parent, 1, std::nullopt, upd_dispatched).status,
                          ProgramChildRelationStatus::Applied);
                const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
                const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
                EXPECT_EQ(delta.checks, 0U);
                EXPECT_EQ(fetch.frame_segments, 0U);
                EXPECT_GT(delta.kept, 0U);
            }

            {
                auto upd_cancelled            = mv3::child_record(head_child, mv3::leaf_grant(), rel_parent, 1,
                                                                  ProgramChildState::Publishing);
                upd_cancelled.state           = ProgramChildState::Cancelled;
                upd_cancelled.terminal_result = record_v3_cases::relation_child_result(
                    head_child, ProgramTerminalStatus::Cancelled);
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                ASSERT_EQ(store.update_child_relation_sync(kOwner, rel_parent, 1, std::nullopt, upd_cancelled).status,
                          ProgramChildRelationStatus::Applied);
                const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
                const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
                EXPECT_EQ(delta.checks, 0U);
                EXPECT_EQ(fetch.frame_segments, 0U);
                EXPECT_GT(delta.kept, 0U);
            }
        }
    }
}

// The differential scripts: each step through a store with kept frames, a store with a budget of 0 and the in-memory
// store, with the layouts and every read compared after each step. `shadow_kept_tables` runs the kept store's connection
// with an empty temporary table of every layout table's name (see KeptVsZeroPair).
void run_differential_scripts(bool shadow_kept_tables, bool cold_without_statement_cache = false,
                              bool check_seeded_content = false) {
    for (const std::uint64_t frame_k : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{8}}) {
        SCOPED_TRACE("frame_k=" + std::to_string(frame_k));
        mv3::ScopedSimulatedClock clock;

        // 1. Run without lineage: retries, conflicts, effects, takeovers, and stale writes.
        {
            KeptVsZeroPair pair(frame_k, shadow_kept_tables, cold_without_statement_cache);
            pair.check_seeded_content = check_seeded_content;
            const auto start = mv3::first_pub("run-a", mv3::solo_budget(), 10);
            pair.publish("1.1 first publication", start);
            pair.publish("1.2 exact retry first publication", start, [] {
                mv3::Step s = mv3::expecting(mv3::kAlready);
                s.expected_head = std::string();
                return s;
            }());
            mv3::Step wrong = mv3::expecting(mv3::kConflict);
            wrong.expected_head = mv3::digest('9');
            const auto second   = mv3::next_pub(start, 20);
            pair.publish("1.3 wrong head", second, wrong);

            mv3::Step wrong_fence = mv3::expecting(mv3::kConflict);
            wrong_fence.fence     = 2;
            pair.publish("1.4 wrong fence", second, wrong_fence);

            pair.publish("1.5 increment", second);
            pair.publish("1.6 exact retry increment", second, mv3::retry_of(start, mv3::kAlready));

            const auto interrupted = mv3::interrupted_effect_pub(second);
            pair.publish("1.7 interrupted effect", interrupted);
            pair.takeover("1.8 takeover interrupted", "run-a");
            pair.publish("1.9 stale retry after takeover", interrupted, mv3::retry_of(second, mv3::kStale));
            pair.assert_end_of_script("1. run without lineage");
        }

        // 2. Commands, context epochs, hook outbox transitions, takeover, and post-takeover increments.
        {
            KeptVsZeroPair pair(frame_k, shadow_kept_tables, cold_without_statement_cache);
            pair.check_seeded_content = check_seeded_content;
            const auto cmd_start = mv3::first_pub("run-ctx", mv3::solo_budget(), 10);
            pair.publish("2.1 ctx run start", cmd_start);
            auto ctx1                = mv3::next_pub(cmd_start, 20);
            ctx1.commands            = {mv3::command_for("run-ctx", 1)};
            ctx1.context_publication = make_context_pub("run-ctx", 1);
            const auto hook_a        = make_pending_hook("run-ctx");
            ctx1.hook_outbox_entries = {hook_a};
            pair.publish("2.2 command + context 1 + hook pending", ctx1);

            auto ctx2                = mv3::keep_pub(ctx1, 30, 2);
            ctx2.context_publication = make_context_pub("run-ctx", 2, ctx1.context_publication->epoch.id());
            const auto hook_b        = advance_hook_dispatched(hook_a);
            ctx2.hook_outbox_entries = {hook_b};
            pair.publish("2.3 command + context 2 + hook dispatched", ctx2);

            auto ctx3                = mv3::keep_pub(ctx2, 40, 3);
            ctx3.hook_outbox_entries = {advance_hook_succeeded(hook_b)};
            pair.publish("2.4 command + hook succeeded", ctx3);

            pair.takeover("2.5 takeover after commands/hooks/context", "run-ctx");
            const ProgramTransitionPublication taken{
                *pair.kept_store.load_sync(kOwner, "run-ctx"),
                *pair.kept_store.latest_sync(kOwner, "run-ctx"), {}, {}};
            pair.publish("2.6 post-takeover increment", mv3::keep_pub(taken, 70, 4));
            pair.assert_end_of_script("2. commands and hooks");
        }

        // 3. Lineage lifecycle and stale writer matrix.
        {
            KeptVsZeroPair pair(frame_k, shadow_kept_tables, cold_without_statement_cache);
            pair.check_seeded_content = check_seeded_content;
            auto lin_pub1 = mv3::first_pub("lin-run", mv3::solo_budget(), 10);
            mv3::attach_initial_lineage(lin_pub1);
            pair.publish("3.1 initial lineage + generation", lin_pub1);
            pair.publish("3.2 exact retry initial lineage", lin_pub1, [] {
                mv3::Step s = mv3::expecting(mv3::kAlready);
                s.expected_head = std::string();
                return s;
            }());
            auto lin_pub2 = mv3::next_pub(lin_pub1, 20);
            mv3::attach_same_generation_lineage(lin_pub2, *lin_pub1.run_lineage);
            pair.publish("3.3 same-gen lineage increment", lin_pub2);
            pair.takeover("3.4 takeover advancing run + lineage", "lin-run");
            const ProgramTransitionPublication taken{
                *pair.kept_store.load_sync(kOwner, "lin-run"),
                *pair.kept_store.latest_sync(kOwner, "lin-run"), {}, {}};
            auto lin_pub3 = mv3::next_pub(taken, 60);
            mv3::attach_same_generation_lineage(
                lin_pub3, *pair.kept_store.load_lineage_sync(kOwner, lin_pub1.run_lineage->lineage_id()));
            pair.publish("3.5 post-takeover lineage increment", lin_pub3);

            mv3::TakeoverStep below = {};
            below.expected_head     = lin_pub2.journal_record.id;
            below.fence             = 1;
            below.expect            = mv3::kStale;
            pair.takeover("3.6 takeover below stored fence", "lin-run", below);
            pair.assert_end_of_script("3. lineage lifecycle");
        }

        // 4. Child relations through standalone writes and spawn/completion/close publications.
        {
            KeptVsZeroPair pair(frame_k, shadow_kept_tables, cold_without_statement_cache);
            pair.check_seeded_content = check_seeded_content;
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

            auto       c_first             = mv3::first_pub("child-c", mv3::child_grant(), 20, "par-1", 1);
            const auto c_row               = mv3::child_record("child-c", mv3::child_grant(), "par-1", 1,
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
            pair.assert_end_of_script("4. child relations");
        }

        // 5. Execution leases across restart frame boundaries: acquire, keep, replace, release, and takeover.
        {
            KeptVsZeroPair pair(frame_k, shadow_kept_tables, cold_without_statement_cache);
            pair.check_seeded_content = check_seeded_content;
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
            pair.assert_end_of_script("5. execution leases");
        }
    }
}

TEST(SqliteV3KeptEqualBytes, DifferentialScriptsMatchColdZeroBudgetStoreByteForByteAndAcrossAllReads) {
    run_differential_scripts(false);
}

// The kept store runs on the store's statement cache; the other store prepares every statement for its use and
// finalizes it with it. The bytes written and every read are the same after every step.
TEST(SqliteV3KeptEqualBytes, DifferentialScriptsMatchAStoreThatPreparesEveryStatementForItsUse) {
    run_differential_scripts(false, true);
}

// A table of a layout table's name in the connection's temporary schema is never the one a store statement reads or
// writes: the scripts give the bytes and reads of a store without it, and no table access resolves to that schema.
TEST(SqliteV3KeptSchemaNamed, ScriptsThroughAConnectionWithShadowingTemporaryTablesReadAndWriteTheMainSchemaOnly) {
    run_differential_scripts(true);
}

// The check sees a column read and a write that resolve to the temporary schema. SQLite's authorizer is not consulted for a
// table no column of which is read (EXISTS(SELECT 1 FROM t)): every hand-written statement of the store reads a column of
// each table it names, and the generator refuses that shape among the generated statements by their programs.
TEST(SqliteV3KeptSchemaNamed, TheShadowingCheckSeesAStatementThatLeavesTheSchemaToNameResolution) {
    KeptVsZeroPair pair(2, true);
    const auto prepare = [&](const char* sql) {
        sqlite3_stmt* stmt = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(pair.kept_db(), sql, -1, &stmt, nullptr), SQLITE_OK) << sql;
        sqlite3_finalize(stmt);
    };
    prepare("SELECT sequence FROM run_ref WHERE run_ordinal = 1;");
    EXPECT_EQ(pair.temp_schema_accesses.size(), 2U);
    pair.temp_schema_accesses.clear();
    prepare("UPDATE run_ref SET sequence = 1 WHERE run_ordinal = 0;");
    EXPECT_FALSE(pair.temp_schema_accesses.empty());
    pair.temp_schema_accesses.clear();
    prepare("SELECT sequence FROM main.run_ref WHERE run_ordinal = 1;");
    prepare("UPDATE main.run_ref SET sequence = 1 WHERE run_ordinal = 0;");
    EXPECT_TRUE(pair.temp_schema_accesses.empty());
}

TEST(SqliteV3KeptNonCommittedWrites, UncommittedWritesLeaveKeptTableUnchangedAndNextWriteMatchesCleanStore) {
    for (const std::uint64_t frame_k : {std::uint64_t{2}, std::uint64_t{8}}) {
        SCOPED_TRACE("frame_k=" + std::to_string(frame_k));
        const neograph::graph::test_support::UniqueTempDir victim_dir("neograph-sqlite-kept-victim-");
        const neograph::graph::test_support::UniqueTempDir clean_dir("neograph-sqlite-kept-clean-");
        const std::string                                  victim_path = victim_dir.file("store.db");
        const std::string                                  clean_path  = clean_dir.file("store.db");
        const ShadowHookGuard                              victim_guard(victim_path);
        const ShadowHookGuard                              clean_guard(clean_path);

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            victim_path, [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            clean_path, [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });

        SQLiteProgramTransitionStore victim(victim_path, default_v3_options());
        SQLiteProgramTransitionStore clean(clean_path, default_v3_options());
        sqlite3* const               victim_db = SqliteStoreShadowAccess::database_handle(victim);
        sqlite3* const               clean_db  = SqliteStoreShadowAccess::database_handle(clean);

        auto lin_s1 = mv3::first_pub("run-lin", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(lin_s1);
        auto lin_s2 = mv3::with_run_data(mv3::next_pub(lin_s1, 20),
                                         [](ProgramRunRecordData& d) { d.event_sequence = 2; });
        lin_s2.events   = {mv3::make_event("run-lin", 2, ProgramEventKind::Started,
                                           ProgramStartedEvent{mv3::solo_budget()}, 20)};
        lin_s2.commands = {mv3::command_for("run-lin", 1)};
        mv3::attach_same_generation_lineage(lin_s2, *lin_s1.run_lineage);

        const auto par_s1 = mv3::first_pub("par-rel", mv3::parent_budget(), 10);
        const auto rel_c1 = mv3::child_record("rel-child-1", mv3::leaf_grant(), "par-rel", 1,
                                              ProgramChildState::Publishing);
        auto       rel_c1_dispatched = rel_c1;
        rel_c1_dispatched.state      = ProgramChildState::Dispatched;

        for (SQLiteProgramTransitionStore* s : {&victim, &clean}) {
            ASSERT_EQ(s->compare_publish_sync(kOwner, {}, 1, lin_s1), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(s->compare_publish_sync(kOwner, lin_s1.journal_record.id, 1, lin_s2),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(s->compare_publish_sync(kOwner, {}, 1, par_s1), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(s->insert_child_relation_sync(kOwner, "par-rel", 1, rel_c1).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(s->update_child_relation_sync(kOwner, "par-rel", 1, std::nullopt, rel_c1_dispatched).status,
                      ProgramChildRelationStatus::Applied);
        }

        const std::vector<mv3::KeptStream> kept_before = SqliteStoreShadowAccess::kept_streams(victim);
        ASSERT_FALSE(kept_before.empty());
        expect_same_kept_table(kept_before, SqliteStoreShadowAccess::kept_streams(clean), "initial state");
        ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(victim_db),
                  test_reads_helper::describe_sqlite_v3_layout(clean_db));

        // Candidate publications and relation update used to probe every failure point.
        auto candidate_lin = mv3::interrupted_effect_pub(lin_s2, 30);
        mv3::attach_same_generation_lineage(candidate_lin, *lin_s2.run_lineage);

        auto candidate_spawn = mv3::first_pub("child-spawn", mv3::child_grant(), 25, "par-rel", 1);
        candidate_spawn.child_relations        = ProgramChildRelationPart{};
        candidate_spawn.child_relations->spawn = ProgramChildRelationSpawn{
            "par-rel", 1, mv3::child_record("child-spawn", mv3::child_grant(), "par-rel", 1, ProgramChildState::Dispatched)};

        auto candidate_rel = mv3::child_record("rel-child-2", mv3::leaf_grant(), "par-rel", 1,
                                               ProgramChildState::Publishing);

        // 1. Validator refusals (conflict head, wrong fence, relation missing) leave kept_streams unchanged.
        EXPECT_EQ(victim.compare_publish_sync(kOwner, "wrong-head", 1, candidate_lin),
                  ProgramTransitionPublishResult::Conflict);
        expect_same_kept_table(kept_before, SqliteStoreShadowAccess::kept_streams(victim), "validator conflict");

        EXPECT_EQ(victim.compare_publish_sync(kOwner, lin_s2.journal_record.id, 99, candidate_lin),
                  ProgramTransitionPublishResult::Conflict);
        expect_same_kept_table(kept_before, SqliteStoreShadowAccess::kept_streams(victim), "validator fence conflict");

        EXPECT_EQ(victim.update_child_relation_sync(
                      kOwner, "par-rel", 1, std::nullopt,
                      mv3::child_record("absent", mv3::leaf_grant(), "par-rel", 1, ProgramChildState::Dispatched))
                      .status,
                  ProgramChildRelationStatus::Refused);
        expect_same_kept_table(kept_before, SqliteStoreShadowAccess::kept_streams(victim), "relation missing");

        // 2. Plan / stage refusal inside SQLite write path leaves kept_streams unchanged.
        SqliteStoreShadowAccess::set_next_write_plan_hook(victim, [](mv3::WritePlan& plan) {
            ASSERT_FALSE(plan.segments.empty());
            ASSERT_FALSE(plan.run_moves.empty());
            plan.segments[0].key.sequence   += 2;
            plan.run_moves[0].next.sequence += 2;
        });
        EXPECT_THROW((void)victim.compare_publish_sync(kOwner, lin_s2.journal_record.id, 1, candidate_lin),
                     SqliteStageRefused);
        expect_same_kept_table(kept_before, SqliteStoreShadowAccess::kept_streams(victim), "stage plan refused");

        // Also verify codec-level WriteRefused when expected journal head mismatches on a populated kept table.
        {
            test_reads_helper::SqliteReadsDb direct_db;
            SqliteV3Codec                    direct_codec(direct_db.db, mv3::config_with_k(frame_k), true);
            const auto                       vouched_init = rv3::vouch_publication(lin_s1);
            const transition::TransitionRequest init_req{
                kOwner, {}, 1, lin_s1, vouched_init.text(), nullptr,
                nullptr, nullptr, nullptr, true, &vouched_init};
            transition::TransitionPlan init_plan;
            const mv3::PublicationWrite init_write{init_req, init_plan, std::nullopt, std::nullopt};
            {
                const SqliteLayoutSource direct_src(direct_db.db, 1);
                SqliteStage              stage(direct_db.db, 1);
                const mv3::WritePlan     plan =
                    mv3::with_v3_read_scope(direct_src, [&](mv3::V3ScopedLayout scoped_layout) { return mv3::plan_v3_publication(stage, scoped_layout, direct_codec.write_env(), init_write); });
                mv3::apply_v3_write_plan(stage, plan);
                ASSERT_TRUE(commit_sqlite_stage(direct_db.db, stage).ok());
            }
            const auto                       before_direct = direct_codec.kept_streams();
            ASSERT_FALSE(before_direct.empty());
            const SqliteLayoutSource         direct_src(direct_db.db, 1);
            SqliteStage                      bad_stage(direct_db.db, 1);
            const auto                       vouched         = rv3::vouch_publication(candidate_lin);
            const std::string                bad_expected_id = mv3::digest('9');
            const transition::TransitionRequest bad_req{
                kOwner, bad_expected_id, 1, candidate_lin, vouched.text(), nullptr,
                nullptr, nullptr, nullptr, true, &vouched};
            transition::TransitionPlan dummy_plan;
            const mv3::PublicationWrite bad_write{bad_req, dummy_plan, std::nullopt, std::nullopt};
            EXPECT_THROW(
                (void)mv3::with_v3_read_scope(direct_src, [&](mv3::V3ScopedLayout scoped_layout) { return mv3::plan_v3_publication(bad_stage, scoped_layout, direct_codec.write_env(), bad_write); }),
                mv3::WriteRefused);
            expect_same_kept_table(before_direct, direct_codec.kept_streams(), "codec WriteRefused");
        }

        // 3. Zero-row compare-and-swap leaves kept_streams unchanged.
        SqliteStoreShadowAccess::force_next_cas_zero_rows(victim, true);
        EXPECT_THROW((void)victim.compare_publish_sync(kOwner, lin_s2.journal_record.id, 1, candidate_lin),
                     SqliteStageRefused);
        SqliteStoreShadowAccess::force_next_cas_zero_rows(victim, false);
        expect_same_kept_table(kept_before, SqliteStoreShadowAccess::kept_streams(victim), "zero-row CAS");

        // 4. Thrown fault at every step of encoding, segment write, index write, ref move, and before commit.
        for (const ProgramTransitionFaultPoint pt : {
                 ProgramTransitionFaultPoint::AfterValidate,
                 ProgramTransitionFaultPoint::AfterEncode,
                 ProgramTransitionFaultPoint::AfterRunSegment,
                 ProgramTransitionFaultPoint::AfterLineageSegment,
                 ProgramTransitionFaultPoint::AfterIndexRows,
                 ProgramTransitionFaultPoint::AfterRunRefMove,
                 ProgramTransitionFaultPoint::AfterLineageRefMove,
                 ProgramTransitionFaultPoint::BeforeCommit,
             }) {
            SqliteStoreShadowAccess::arm_v3_fault(victim, pt);
            EXPECT_THROW((void)victim.compare_publish_sync(kOwner, lin_s2.journal_record.id, 1, candidate_lin),
                         ProgramTransitionInjectedFault);
            EXPECT_FALSE(SqliteStoreShadowAccess::has_armed_v3_fault(victim));
            SqliteStoreShadowAccess::clear_v3_faults(victim);
            expect_same_kept_table(kept_before, SqliteStoreShadowAccess::kept_streams(victim),
                                   "fault on lin pub point " + std::to_string(static_cast<unsigned>(pt)));
        }

        for (const ProgramTransitionFaultPoint pt : {
                 ProgramTransitionFaultPoint::AfterRelationSegment,
                 ProgramTransitionFaultPoint::AfterRelationRefMove,
             }) {
            SqliteStoreShadowAccess::arm_v3_fault(victim, pt);
            EXPECT_THROW((void)victim.compare_publish_sync(kOwner, {}, 1, candidate_spawn),
                         ProgramTransitionInjectedFault);
            EXPECT_FALSE(SqliteStoreShadowAccess::has_armed_v3_fault(victim));
            SqliteStoreShadowAccess::clear_v3_faults(victim);
            expect_same_kept_table(kept_before, SqliteStoreShadowAccess::kept_streams(victim),
                                   "fault on spawn pub point " + std::to_string(static_cast<unsigned>(pt)));
        }

        for (const ProgramTransitionFaultPoint pt : {
                 ProgramTransitionFaultPoint::AfterValidate,
                 ProgramTransitionFaultPoint::AfterEncode,
                 ProgramTransitionFaultPoint::AfterRelationSegment,
                 ProgramTransitionFaultPoint::AfterIndexRows,
                 ProgramTransitionFaultPoint::AfterRelationRefMove,
                 ProgramTransitionFaultPoint::BeforeCommit,
             }) {
            SqliteStoreShadowAccess::arm_v3_fault(victim, pt);
            EXPECT_THROW((void)victim.insert_child_relation_sync(kOwner, "par-rel", 1, candidate_rel),
                         ProgramTransitionInjectedFault);
            EXPECT_FALSE(SqliteStoreShadowAccess::has_armed_v3_fault(victim));
            SqliteStoreShadowAccess::clear_v3_faults(victim);
            expect_same_kept_table(kept_before, SqliteStoreShadowAccess::kept_streams(victim),
                                   "fault on relation point " + std::to_string(static_cast<unsigned>(pt)));
        }

        // 5. Failed COMMIT statement leaves kept_streams unchanged.
        {
            bool armed_abort = true;
            sqlite3_commit_hook(victim_db, &abort_commit_once_hook, &armed_abort);
            EXPECT_ANY_THROW((void)victim.compare_publish_sync(kOwner, lin_s2.journal_record.id, 1, candidate_lin));
            sqlite3_commit_hook(victim_db, nullptr, nullptr);
            EXPECT_FALSE(armed_abort);
            expect_same_kept_table(kept_before, SqliteStoreShadowAccess::kept_streams(victim), "failed COMMIT");
        }

        // 6. Subsequent writes produce the exact same bytes and kept_streams as the clean store.
        auto next_good = mv3::with_run_data(mv3::next_pub(lin_s2, 40),
                                            [](ProgramRunRecordData& d) { d.event_sequence = 3; });
        next_good.events   = {mv3::make_event("run-lin", 3, ProgramEventKind::Started,
                                              ProgramStartedEvent{mv3::solo_budget()}, 40)};
        next_good.commands = {mv3::await_for(2)};
        mv3::attach_same_generation_lineage(next_good, *lin_s2.run_lineage);

        ASSERT_EQ(victim.compare_publish_sync(kOwner, lin_s2.journal_record.id, 1, next_good),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(clean.compare_publish_sync(kOwner, lin_s2.journal_record.id, 1, next_good),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(victim_db),
                  test_reads_helper::describe_sqlite_v3_layout(clean_db));
        expect_same_kept_table(SqliteStoreShadowAccess::kept_streams(clean),
                               SqliteStoreShadowAccess::kept_streams(victim), "after next good publish");

        ASSERT_EQ(victim.compare_publish_takeover_sync(kOwner, "run-lin", next_good.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(clean.compare_publish_takeover_sync(kOwner, "run-lin", next_good.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(victim_db),
                  test_reads_helper::describe_sqlite_v3_layout(clean_db));
        expect_same_kept_table(SqliteStoreShadowAccess::kept_streams(clean),
                               SqliteStoreShadowAccess::kept_streams(victim), "after next takeover");

        ASSERT_EQ(victim.insert_child_relation_sync(kOwner, "par-rel", 1, candidate_rel).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(clean.insert_child_relation_sync(kOwner, "par-rel", 1, candidate_rel).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(victim_db),
                  test_reads_helper::describe_sqlite_v3_layout(clean_db));
        expect_same_kept_table(SqliteStoreShadowAccess::kept_streams(clean),
                               SqliteStoreShadowAccess::kept_streams(victim), "after next relation insert");

        ASSERT_EQ(victim.compare_publish_sync(kOwner, {}, 1, candidate_spawn),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(clean.compare_publish_sync(kOwner, {}, 1, candidate_spawn),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(victim_db),
                  test_reads_helper::describe_sqlite_v3_layout(clean_db));
        expect_same_kept_table(SqliteStoreShadowAccess::kept_streams(clean),
                               SqliteStoreShadowAccess::kept_streams(victim), "after next child spawn");
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Steady head reads, two-connection alternation, and kept-frame byte budget
// ---------------------------------------------------------------------------------------------------------------------

TEST(SqliteV3KeptSteadyHeadReads, HeadReadsBetweenWritesAndAfterColdOpenUseAndPopulateKeptFrames) {
    for (const std::uint64_t frame_k : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{8}}) {
        for (const bool with_lineage : {false, true}) {
            SCOPED_TRACE("frame_k=" + std::to_string(frame_k) + " with_lineage=" + (with_lineage ? "true" : "false"));
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-kept-head-reads-");
            const fs::path                                     db_path = dir.path() / "store.db";
            const ShadowHookGuard                              hook_guard(db_path.string());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
            SQLiteProgramTransitionStore store(db_path.string(), default_v3_options());

            const auto expect_kept_head_read = [&](const std::string& label, auto&& read_fn) {
                SCOPED_TRACE(label);
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                read_fn();
                const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
                const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
                EXPECT_EQ(delta.checks, 0U);
                EXPECT_EQ(delta.cold, 0U);
                EXPECT_GE(delta.kept, 1U);
                EXPECT_EQ(fetch.frame_segments, 0U);
            };

            const std::string run_id = "run-head-steady";
            auto              last   = mv3::first_pub(run_id, mv3::solo_budget(), 10);
            if (with_lineage) {
                mv3::attach_initial_lineage(last);
            }
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, last), ProgramTransitionPublishResult::Published);

            const auto check_head_reads_after_publish = [&](const std::string& label,
                                                            const ProgramTransitionPublication& expected,
                                                            bool check_cmd_head) {
                expect_kept_head_read(label + " latest_sync", [&] {
                    const auto j = store.latest_sync(kOwner, run_id);
                    ASSERT_TRUE(j.has_value());
                    EXPECT_EQ(j->id, expected.journal_record.id);
                });
                expect_kept_head_read(label + " load_sync", [&] {
                    const auto r = store.load_sync(kOwner, run_id);
                    ASSERT_TRUE(r.has_value());
                    EXPECT_EQ(r->id(), expected.run_record.id());
                });
                expect_kept_head_read(label + " load_run_publication_head_sync", [&] {
                    const auto h = store.load_run_publication_head_sync(kOwner, run_id);
                    ASSERT_TRUE(h.has_value());
                    EXPECT_EQ(h->run_record.id(), expected.run_record.id());
                    EXPECT_EQ(h->journal_record.id, expected.journal_record.id);
                });
                if (check_cmd_head) {
                    expect_kept_head_read(label + " load_command_publication_head_sync", [&] {
                        const auto h = store.load_command_publication_head_sync(kOwner, run_id);
                        ASSERT_TRUE(h.has_value());
                        EXPECT_EQ(h->journal_record.id, expected.journal_record.id);
                        ASSERT_TRUE(h->latest_command.has_value());
                        EXPECT_EQ(h->latest_command->sequence(), expected.commands.back().sequence());
                    });
                }
                if (with_lineage) {
                    const std::string lineage_id = expected.run_lineage->lineage_id();
                    expect_kept_head_read(label + " load_lineage_sync", [&] {
                        const auto lin = store.load_lineage_sync(kOwner, lineage_id);
                        ASSERT_TRUE(lin.has_value());
                        EXPECT_EQ(lin->id(), expected.run_lineage->id());
                    });
                    expect_kept_head_read(label + " load_run_lineage_sync", [&] {
                        const auto lin = store.load_run_lineage_sync(kOwner, run_id);
                        ASSERT_TRUE(lin.has_value());
                        EXPECT_EQ(lin->id(), expected.run_lineage->id());
                    });
                }
            };

            check_head_reads_after_publish("start", last, false);

            std::uint64_t event_seq = 2;
            std::uint64_t cmd_seq   = 1;
            const auto    next_step = [&](bool add_command) {
                auto pub = mv3::with_run_data(mv3::next_pub(last, static_cast<std::int64_t>(10 * event_seq)),
                                              [&](ProgramRunRecordData& data) { data.event_sequence = event_seq; });
                pub.events = {mv3::make_event(run_id, event_seq, ProgramEventKind::Started,
                                              ProgramStartedEvent{mv3::solo_budget()},
                                              static_cast<std::int64_t>(10 * event_seq))};
                if (add_command) {
                    pub.commands = {cmd_seq == 1 ? mv3::command_for(run_id, 1) : mv3::await_for(cmd_seq)};
                    ++cmd_seq;
                }
                if (with_lineage) {
                    mv3::attach_same_generation_lineage(pub, *last.run_lineage);
                }
                ++event_seq;
                return pub;
            };

            const auto step_publish_and_read = [&](const std::string& label, ProgramTransitionPublication pub,
                                                   std::uint64_t fence, bool has_cmd) {
                ASSERT_EQ(store.compare_publish_sync(kOwner, last.journal_record.id, fence, pub),
                          ProgramTransitionPublishResult::Published)
                    << label;
                check_head_reads_after_publish(label, pub, has_cmd);
                last = std::move(pub);
            };

            step_publish_and_read("event-only", next_step(false), 1, false);
            step_publish_and_read("cmd-1", next_step(true), 1, true);
            step_publish_and_read("cmd-2", next_step(true), 1, true);
            for (std::uint64_t gap = 0; gap < frame_k + 2; ++gap) {
                step_publish_and_read("gap-" + std::to_string(gap), next_step(false), 1, false);
            }
            step_publish_and_read("cmd-after-gap", next_step(true), 1, true);

            // Takeover + post-takeover reads and next increment.
            ASSERT_EQ(store.compare_publish_takeover_sync(kOwner, run_id, last.journal_record.id, 1),
                      ProgramTransitionPublishResult::Published);
            {
                const auto                   taken_run = store.load_sync(kOwner, run_id);
                const auto                   taken_j   = store.latest_sync(kOwner, run_id);
                ASSERT_TRUE(taken_run.has_value());
                ASSERT_TRUE(taken_j.has_value());
                std::optional<ProgramRunLineage> taken_lin;
                if (with_lineage) {
                    taken_lin = store.load_lineage_sync(kOwner, last.run_lineage->lineage_id());
                    ASSERT_TRUE(taken_lin.has_value());
                }
                last             = ProgramTransitionPublication{*taken_run, *taken_j, {}, {}};
                last.run_lineage = std::move(taken_lin);
                check_head_reads_after_publish("after-takeover", last, false);
                step_publish_and_read("post-takeover-cmd", next_step(true), 2, true);
            }

            // Relation head reads after every relation write.
            const std::string rel_parent = "run-head-rel-parent";
            RunBudget         rel_budget = mv3::parent_budget();
            rel_budget.max_total_children = 32;
            const auto        rel_start  = mv3::first_pub(rel_parent, rel_budget, 10);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, rel_start), ProgramTransitionPublishResult::Published);
            for (std::uint64_t idx = 0; idx < frame_k + 3; ++idx) {
                const std::string child_id = "rel-child-" + std::to_string(idx);
                ASSERT_EQ(store.insert_child_relation_sync(
                              kOwner, rel_parent, 1,
                              mv3::child_record(child_id, mv3::leaf_grant(), rel_parent, 1,
                                                ProgramChildState::Publishing))
                              .status,
                          ProgramChildRelationStatus::Applied);
                expect_kept_head_read("rel-insert-" + std::to_string(idx), [&] {
                    const auto rh = store.load_child_relation_head_sync(kOwner, rel_parent);
                    ASSERT_TRUE(rh.has_value());
                    EXPECT_EQ(rh->epoch(), idx + 1);
                });
            }
            {
                auto upd  = mv3::child_record("rel-child-0", mv3::leaf_grant(), rel_parent, 1,
                                              ProgramChildState::Publishing);
                upd.state = ProgramChildState::Dispatched;
                ASSERT_EQ(store.update_child_relation_sync(kOwner, rel_parent, 1, std::nullopt, upd).status,
                          ProgramChildRelationStatus::Applied);
                expect_kept_head_read("rel-update", [&] {
                    const auto rh = store.load_child_relation_head_sync(kOwner, rel_parent);
                    ASSERT_TRUE(rh.has_value());
                    EXPECT_EQ(rh->epoch(), frame_k + 4);
                });
            }

            // Fresh store open: cold first head read populates the kept entry, next head read checks nothing.
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
            SQLiteProgramTransitionStore reopened(db_path.string(), default_v3_options());
            EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(reopened).empty());

            if (with_lineage) {
                const std::string lineage_id = last.run_lineage->lineage_id();
                const auto        before1    = SqliteStoreShadowAccess::scope_stats(reopened);
                const auto        lin1       = reopened.load_lineage_sync(kOwner, lineage_id);
                const auto        d1         = delta_of(before1, SqliteStoreShadowAccess::scope_stats(reopened));
                ASSERT_TRUE(lin1.has_value());
                EXPECT_EQ(lin1->id(), last.run_lineage->id());
                EXPECT_EQ(d1.kept, 0U);
                EXPECT_EQ(d1.cold, 1U);
                EXPECT_GT(d1.checks, 0U);
                EXPECT_EQ(SqliteStoreShadowAccess::kept_streams(reopened).size(), 1U);

                const auto before2 = SqliteStoreShadowAccess::scope_stats(reopened);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(reopened);
                const auto lin2    = reopened.load_lineage_sync(kOwner, lineage_id);
                const auto d2      = delta_of(before2, SqliteStoreShadowAccess::scope_stats(reopened));
                const auto fetch2  = SqliteStoreShadowAccess::segment_fetch_stats(reopened);
                ASSERT_TRUE(lin2.has_value());
                EXPECT_EQ(d2.checks, 0U);
                EXPECT_EQ(d2.cold, 0U);
                EXPECT_EQ(d2.kept, 1U);
                EXPECT_EQ(fetch2.frame_segments, 0U);
            }

            {
                const auto before1 = SqliteStoreShadowAccess::scope_stats(reopened);
                const auto j1      = reopened.latest_sync(kOwner, run_id);
                const auto d1      = delta_of(before1, SqliteStoreShadowAccess::scope_stats(reopened));
                ASSERT_TRUE(j1.has_value());
                EXPECT_EQ(j1->id, last.journal_record.id);
                EXPECT_EQ(d1.cold, 1U);
                EXPECT_GT(d1.checks, 0U);
                if (!with_lineage) {
                    EXPECT_EQ(d1.kept, 0U);
                }

                const auto before2 = SqliteStoreShadowAccess::scope_stats(reopened);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(reopened);
                const auto j2      = reopened.latest_sync(kOwner, run_id);
                const auto d2      = delta_of(before2, SqliteStoreShadowAccess::scope_stats(reopened));
                const auto fetch2  = SqliteStoreShadowAccess::segment_fetch_stats(reopened);
                ASSERT_TRUE(j2.has_value());
                EXPECT_EQ(j2->id, last.journal_record.id);
                EXPECT_EQ(d2.checks, 0U);
                EXPECT_EQ(d2.cold, 0U);
                EXPECT_GE(d2.kept, 1U);
                EXPECT_EQ(fetch2.frame_segments, 0U);

                const auto before3 = SqliteStoreShadowAccess::scope_stats(reopened);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(reopened);
                const auto r3      = reopened.load_sync(kOwner, run_id);
                const auto d3      = delta_of(before3, SqliteStoreShadowAccess::scope_stats(reopened));
                const auto fetch3  = SqliteStoreShadowAccess::segment_fetch_stats(reopened);
                ASSERT_TRUE(r3.has_value());
                EXPECT_EQ(r3->id(), last.run_record.id());
                EXPECT_EQ(d3.checks, 0U);
                EXPECT_EQ(d3.cold, 0U);
                EXPECT_GE(d3.kept, 1U);
                EXPECT_EQ(fetch3.frame_segments, 0U);
            }

            {
                const auto before1 = SqliteStoreShadowAccess::scope_stats(reopened);
                const auto rh1     = reopened.load_child_relation_head_sync(kOwner, rel_parent);
                const auto d1      = delta_of(before1, SqliteStoreShadowAccess::scope_stats(reopened));
                ASSERT_TRUE(rh1.has_value());
                EXPECT_EQ(rh1->epoch(), frame_k + 4);
                EXPECT_EQ(d1.kept, 0U);
                EXPECT_EQ(d1.cold, 1U);
                EXPECT_GT(d1.checks, 0U);

                const auto before2 = SqliteStoreShadowAccess::scope_stats(reopened);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(reopened);
                const auto rh2     = reopened.load_child_relation_head_sync(kOwner, rel_parent);
                const auto d2      = delta_of(before2, SqliteStoreShadowAccess::scope_stats(reopened));
                const auto fetch2  = SqliteStoreShadowAccess::segment_fetch_stats(reopened);
                ASSERT_TRUE(rh2.has_value());
                EXPECT_EQ(d2.checks, 0U);
                EXPECT_EQ(d2.cold, 0U);
                EXPECT_EQ(d2.kept, 1U);
                EXPECT_EQ(fetch2.frame_segments, 0U);
            }
        }
    }
}

TEST(SqliteV3KeptTwoConnections, AlternatingStoresNeverUseStaleKeptEntriesAndMatchSingleStoreBytes) {
    for (const std::uint64_t frame_k : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{8}}) {
        for (const bool with_lineage : {false, true}) {
            SCOPED_TRACE("frame_k=" + std::to_string(frame_k) + " with_lineage=" + (with_lineage ? "true" : "false"));
            const neograph::graph::test_support::UniqueTempDir shared_dir("neograph-sqlite-kept-two-a-");
            const neograph::graph::test_support::UniqueTempDir single_dir("neograph-sqlite-kept-two-s-");
            const std::string                                  shared_path = shared_dir.file("store.db");
            const std::string                                  single_path = single_dir.file("store.db");
            const ShadowHookGuard                              shared_guard(shared_path);
            const ShadowHookGuard                              single_guard(single_path);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                shared_path, [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
            SQLiteProgramTransitionStore store_a(shared_path, default_v3_options());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                shared_path, [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
            SQLiteProgramTransitionStore store_b(shared_path, default_v3_options());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                single_path, [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
            SQLiteProgramTransitionStore single_store(single_path, default_v3_options());

            sqlite3* const shared_db = SqliteStoreShadowAccess::database_handle(store_a);
            sqlite3* const single_db = SqliteStoreShadowAccess::database_handle(single_store);

            const std::string run_id = "run-two-conn";
            auto              last   = mv3::first_pub(run_id, mv3::solo_budget(), 10);
            if (with_lineage) {
                mv3::attach_initial_lineage(last);
            }
            ASSERT_EQ(store_a.compare_publish_sync(kOwner, {}, 1, last), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(single_store.compare_publish_sync(kOwner, {}, 1, last),
                      ProgramTransitionPublishResult::Published);
            EXPECT_FALSE(SqliteStoreShadowAccess::kept_streams(store_a).empty());
            EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(store_b).empty());
            ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(shared_db),
                      test_reads_helper::describe_sqlite_v3_layout(single_db));

            const auto make_next = [&](const ProgramTransitionPublication& prev, std::uint64_t seq) {
                auto pub = mv3::with_run_data(mv3::next_pub(prev, static_cast<std::int64_t>(10 * seq)),
                                              [&](ProgramRunRecordData& data) { data.event_sequence = seq; });
                pub.events = {mv3::make_event(run_id, seq, ProgramEventKind::Started,
                                              ProgramStartedEvent{mv3::solo_budget()},
                                              static_cast<std::int64_t>(10 * seq))};
                if (seq == 2) {
                    pub.commands = {mv3::command_for(run_id, 1)};
                }
                if (with_lineage) {
                    mv3::attach_same_generation_lineage(pub, *prev.run_lineage);
                }
                return pub;
            };

            std::string stale_a_head;
            std::string stale_b_head;
            stale_a_head = last.journal_record.id;

            const std::uint64_t total = 3 * frame_k + 3;
            for (std::uint64_t seq = 2; seq <= total; ++seq) {
                const bool                    a_turn = (seq % 2 != 0);
                SQLiteProgramTransitionStore& writer = a_turn ? store_a : store_b;
                const std::string&            stale  = a_turn ? stale_a_head : stale_b_head;
                auto                          pub    = make_next(last, seq);

                if (seq >= 3) {
                    ASSERT_FALSE(stale.empty());
                    EXPECT_EQ(writer.compare_publish_sync(kOwner, stale, 1, pub),
                              ProgramTransitionPublishResult::Conflict)
                        << "seq=" << seq;
                }

                // Reading the other connection's committed head builds cold and never uses any stale kept entry.
                if (with_lineage) {
                    const std::string lin_id = last.run_lineage->lineage_id();
                    const auto        b_lin  = SqliteStoreShadowAccess::scope_stats(writer);
                    const auto        lin    = writer.load_lineage_sync(kOwner, lin_id);
                    const auto        d_lin  = delta_of(b_lin, SqliteStoreShadowAccess::scope_stats(writer));
                    ASSERT_TRUE(lin.has_value());
                    EXPECT_EQ(lin->id(), last.run_lineage->id());
                    EXPECT_EQ(d_lin.kept, 0U) << "seq=" << seq;
                    EXPECT_EQ(d_lin.cold, 1U) << "seq=" << seq;
                    EXPECT_GT(d_lin.checks, 0U) << "seq=" << seq;
                }
                {
                    const auto b_run = SqliteStoreShadowAccess::scope_stats(writer);
                    const auto r     = writer.load_sync(kOwner, run_id);
                    const auto d_run = delta_of(b_run, SqliteStoreShadowAccess::scope_stats(writer));
                    ASSERT_TRUE(r.has_value());
                    EXPECT_EQ(r->id(), last.run_record.id());
                    EXPECT_EQ(d_run.cold, 1U) << "seq=" << seq;
                    EXPECT_GT(d_run.checks, 0U) << "seq=" << seq;
                    if (!with_lineage) {
                        EXPECT_EQ(d_run.kept, 0U) << "seq=" << seq;
                    }
                }
                {
                    const auto b_hit = SqliteStoreShadowAccess::scope_stats(writer);
                    SqliteStoreShadowAccess::reset_segment_fetch_stats(writer);
                    const auto j     = writer.latest_sync(kOwner, run_id);
                    const auto d_hit = delta_of(b_hit, SqliteStoreShadowAccess::scope_stats(writer));
                    const auto f_hit = SqliteStoreShadowAccess::segment_fetch_stats(writer);
                    ASSERT_TRUE(j.has_value());
                    EXPECT_EQ(j->id, last.journal_record.id);
                    EXPECT_EQ(d_hit.checks, 0U) << "seq=" << seq;
                    EXPECT_EQ(d_hit.cold, 0U) << "seq=" << seq;
                    EXPECT_GE(d_hit.kept, 1U) << "seq=" << seq;
                    EXPECT_EQ(f_hit.frame_segments, 0U) << "seq=" << seq;
                }

                ASSERT_EQ(writer.compare_publish_sync(kOwner, last.journal_record.id, 1, pub),
                          ProgramTransitionPublishResult::Published)
                    << "seq=" << seq;
                ASSERT_EQ(single_store.compare_publish_sync(kOwner, last.journal_record.id, 1, pub),
                          ProgramTransitionPublishResult::Published)
                    << "seq=" << seq;
                ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(shared_db),
                          test_reads_helper::describe_sqlite_v3_layout(single_db))
                    << "seq=" << seq;

                if (a_turn) {
                    stale_a_head = pub.journal_record.id;
                } else {
                    stale_b_head = pub.journal_record.id;
                }
                last = std::move(pub);
            }

            // Writing directly from a store whose kept entry is stale also builds cold and produces identical bytes.
            {
                const auto pub_a = make_next(last, total + 1);
                ASSERT_EQ(store_a.compare_publish_sync(kOwner, last.journal_record.id, 1, pub_a),
                          ProgramTransitionPublishResult::Published);
                ASSERT_EQ(single_store.compare_publish_sync(kOwner, last.journal_record.id, 1, pub_a),
                          ProgramTransitionPublishResult::Published);

                const auto pub_b  = make_next(pub_a, total + 2);
                const auto before = SqliteStoreShadowAccess::scope_stats(store_b);
                ASSERT_EQ(store_b.compare_publish_sync(kOwner, pub_a.journal_record.id, 1, pub_b),
                          ProgramTransitionPublishResult::Published);
                const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(store_b));
                EXPECT_EQ(delta.kept, 0U);
                EXPECT_GE(delta.cold, with_lineage ? 2U : 1U);
                EXPECT_GT(delta.checks, 0U);
                ASSERT_EQ(single_store.compare_publish_sync(kOwner, pub_a.journal_record.id, 1, pub_b),
                          ProgramTransitionPublishResult::Published);
                ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(shared_db),
                          test_reads_helper::describe_sqlite_v3_layout(single_db));
                last = std::move(pub_b);
            }

            // Takeover across connections: store_a bumps fence to 2; store_b at fence 1 sees Stale, then reads and continues.
            ASSERT_EQ(store_a.compare_publish_takeover_sync(kOwner, run_id, last.journal_record.id, 1),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(single_store.compare_publish_takeover_sync(kOwner, run_id, last.journal_record.id, 1),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(shared_db),
                      test_reads_helper::describe_sqlite_v3_layout(single_db));

            EXPECT_EQ(store_b.compare_publish_sync(kOwner, last.journal_record.id, 1, make_next(last, total + 3)),
                      ProgramTransitionPublishResult::Stale);

            const auto taken_run = store_b.load_sync(kOwner, run_id);
            const auto taken_j   = store_b.latest_sync(kOwner, run_id);
            ASSERT_TRUE(taken_run.has_value());
            ASSERT_TRUE(taken_j.has_value());
            std::optional<ProgramRunLineage> taken_lin;
            if (with_lineage) {
                taken_lin = store_b.load_lineage_sync(kOwner, last.run_lineage->lineage_id());
                ASSERT_TRUE(taken_lin.has_value());
            }
            ProgramTransitionPublication taken_pub{*taken_run, *taken_j, {}, {}};
            taken_pub.run_lineage = std::move(taken_lin);
            const auto after_tk   = make_next(taken_pub, total + 3);
            ASSERT_EQ(store_b.compare_publish_sync(kOwner, taken_j->id, 2, after_tk),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(single_store.compare_publish_sync(kOwner, taken_j->id, 2, after_tk),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(shared_db),
                      test_reads_helper::describe_sqlite_v3_layout(single_db));
        }
    }
}

TEST(SqliteV3KeptBudgetBoundsMemory, SmallBudgetCapsKeptBytesCountsEvictionsAndMatchesUnboundedBytes) {
    const auto large_seed_pub = [](const std::string& run_id, std::int64_t time) {
        auto pub = mv3::first_pub(run_id, mv3::solo_budget(), time);
        ProgramEvent ev;
        ev.sequence           = 1;
        ev.timestamp_ms       = time;
        ev.run_id             = run_id;
        ev.program_version_id = mv3::digest('1');
        ev.bundle_id          = mv3::digest('2');
        ev.operation_id       = "root";
        ev.core_generation_id = mv3::digest('4');
        ev.core_run_id        = program_root_core_thread_id(run_id, mv3::digest('4'));
        ev.trace_id           = "trace-" + run_id + "-" + std::string(65536, 't');
        ev.kind               = ProgramEventKind::Started;
        ev.payload            = ProgramStartedEvent{mv3::solo_budget()};
        ev.attempt            = 1;
        pub.events            = {ProgramEvent::create(std::move(ev))};
        return pub;
    };

    for (const std::uint64_t frame_k : {std::uint64_t{2}, std::uint64_t{8}}) {
        SCOPED_TRACE("frame_k=" + std::to_string(frame_k));
        // What a write keeps (its frame) and what a head read keeps (its frame and the head's content) are measured
        // apart: the writing store is bounded by the first, the reading store by the second.
        std::size_t min_frame = std::numeric_limits<std::size_t>::max();
        std::size_t max_frame = 0;
        std::size_t min_read  = std::numeric_limits<std::size_t>::max();
        std::size_t max_read  = 0;
        std::size_t min_bare  = std::numeric_limits<std::size_t>::max();  // an entry without its head content
        {
            const neograph::graph::test_support::UniqueTempDir probe_dir("neograph-sqlite-kept-probe-");
            const std::string                                  probe_path = probe_dir.file("store.db");
            const ShadowHookGuard                              probe_guard(probe_path);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                probe_path, [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
            SQLiteProgramTransitionStore probe(probe_path, default_v3_options());
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                probe_path, [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
            SQLiteProgramTransitionStore probe_reader(probe_path, default_v3_options());
            // The reading store holds heads that increments made (the reads come after them), so its bound comes from
            // what a read of such a head keeps.
            const auto measure = [&](bool increment_head) {
                const auto st = SqliteStoreShadowAccess::scope_stats(probe);
                ASSERT_EQ(st.kept_streams, 1U);
                min_frame = std::min(min_frame, st.kept_bytes);
                max_frame = std::max(max_frame, st.kept_bytes);
                min_bare  = std::min(min_bare, st.kept_bytes - st.content_bytes);
                if (!increment_head) return;
                ASSERT_TRUE(probe_reader.load_sync(kOwner, "run-b1").has_value());
                const auto rt = SqliteStoreShadowAccess::scope_stats(probe_reader);
                ASSERT_EQ(rt.kept_streams, 1U);
                min_read = std::min(min_read, rt.kept_bytes);
                max_read = std::max(max_read, rt.kept_bytes);
            };

            auto pub = large_seed_pub("run-b1", 1000);
            ASSERT_EQ(probe.compare_publish_sync(kOwner, {}, 1, pub), ProgramTransitionPublishResult::Published);
            measure(false);

            for (std::uint64_t step = 1; step <= frame_k + 1; ++step) {
                const std::string prev_head = pub.journal_record.id;
                pub = mv3::next_pub(pub, 1000 + static_cast<std::int64_t>(step));
                ASSERT_EQ(probe.compare_publish_sync(kOwner, prev_head, 1, pub),
                          ProgramTransitionPublishResult::Published);
                measure(true);
            }
        }
        ASSERT_GT(min_frame, 1U);
        // A write keeps the head content beside its frame, and a content follows its publication's size, so the entries a
        // write keeps differ in size: the bounded writer is compared with a least-recently-used model of the entries the
        // unbounded store holds, under a budget of two of the largest.
        const std::size_t budget = 2U * max_frame;
        const std::size_t read_budget = 2U * max_read;
        ASSERT_GT(3U * min_read, read_budget);

        const neograph::graph::test_support::UniqueTempDir bounded_dir("neograph-sqlite-kept-bound-");
        const neograph::graph::test_support::UniqueTempDir unbounded_dir("neograph-sqlite-kept-unb-");
        const std::string                                  bounded_path   = bounded_dir.file("store.db");
        const std::string                                  unbounded_path = unbounded_dir.file("store.db");
        const ShadowHookGuard                              bounded_guard(bounded_path);
        const ShadowHookGuard                              unbounded_guard(unbounded_path);

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            bounded_path, [frame_k, budget](rv3::Configuration& cfg) {
                cfg = config_with_budget(frame_k, static_cast<std::int64_t>(budget));
            });
        SQLiteProgramTransitionStore bounded(bounded_path, default_v3_options());

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            unbounded_path, [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
        SQLiteProgramTransitionStore unbounded(unbounded_path, default_v3_options());

        sqlite3* const bounded_db   = SqliteStoreShadowAccess::database_handle(bounded);
        sqlite3* const unbounded_db = SqliteStoreShadowAccess::database_handle(unbounded);

        const std::array<std::string, 3>                 runs = {"run-b1", "run-b2", "run-b3"};
        std::map<std::string, ProgramTransitionPublication> heads;
        std::int64_t                                     time = 1000;

        // The model: each run's entry as the unbounded store holds it, most recently written first, the least recently
        // written out first while the sizes exceed the budget.
        std::list<std::pair<std::string, std::size_t>> model;
        std::uint64_t                                   model_evicted = 0;
        std::size_t                                     model_most    = 0;
        const auto entry_size_of = [&](const std::string& run_id) -> std::size_t {
            const SqliteLayoutSource layout(unbounded_db, 1);
            const auto               owner_ord = layout.find_owner(kOwner);
            const auto               run_ord   = owner_ord ? layout.find_run(*owner_ord, run_id) : std::nullopt;
            EXPECT_TRUE(run_ord.has_value());
            for (const auto& entry : SqliteStoreShadowAccess::kept_streams(unbounded)) {
                if (run_ord && entry.stream.kind == rv3::StreamKind::Run && entry.stream.subject == *run_ord) {
                    return entry.byte_size();
                }
            }
            ADD_FAILURE() << "the unbounded store holds no entry of " << run_id;
            return 0;
        };
        const auto model_write = [&](const std::string& run_id) {
            model.remove_if([&](const auto& held) { return held.first == run_id; });
            model.emplace_front(run_id, entry_size_of(run_id));
            const auto total = [&] {
                std::size_t sum = 0;
                for (const auto& held : model) sum += held.second;
                return sum;
            };
            while (total() > budget) {
                model.pop_back();
                ++model_evicted;
            }
            model_most = std::max(model_most, model.size());
        };
        const auto expect_bounded_is_the_model = [&](const std::string& label,
                                                     const mv3::ScopeStats& start_stats) {
            const auto  stats = SqliteStoreShadowAccess::scope_stats(bounded);
            std::size_t total = 0;
            for (const auto& held : model) total += held.second;
            EXPECT_LE(stats.kept_bytes, budget) << label;
            EXPECT_EQ(stats.kept_bytes, total) << label;
            EXPECT_EQ(stats.kept_streams, model.size()) << label;
            EXPECT_EQ(stats.evicted - start_stats.evicted, model_evicted) << label;
        };
        const auto start_stats = SqliteStoreShadowAccess::scope_stats(bounded);

        for (std::size_t i = 0; i < runs.size(); ++i) {
            time += 10;
            const auto  seed   = large_seed_pub(runs[i], time);
            ASSERT_EQ(bounded.compare_publish_sync(kOwner, {}, 1, seed), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(unbounded.compare_publish_sync(kOwner, {}, 1, seed), ProgramTransitionPublishResult::Published);
            model_write(runs[i]);
            expect_bounded_is_the_model("seed " + std::to_string(i), start_stats);
            ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(bounded_db),
                      test_reads_helper::describe_sqlite_v3_layout(unbounded_db));
            heads.emplace(runs[i], seed);
        }

        const std::uint64_t total_incs = 3U * frame_k + 3U;
        for (std::uint64_t inc = 0; inc < total_incs; ++inc) {
            const std::string& run_id    = runs[inc % runs.size()];
            const std::string  prev_head = heads.at(run_id).journal_record.id;
            time += 10;
            const auto         next      = mv3::next_pub(heads.at(run_id), time);
            ASSERT_EQ(bounded.compare_publish_sync(kOwner, prev_head, 1, next),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(unbounded.compare_publish_sync(kOwner, prev_head, 1, next),
                      ProgramTransitionPublishResult::Published);
            model_write(run_id);
            expect_bounded_is_the_model("inc=" + std::to_string(inc), start_stats);
            ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(bounded_db),
                      test_reads_helper::describe_sqlite_v3_layout(unbounded_db))
                << "inc=" << inc;
            heads.at(run_id) = next;
        }
        EXPECT_GT(model_evicted, 0U) << "the budget made the writer evict";
        EXPECT_GE(model_most, 2U) << "the budget held two entries";

        // Bounded head reads populate within budget, evict LRU, and still serve cached hits cleanly.
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            bounded_path, [frame_k, read_budget](rv3::Configuration& cfg) {
                cfg = config_with_budget(frame_k, static_cast<std::int64_t>(read_budget));
            });
        SQLiteProgramTransitionStore bounded_reader(bounded_path, default_v3_options());

        ASSERT_TRUE(bounded_reader.load_sync(kOwner, "run-b1").has_value());
        ASSERT_TRUE(bounded_reader.load_sync(kOwner, "run-b2").has_value());
        auto r_stats = SqliteStoreShadowAccess::scope_stats(bounded_reader);
        EXPECT_EQ(r_stats.kept_streams, 2U);
        EXPECT_GT(r_stats.kept_bytes, 0U);
        EXPECT_LE(r_stats.kept_bytes, read_budget);
        EXPECT_EQ(r_stats.evicted, 0U);

        ASSERT_TRUE(bounded_reader.load_sync(kOwner, "run-b3").has_value());
        r_stats = SqliteStoreShadowAccess::scope_stats(bounded_reader);
        EXPECT_EQ(r_stats.kept_streams, 2U);
        EXPECT_LE(r_stats.kept_bytes, read_budget);
        EXPECT_EQ(r_stats.evicted, 1U);

        for (const std::string& warm : {std::string("run-b2"), std::string("run-b3")}) {
            const auto b_hit = SqliteStoreShadowAccess::scope_stats(bounded_reader);
            SqliteStoreShadowAccess::reset_segment_fetch_stats(bounded_reader);
            const auto j = bounded_reader.latest_sync(kOwner, warm);
            const auto d = delta_of(b_hit, SqliteStoreShadowAccess::scope_stats(bounded_reader));
            const auto f = SqliteStoreShadowAccess::segment_fetch_stats(bounded_reader);
            ASSERT_TRUE(j.has_value());
            EXPECT_EQ(j->id, heads.at(warm).journal_record.id);
            EXPECT_EQ(d.checks, 0U);
            EXPECT_EQ(d.cold, 0U);
            EXPECT_EQ(d.kept, 1U);
            EXPECT_EQ(f.frame_segments, 0U);
        }

        {
            const auto b_miss = SqliteStoreShadowAccess::scope_stats(bounded_reader);
            const auto j      = bounded_reader.latest_sync(kOwner, "run-b1");
            const auto a_miss = SqliteStoreShadowAccess::scope_stats(bounded_reader);
            const auto d      = delta_of(b_miss, a_miss);
            ASSERT_TRUE(j.has_value());
            EXPECT_EQ(j->id, heads.at("run-b1").journal_record.id);
            EXPECT_EQ(d.cold, 1U);
            EXPECT_EQ(d.kept, 0U);
            EXPECT_GT(d.evicted, 0U);
            EXPECT_LE(a_miss.kept_bytes, read_budget);
        }

        test_support::ShadowSubjects subjects;
        subjects.owner = std::string(kOwner);
        subjects.runs  = {"run-b1", "run-b2", "run-b3"};
        compare_two_sql_stores_public_reads(bounded, unbounded, subjects, "bounded vs unbounded");

        // Budget one byte below a single entry without its content keeps nothing and still matches unbounded layout/reads.
        const neograph::graph::test_support::UniqueTempDir tiny_dir("neograph-sqlite-kept-tiny-");
        const std::string                                  tiny_path = tiny_dir.file("store.db");
        const ShadowHookGuard                              tiny_guard(tiny_path);
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            tiny_path, [frame_k, min_bare](rv3::Configuration& cfg) {
                cfg = config_with_budget(frame_k, static_cast<std::int64_t>(min_bare - 1U));
            });
        SQLiteProgramTransitionStore tiny(tiny_path, default_v3_options());

        const neograph::graph::test_support::UniqueTempDir ref_dir("neograph-sqlite-kept-tiny-ref-");
        const std::string                                  ref_path = ref_dir.file("store.db");
        const ShadowHookGuard                              ref_guard(ref_path);
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            ref_path, [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
        SQLiteProgramTransitionStore ref_store(ref_path, default_v3_options());

        auto tiny_head = large_seed_pub("run-tiny", 2000);
        for (std::uint64_t s = 0; s <= frame_k; ++s) {
            const std::string prev = s == 0 ? std::string() : tiny_head.journal_record.id;
            if (s > 0) {
                tiny_head = mv3::next_pub(tiny_head, 2000 + static_cast<std::int64_t>(s));
            }
            ASSERT_EQ(tiny.compare_publish_sync(kOwner, prev, 1, tiny_head),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ref_store.compare_publish_sync(kOwner, prev, 1, tiny_head),
                      ProgramTransitionPublishResult::Published);
            ASSERT_TRUE(tiny.latest_sync(kOwner, "run-tiny").has_value());
            const auto st = SqliteStoreShadowAccess::scope_stats(tiny);
            EXPECT_EQ(st.kept_streams, 0U);
            EXPECT_EQ(st.kept_bytes, 0U);
            EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(tiny).empty());
        }
        ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(tiny)),
                  test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(ref_store)));
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Linear replay checks and statement counts across frames
// ---------------------------------------------------------------------------------------------------------------------

std::uint64_t reference_stream_replay_checks(const SqliteLayoutSource& source,
                                             const SqliteV3Codec&      codec,
                                             rv3::StreamKind           kind,
                                             std::uint64_t             subject,
                                             std::uint64_t             head_sequence) {
    rv3::CheckCounter                   counter{0};
    const rv3::StreamReadEnv            env = rv3::StreamReadEnv(codec.profiles(), codec.rules()).counting_checks(counter);
    const mv3::StreamId                 stream{kind, subject};
    std::unique_ptr<rv3::SegmentSource> seg_io = source.open_write_source(std::span<const mv3::StreamId>(&stream, 1));
    rv3::StreamReplay                   replay(env, *seg_io, kind, subject, head_sequence);
    while (replay.next().has_value()) {
    }
    return counter.load();
}

// The checks a read that walks a stream through frames makes: the visible entries of the segments that some later scope
// of the stream holds. A replay checks the entries of every segment it yields, so it also checks those of a frame's last
// segment and of the head, which no later scope holds; the checks of those segments are taken out of the replay's count.
std::uint64_t reference_scope_admitted_checks(const SqliteLayoutSource& source,
                                              const SqliteV3Codec&      codec,
                                              rv3::StreamKind           kind,
                                              std::uint64_t             subject,
                                              std::uint64_t             head_sequence) {
    rv3::CheckCounter                   counter{0};
    const rv3::StreamReadEnv            env = rv3::StreamReadEnv(codec.profiles(), codec.rules()).counting_checks(counter);
    const mv3::StreamId                 stream{kind, subject};
    std::unique_ptr<rv3::SegmentSource> seg_io = source.open_write_source(std::span<const mv3::StreamId>(&stream, 1));
    rv3::StreamReplay                   replay(env, *seg_io, kind, subject, head_sequence);
    std::uint64_t                       counted_before = 0;
    std::uint64_t                       previous_checks = 0;
    std::uint64_t                       previous_sequence = 0;
    std::uint64_t                       held_by_no_scope = 0;
    while (const auto segment = replay.next_checked()) {
        const std::uint64_t now = counter.load();
        if (previous_sequence > 1 && segment->header.index_in_frame == 0) {
            held_by_no_scope += previous_checks;  // the segment before ends its frame
        }
        previous_checks   = now - counted_before;
        counted_before    = now;
        previous_sequence = segment->sequence;
    }
    if (previous_sequence > 1) held_by_no_scope += previous_checks;  // the head
    return counter.load() - held_by_no_scope;
}

TEST(SqliteV3KeptLinearReplay, EventsReplayHistoryVerificationAndStreamReplaysCheckEachEntryOnceWithLinearStatements) {
    for (const std::uint64_t frame_k : {std::uint64_t{2}, std::uint64_t{8}}) {
        for (const bool with_lineage : {false, true}) {
            SCOPED_TRACE("frame_k=" + std::to_string(frame_k) + " with_lineage=" + (with_lineage ? "true" : "false"));

            // Measure each replay read's fixed per-call SQL overhead from a 1-segment run of the same shape.
            std::uint64_t events_const = 0;
            std::uint64_t verify_const = 0;
            {
                const neograph::graph::test_support::UniqueTempDir probe_dir("neograph-sqlite-kept-probe1-");
                const fs::path                                     probe_path = probe_dir.path() / "store.db";
                const ShadowHookGuard                              probe_guard(probe_path.string());
                SqliteStoreShadowAccess::set_next_open_configuration_hook(
                    probe_path.string(), [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
                SQLiteProgramTransitionStore probe(probe_path.string(), default_v3_options());

                auto pub1 = mv3::first_pub("run-const-probe", mv3::solo_budget(), 10);
                if (with_lineage) {
                    mv3::attach_initial_lineage(pub1);
                }
                ASSERT_EQ(probe.compare_publish_sync(kOwner, {}, 1, pub1), ProgramTransitionPublishResult::Published);

                const std::uint64_t segs_1 = with_lineage ? 2U : 1U;
                SqliteStoreShadowAccess::reset_statement_count(probe);
                ASSERT_EQ(probe.load_events_sync(kOwner, "run-const-probe", 0).size(), 1U);
                const std::uint64_t events_stmts_1 = SqliteStoreShadowAccess::statement_count(probe);
                ASSERT_GE(events_stmts_1, segs_1);
                events_const = events_stmts_1 - segs_1;

                SqliteStoreShadowAccess::reset_statement_count(probe);
                probe.verify_stored_history_sync(kOwner, "run-const-probe");
                const std::uint64_t verify_stmts_1 = SqliteStoreShadowAccess::statement_count(probe);
                const std::uint64_t verify_stmts_per_step = with_lineage ? 7U : 3U;
                ASSERT_GE(verify_stmts_1, verify_stmts_per_step);
                verify_const = verify_stmts_1 - verify_stmts_per_step;
            }

            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-kept-linear-replay-");
            const fs::path                                     db_path = dir.path() / "store.db";
            const ShadowHookGuard                              hook_guard(db_path.string());
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
            SQLiteProgramTransitionStore store(db_path.string(), default_v3_options());

            const std::string   run_id = "run-linear";
            const std::uint64_t total  = 3U * frame_k;
            auto                first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
            if (with_lineage) {
                mv3::attach_initial_lineage(first);
            }
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);

            std::string                           first_lineage_head_id =
                with_lineage ? first.run_lineage->id() : std::string();
            ProgramTransitionPublication          last      = first;
            std::optional<ProgramContextPublication> last_ctx;
            std::optional<neograph::HookOutboxEntry> last_hook;
            std::uint64_t                            ctx_seq = 0;

            for (std::uint64_t seq = 2; seq <= total; ++seq) {
                auto next = build_step_publication(run_id, last, seq, with_lineage);
                if (seq == frame_k + 2U) {
                    next.commands = {mv3::await_for(2)};
                }
                if (seq == 2 || seq == frame_k + 1U || seq == 2U * frame_k + 1U) {
                    ++ctx_seq;
                    last_ctx = make_context_pub(
                        run_id, ctx_seq, last_ctx ? std::optional<std::string>(last_ctx->epoch.id()) : std::nullopt);
                    next.context_publication = last_ctx;
                }
                if (seq == 2) {
                    last_hook                = make_pending_hook(run_id);
                    next.hook_outbox_entries = {*last_hook};
                } else if (seq == 3) {
                    last_hook                = advance_hook_dispatched(*last_hook);
                    next.hook_outbox_entries = {*last_hook};
                } else if (seq == 4) {
                    last_hook                = advance_hook_succeeded(*last_hook);
                    next.hook_outbox_entries = {*last_hook};
                }
                ASSERT_EQ(store.compare_publish_sync(kOwner, last.journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published)
                    << "seq=" << seq;
                last = std::move(next);
            }

            // Write a child-relation stream of 3K segments as well.
            const std::string rel_parent      = "rel-linear";
            RunBudget         rel_budget      = mv3::parent_budget();
            rel_budget.max_program_operations = 10000;
            rel_budget.max_core_steps         = 10000;
            rel_budget.max_total_children     = 64;
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub(rel_parent, rel_budget, 10)),
                      ProgramTransitionPublishResult::Published);
            for (std::uint64_t idx = 0; idx < total; ++idx) {
                ASSERT_EQ(store.insert_child_relation_sync(
                              kOwner, rel_parent, 1,
                              mv3::child_record("rel-c-" + std::to_string(idx), mv3::leaf_grant(), rel_parent, 1,
                                                ProgramChildState::Publishing))
                              .status,
                          ProgramChildRelationStatus::Applied);
            }

            const ReadOnlySqlite     ro(db_path);
            const SqliteLayoutSource ro_source(ro.db);
            const SqliteV3Codec      ro_codec(ro.db, mv3::config_with_k(frame_k), false);
            const auto               owner_ord = ro_source.find_owner(kOwner);
            ASSERT_TRUE(owner_ord.has_value());
            const auto run_ord = ro_source.find_run(*owner_ord, run_id);
            ASSERT_TRUE(run_ord.has_value());
            const auto rel_ord = ro_source.find_run(*owner_ord, rel_parent);
            ASSERT_TRUE(rel_ord.has_value());

            const std::uint64_t expected_run_checks =
                reference_stream_replay_checks(ro_source, ro_codec, rv3::StreamKind::Run, *run_ord, total);
            ASSERT_GT(expected_run_checks, 0U);
            std::uint64_t expected_lin_checks = 0;
            std::uint64_t expected_lin_scope_checks = 0;
            if (with_lineage) {
                const auto lin_ord = ro_source.find_lineage(*owner_ord, first.run_lineage->lineage_id());
                ASSERT_TRUE(lin_ord.has_value());
                expected_lin_checks =
                    reference_stream_replay_checks(ro_source, ro_codec, rv3::StreamKind::Lineage, *lin_ord, total);
                ASSERT_GT(expected_lin_checks, 0U);
                expected_lin_scope_checks =
                    reference_scope_admitted_checks(ro_source, ro_codec, rv3::StreamKind::Lineage, *lin_ord, total);
                ASSERT_GT(expected_lin_scope_checks, 0U);
                EXPECT_LT(expected_lin_scope_checks, expected_lin_checks)
                    << "a replay checks entries that no later scope of the stream holds";
            }
            const std::uint64_t expected_rel_checks =
                reference_scope_admitted_checks(ro_source, ro_codec, rv3::StreamKind::Relation, *rel_ord, total);
            ASSERT_GT(expected_rel_checks, 0U);

            const std::uint64_t expected_checks  = expected_run_checks + expected_lin_checks;
            const std::uint64_t segments_covered = with_lineage ? (2U * total) : total;

            {
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                SqliteStoreShadowAccess::reset_statement_count(store);
                const auto events = store.load_events_sync(kOwner, run_id, 0);
                const auto after  = SqliteStoreShadowAccess::scope_stats(store);
                const auto fetch  = SqliteStoreShadowAccess::segment_fetch_stats(store);
                const auto stmts  = SqliteStoreShadowAccess::statement_count(store);
                const auto delta  = delta_of(before, after);
                EXPECT_EQ(events.size(), total);
                EXPECT_EQ(delta.checks, expected_checks);
                EXPECT_EQ(fetch.frame_segments, 0U);
                EXPECT_EQ(fetch.segments, segments_covered);
                EXPECT_EQ(stmts, segments_covered + events_const);
            }

            {
                // Pass 1 (histories_with_head) replays Run once; Pass 2 (uncached verify_v3_run_shared_blobs) replays
                // Run and Lineage (with backward-frame check growth on Lineage peers) at exact O(total) cost.
                const std::uint64_t verify_stmts_per_step = with_lineage ? 7U : 3U;
                const std::uint64_t expected_verify_checks =
                    2U * expected_run_checks + (with_lineage ? 3U * expected_lin_checks : 0U);
                const std::uint64_t expected_verify_segments = (with_lineage ? 5U : 2U) * total;

                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                SqliteStoreShadowAccess::reset_statement_count(store);
                store.verify_stored_history_sync(kOwner, run_id);
                const auto after = SqliteStoreShadowAccess::scope_stats(store);
                const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
                const auto stmts = SqliteStoreShadowAccess::statement_count(store);
                const auto delta = delta_of(before, after);
                EXPECT_EQ(delta.checks, expected_verify_checks);
                EXPECT_EQ(fetch.frame_segments, 0U);
                EXPECT_EQ(fetch.segments, expected_verify_segments);
                EXPECT_EQ(stmts, total * verify_stmts_per_step + verify_const);
            }

            if (with_lineage) {
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                const auto head = store.load_lineage_head_sync(
                    kOwner, first.run_lineage->lineage_id(), first_lineage_head_id);
                const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
                const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
                ASSERT_TRUE(head.has_value());
                EXPECT_EQ(head->id(), first_lineage_head_id);
                EXPECT_EQ(delta.checks, expected_lin_scope_checks);
                EXPECT_EQ(fetch.frame_segments, 0U);
                EXPECT_EQ(fetch.segments, total);
            }

            {
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                const auto rels = store.load_child_relations_sync(kOwner, rel_parent, false);
                const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
                const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
                EXPECT_EQ(rels.size(), total);
                EXPECT_EQ(delta.checks, expected_rel_checks);
                EXPECT_EQ(fetch.frame_segments, 0U);
                EXPECT_EQ(fetch.segments, total);
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Structural statement budgets for writes and kept head reads
// ---------------------------------------------------------------------------------------------------------------------

std::uint64_t measure_data_version_statements(const fs::path& db_path) {
    const ReadOnlySqlite ro(db_path);
    std::uint64_t        count = 0;
    sqlite3_trace_v2(
        ro.db, SQLITE_TRACE_STMT,
        [](unsigned mask, void* ctx, void*, void* sql_ptr) noexcept -> int {
            if ((mask & SQLITE_TRACE_STMT) != 0U) {
                const auto* sql = static_cast<const char*>(sql_ptr);
                if (sql != nullptr && !(sql[0] == '-' && sql[1] == '-')) {
                    ++(*static_cast<std::uint64_t*>(ctx));
                }
            }
            return 0;
        },
        &count);
    const SqliteLayoutSource ro_source(ro.db, 1);
    const auto               dv = ro_source.data_version();
    sqlite3_trace_v2(ro.db, 0, nullptr, nullptr);
    EXPECT_TRUE(dv.has_value());
    EXPECT_GT(count, 0U);
    return count;
}

// The statements one read of the profile table takes, measured on a connection of its own.
std::uint64_t measure_profile_read_statements(const fs::path& db_path) {
    const ReadOnlySqlite ro(db_path);
    SqliteV3Codec        codec(ro.db, mv3::config_with_k(2), false);
    std::uint64_t        count = 0;
    sqlite3_trace_v2(
        ro.db, SQLITE_TRACE_STMT,
        [](unsigned mask, void* ctx, void*, void* sql_ptr) noexcept -> int {
            if ((mask & SQLITE_TRACE_STMT) != 0U) {
                const auto* sql = static_cast<const char*>(sql_ptr);
                if (sql != nullptr && !(sql[0] == '-' && sql[1] == '-')) {
                    ++(*static_cast<std::uint64_t*>(ctx));
                }
            }
            return 0;
        },
        &count);
    codec.reload_profiles();
    sqlite3_trace_v2(ro.db, 0, nullptr, nullptr);
    EXPECT_GT(count, 0U);
    return count;
}

std::uint64_t expected_publication_statements(const tr::PublicationLockPlan& lock_plan,
                                              const mv3::WritePlan&          write_plan,
                                              const mv3::V3StageState&       staged,
                                              bool                           raises_store_write_format,
                                              std::uint64_t                  data_version_stmts) {
    std::uint64_t stmts = 0;
    // Transaction BEGIN IMMEDIATE + COMMIT, plus one codec_profile read per write transaction.
    stmts += 3U;
    // One data_version check per kept-enabled write transaction.
    stmts += data_version_stmts;
    // Each lock-set key reads its ref once; when EmptyV2Cache skips legacy lookups, route calls issue 0 statements.
    // When `can_skip_absent` skips `read_relation_by_id` and `read_child_by_ids` for newly created runs whose
    // `run_by_id` lookup already proved absent, subtract those skipped queries.
    const std::uint64_t route_stmts_per_key = (data_version_stmts > 0U) ? 1U : 2U;
    std::set<std::string> absent_seeded_runs;
    for (const auto& [key, _] : staged.new_run_keys) {
        if (std::find(lock_plan.run_ids.begin(), lock_plan.run_ids.end(), key.id) != lock_plan.run_ids.end()) {
            absent_seeded_runs.insert(key.id);
        }
    }
    std::uint64_t skipped_relation_parents = 0U;
    for (const auto& pid : lock_plan.relation_parent_ids) {
        if (absent_seeded_runs.count(pid) != 0U) {
            ++skipped_relation_parents;
        }
    }
    std::uint64_t skipped_relation_rows = 0U;
    for (const auto& [pid, cid] : lock_plan.relation_rows) {
        if (absent_seeded_runs.count(pid) != 0U || absent_seeded_runs.count(cid) != 0U) {
            ++skipped_relation_rows;
        }
    }
    stmts += static_cast<std::uint64_t>(lock_plan.lineage_ids.size()) * route_stmts_per_key;
    stmts += static_cast<std::uint64_t>(lock_plan.run_ids.size()) * route_stmts_per_key;
    stmts += static_cast<std::uint64_t>(lock_plan.relation_parent_ids.size()) * route_stmts_per_key -
             skipped_relation_parents;
    stmts += static_cast<std::uint64_t>(lock_plan.relation_rows.size()) - skipped_relation_rows;
    // Kept frames answer with 0 frame segments fetched; only the existing head segment of each moved ref is read.
    for (const auto& m : write_plan.run_moves) {
        if (m.expected.has_value()) stmts += 1U;
    }
    for (const auto& m : write_plan.lineage_moves) {
        if (m.expected.has_value()) stmts += 1U;
    }
    for (const auto& m : write_plan.relation_moves) {
        if (m.expected.has_value()) stmts += 1U;
    }
    // Increment validation checks each newly published effect id once against effect_id_index.
    if (!write_plan.run_moves.empty() && write_plan.run_moves.front().expected.has_value()) {
        stmts += static_cast<std::uint64_t>(write_plan.effect_rows.size());
    }
    // Ordinal inserts, gc_state initialization for new owners, segment_edge inserts, and existing-run lineage bindings.
    stmts += static_cast<std::uint64_t>(staged.new_owners.size() + staged.new_lineages.size() +
                                        staged.new_runs.size() + staged.lineage_sets.size());
    stmts += static_cast<std::uint64_t>(staged.new_owners.size());
    stmts += static_cast<std::uint64_t>(staged.edges.size());
    // One statement per segment, one per index row, one per CAS ref move, plus store_header upgrade if still < 3.
    stmts += static_cast<std::uint64_t>(write_plan.segments.size());
    stmts += static_cast<std::uint64_t>(write_plan.effect_rows.size() + write_plan.capsule_rows.size() +
                                        write_plan.synthesis_rows.size() + write_plan.generation_rows.size() +
                                        write_plan.child_rows.size());
    stmts += static_cast<std::uint64_t>(write_plan.run_moves.size() + write_plan.lineage_moves.size() +
                                        write_plan.relation_moves.size());
    if (raises_store_write_format) {
        stmts += 1U;
    }
    return stmts;
}

bool store_header_needs_v3_raise(const fs::path& db_path) {
    const ReadOnlySqlite ro(db_path);
    sqlite3_stmt*        stmt = nullptr;
    if (sqlite3_prepare_v2(ro.db, "SELECT write_format FROM store_header WHERE id = 1;", -1, &stmt, nullptr) !=
        SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(ro.db));
    }
    struct Guard {
        sqlite3_stmt* s = nullptr;
        ~Guard() { sqlite3_finalize(s); }
    } guard{stmt};
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        throw std::runtime_error("store_header row missing");
    }
    return sqlite3_column_int64(stmt, 0) < 3;
}

std::uint64_t measure_publish_with_plan_budget(SQLiteProgramTransitionStore&      store,
                                               const fs::path&                    db_path,
                                               std::uint64_t                      data_version_stmts,
                                               std::string_view                   expected_journal_head,
                                               std::uint64_t                      expected_fence,
                                               const ProgramTransitionPublication& pub,
                                               std::uint64_t&                     out_expected_stmts,
                                               ScopeDelta&                        out_delta,
                                               SqliteStoreShadowAccess::SegmentFetchStats& out_fetch) {
    const bool raises_wf = store_header_needs_v3_raise(db_path);
    const auto vouched   = tr::prepare_vouched_transition(
        kOwner, expected_journal_head, expected_fence, pub, nullptr, nullptr, nullptr, nullptr);
    EXPECT_TRUE(vouched.has_value());
    const tr::PublicationLockPlan lock_plan = tr::plan_publication_locks(
        tr::TransitionRequest{kOwner, expected_journal_head, expected_fence, pub,
                              vouched ? vouched->text() : std::string_view{},
                              nullptr, nullptr, nullptr, nullptr, false,
                              vouched ? &*vouched : nullptr});

    std::optional<mv3::WritePlan>    captured_write_plan;
    std::optional<mv3::V3StageState> captured_staged;
    SqliteStoreShadowAccess::set_next_write_plan_hook(store, [&](const mv3::WritePlan& wp) {
        captured_write_plan = wp;
    });
    SqliteStoreShadowAccess::set_next_stage_hook(store, [&](const SqliteStage& st) {
        captured_staged = st.state().staged;
    });

    const auto before = SqliteStoreShadowAccess::scope_stats(store);
    SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
    SqliteStoreShadowAccess::reset_statement_count(store);
    const auto res   = store.compare_publish_sync(kOwner, expected_journal_head, expected_fence, pub);
    const auto stmts = SqliteStoreShadowAccess::statement_count(store);
    out_delta        = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
    out_fetch        = SqliteStoreShadowAccess::segment_fetch_stats(store);

    EXPECT_EQ(res, ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(captured_write_plan.has_value());
    EXPECT_TRUE(captured_staged.has_value());
    if (captured_write_plan && captured_staged) {
        out_expected_stmts = expected_publication_statements(
            lock_plan, *captured_write_plan, *captured_staged, raises_wf, data_version_stmts);
    } else {
        out_expected_stmts = 0;
    }
    return stmts;
}

TEST(SqliteV3KeptStatementBudget, SteadyIncrementsFirstPublicationsAndKeptHeadReadsMatchPlanDerivedBudget) {
    for (const std::uint64_t frame_k : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{8}}) {
        for (const bool with_lineage : {false, true}) {
            SCOPED_TRACE("frame_k=" + std::to_string(frame_k) + " with_lineage=" + (with_lineage ? "true" : "false"));
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-kept-stmt-budget-");
            const fs::path                                     db_path = dir.path() / "store.db";
            const ShadowHookGuard                              hook_guard(db_path.string());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
            SQLiteProgramTransitionStore store(db_path.string(), default_v3_options());
            const std::uint64_t          data_version_stmts = measure_data_version_statements(db_path);

            const std::string   run_id = "run-budget-a";
            const std::uint64_t total  = 3U * frame_k + 3U;
            auto                first  = mv3::first_pub(run_id, mv3::parent_budget(), 10);
            if (with_lineage) {
                mv3::attach_initial_lineage(first);
            }

            {
                std::uint64_t                              expected = 0;
                ScopeDelta                                 delta;
                SqliteStoreShadowAccess::SegmentFetchStats fetch;
                const std::uint64_t actual = measure_publish_with_plan_budget(
                    store, db_path, data_version_stmts, {}, 1, first, expected, delta, fetch);
                EXPECT_EQ(actual, expected);
                EXPECT_EQ(delta.checks, 0U);
                EXPECT_EQ(fetch.frame_segments, 0U);
            }

            ProgramTransitionPublication last = first;
            std::optional<std::uint64_t> steady_plain_stmts;
            for (std::uint64_t seq = 2; seq <= total; ++seq) {
                SCOPED_TRACE("seq=" + std::to_string(seq));
                auto next = mv3::with_run_data(mv3::next_pub(last, static_cast<std::int64_t>(10 * seq)),
                                               [&](ProgramRunRecordData& d) { d.event_sequence = seq; });
                next.events = {mv3::make_event(run_id, seq, ProgramEventKind::Started,
                                              ProgramStartedEvent{mv3::parent_budget()},
                                              static_cast<std::int64_t>(10 * seq))};
                if (with_lineage) {
                    mv3::attach_same_generation_lineage(next, *last.run_lineage);
                }

                std::uint64_t                              expected = 0;
                ScopeDelta                                 delta;
                SqliteStoreShadowAccess::SegmentFetchStats fetch;
                const std::uint64_t                        actual = measure_publish_with_plan_budget(
                    store, db_path, data_version_stmts, last.journal_record.id, 1, next, expected, delta, fetch);
                EXPECT_EQ(actual, expected);
                EXPECT_EQ(delta.checks, 0U);
                EXPECT_EQ(fetch.frame_segments, 0U);
                EXPECT_GT(delta.kept, 0U);
                if (!steady_plain_stmts.has_value()) {
                    steady_plain_stmts = actual;
                } else {
                    EXPECT_EQ(actual, *steady_plain_stmts);
                }
                last = std::move(next);
            }

            // Command increment also matches its plan-derived statement count regardless of run position.
            {
                auto cmd_pub     = mv3::keep_pub(last, static_cast<std::int64_t>(10 * (total + 1)), total);
                cmd_pub.commands = {mv3::command_for(run_id, 1)};
                if (with_lineage) {
                    mv3::attach_same_generation_lineage(cmd_pub, *last.run_lineage);
                }
                std::uint64_t                              expected = 0;
                ScopeDelta                                 delta;
                SqliteStoreShadowAccess::SegmentFetchStats fetch;
                const std::uint64_t                        actual = measure_publish_with_plan_budget(
                    store, db_path, data_version_stmts, last.journal_record.id, 1, cmd_pub, expected, delta, fetch);
                EXPECT_EQ(actual, expected);
                EXPECT_EQ(delta.checks, 0U);
                EXPECT_EQ(fetch.frame_segments, 0U);
                EXPECT_GT(delta.kept, 0U);
                last = std::move(cmd_pub);
            }

            // Effect increment checks effect_id_index once per effect and matches its plan-derived statement count.
            {
                auto eff_pub = mv3::interrupted_effect_pub(last, static_cast<std::int64_t>(10 * (total + 2)));
                if (with_lineage) {
                    mv3::attach_same_generation_lineage(eff_pub, *last.run_lineage);
                }
                std::uint64_t                              expected = 0;
                ScopeDelta                                 delta;
                SqliteStoreShadowAccess::SegmentFetchStats fetch;
                const std::uint64_t                        actual = measure_publish_with_plan_budget(
                    store, db_path, data_version_stmts, last.journal_record.id, 1, eff_pub, expected, delta, fetch);
                EXPECT_EQ(actual, expected);
                EXPECT_EQ(delta.checks, 0U);
                EXPECT_EQ(fetch.frame_segments, 0U);
                EXPECT_GT(delta.kept, 0U);
                last = std::move(eff_pub);
            }

            // Later first publications (after a multi-frame run) match their own plan-derived statement counts.
            std::optional<std::uint64_t> later_first_stmts;
            for (const std::string& later_run : {std::string("run-budget-b"), std::string("run-budget-c")}) {
                auto p = mv3::first_pub(later_run, mv3::parent_budget(), 10);
                if (with_lineage) {
                    mv3::attach_initial_lineage(p);
                }
                p.context_publication = make_context_pub(later_run, 1);
                p.hook_outbox_entries = {make_pending_hook(later_run)};
                std::uint64_t                              expected = 0;
                ScopeDelta                                 delta;
                SqliteStoreShadowAccess::SegmentFetchStats fetch;
                const std::uint64_t                        actual = measure_publish_with_plan_budget(
                    store, db_path, data_version_stmts, {}, 1, p, expected, delta, fetch);
                EXPECT_EQ(actual, expected) << later_run;
                EXPECT_EQ(delta.checks, 0U) << later_run;
                EXPECT_EQ(fetch.frame_segments, 0U) << later_run;
                if (!later_first_stmts.has_value()) {
                    later_first_stmts = actual;
                } else {
                    EXPECT_EQ(actual, *later_first_stmts) << later_run;
                }
            }

            // Head reads answered from a kept frame execute only the ref read, head segment fetch, and data_version.
            ASSERT_EQ(store.insert_child_relation_sync(
                          kOwner, "run-budget-b", 1,
                          mv3::child_record("budget-child-1", mv3::leaf_grant(), "run-budget-b", 1,
                                            ProgramChildState::Publishing))
                          .status,
                      ProgramChildRelationStatus::Applied);
            SqliteStoreShadowAccess::reset_statement_count(store);
            EXPECT_FALSE(store.latest_sync(kOwner, "budget-absent-run").has_value());
            const std::uint64_t absent_routed_stmts = SqliteStoreShadowAccess::statement_count(store);
            ASSERT_GE(absent_routed_stmts, 3U);
            // A run head read, and a parent's relation head read, is answered by the head's kept content: the routed ref
            // read and the data version only, no segment fetch and no lookup of the digest indexes (the content was
            // verified with them). The first head read after the writes keeps that content when the writes did not.
            ASSERT_TRUE(store.latest_sync(kOwner, run_id).has_value());
            const std::uint64_t expected_run_head_read_stmts = absent_routed_stmts + data_version_stmts;

            const auto measure_kept_head_read = [&](const std::string& label,
                                                    std::uint64_t      expected_segments,
                                                    std::uint64_t      expected_stmts,
                                                    auto&&             read_fn) {
                SCOPED_TRACE(label);
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
                SqliteStoreShadowAccess::reset_statement_count(store);
                read_fn();
                const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
                const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
                const auto stmts = SqliteStoreShadowAccess::statement_count(store);
                EXPECT_EQ(delta.checks, 0U);
                EXPECT_EQ(delta.cold, 0U);
                EXPECT_GE(delta.kept, 1U);
                EXPECT_EQ(fetch.frame_segments, 0U);
                EXPECT_EQ(fetch.segments, expected_segments);
                EXPECT_EQ(stmts, expected_stmts);
            };
            const std::uint64_t run_head_segments = 0U;
            measure_kept_head_read("latest_sync", run_head_segments, expected_run_head_read_stmts, [&] {
                const auto j = store.latest_sync(kOwner, run_id);
                ASSERT_TRUE(j.has_value());
                EXPECT_EQ(j->id, last.journal_record.id);
            });
            measure_kept_head_read("load_sync", run_head_segments, expected_run_head_read_stmts, [&] {
                const auto r = store.load_sync(kOwner, run_id);
                ASSERT_TRUE(r.has_value());
                EXPECT_EQ(r->id(), last.run_record.id());
            });
            measure_kept_head_read("load_run_publication_head_sync", run_head_segments, expected_run_head_read_stmts, [&] {
                const auto h = store.load_run_publication_head_sync(kOwner, run_id);
                ASSERT_TRUE(h.has_value());
                EXPECT_EQ(h->journal_record.id, last.journal_record.id);
            });
            if (with_lineage) {
                measure_kept_head_read("load_lineage_sync", run_head_segments, expected_run_head_read_stmts, [&] {
                    const auto lin = store.load_lineage_sync(kOwner, first.run_lineage->lineage_id());
                    ASSERT_TRUE(lin.has_value());
                    EXPECT_EQ(lin->id(), last.run_lineage->id());
                });
            }
            measure_kept_head_read("load_child_relation_head_sync", run_head_segments, expected_run_head_read_stmts, [&] {
                const auto rh = store.load_child_relation_head_sync(kOwner, "run-budget-b");
                ASSERT_TRUE(rh.has_value());
                EXPECT_EQ(rh->epoch(), 1U);
            });
        }
    }
}

void copy_sqlite_database(sqlite3* target, sqlite3* source) {
    ASSERT_NE(target, nullptr);
    ASSERT_NE(source, nullptr);
    sqlite3_backup* const backup = sqlite3_backup_init(target, "main", source, "main");
    ASSERT_NE(backup, nullptr) << sqlite3_errmsg(target);
    const int step_rc   = sqlite3_backup_step(backup, -1);
    const int finish_rc = sqlite3_backup_finish(backup);
    ASSERT_EQ(step_rc, SQLITE_DONE) << sqlite3_errmsg(target);
    ASSERT_EQ(finish_rc, SQLITE_OK) << sqlite3_errmsg(target);
}

TEST(SqliteV3KeptKeyIdentity, KeptEntryAtMatchingSequenceWithDifferentHeadOrFramePositionIsNeverUsed) {
    auto key_test_options = []() {
        auto opts                  = uncached_v3_options();
        opts.own_head_hint_capacity = 0;
        return opts;
    };

    const auto build_chain = [](const std::string& run_id, std::int64_t t1, bool with_lineage) {
        std::vector<ProgramTransitionPublication> chain;
        auto first = mv3::first_pub(run_id, mv3::solo_budget(), t1);
        if (with_lineage) {
            mv3::attach_initial_lineage(first);
        }
        chain.push_back(std::move(first));
        for (std::uint64_t seq = 2; seq <= 4; ++seq) {
            chain.push_back(build_step_publication(run_id, chain.back(), seq, with_lineage));
        }
        return chain;
    };

    const auto publish_chain = [](SQLiteProgramTransitionStore&                   store,
                                  const std::vector<ProgramTransitionPublication>& chain) {
        std::string expected;
        for (const auto& pub : chain) {
            ASSERT_EQ(store.compare_publish_sync(kOwner, expected, 1, pub),
                      ProgramTransitionPublishResult::Published);
            expected = pub.journal_record.id;
        }
    };

    // 1. Same stream, sequence, profile, and frame index, different head_id: head read and direct write build cold.
    {
        const neograph::graph::test_support::UniqueTempDir branch_dir("neograph-sqlite-kept-key-branch-");
        const neograph::graph::test_support::UniqueTempDir reader_dir("neograph-sqlite-kept-key-reader-");
        const neograph::graph::test_support::UniqueTempDir writer_dir("neograph-sqlite-kept-key-writer-");
        const neograph::graph::test_support::UniqueTempDir control_dir("neograph-sqlite-kept-key-ctrl-");
        const std::string                                  branch_path  = branch_dir.file("store.db");
        const std::string                                  reader_path  = reader_dir.file("store.db");
        const std::string                                  writer_path  = writer_dir.file("store.db");
        const std::string                                  control_path = control_dir.file("store.db");
        const ShadowHookGuard                              branch_guard(branch_path);
        const ShadowHookGuard                              reader_guard(reader_path);
        const ShadowHookGuard                              writer_guard(writer_path);
        const ShadowHookGuard                              control_guard(control_path);

        for (const std::string* path : {&branch_path, &reader_path, &writer_path, &control_path}) {
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                *path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
        }

        SQLiteProgramTransitionStore branch_store(branch_path, key_test_options());
        SQLiteProgramTransitionStore reader_store(reader_path, key_test_options());
        SQLiteProgramTransitionStore writer_store(writer_path, key_test_options());
        SQLiteProgramTransitionStore control_store(control_path, key_test_options());

        const std::string run_id = "run-key-id";
        const auto        a      = build_chain(run_id, 10, true);
        const auto        b      = build_chain(run_id, 11, true);
        ASSERT_NE(a.back().journal_record.id, b.back().journal_record.id);
        ASSERT_NE(a.back().run_lineage->id(), b.back().run_lineage->id());

        publish_chain(branch_store, b);
        publish_chain(control_store, b);
        publish_chain(reader_store, a);
        publish_chain(writer_store, a);

        sqlite3* const branch_db  = SqliteStoreShadowAccess::database_handle(branch_store);
        sqlite3* const reader_db  = SqliteStoreShadowAccess::database_handle(reader_store);
        sqlite3* const writer_db  = SqliteStoreShadowAccess::database_handle(writer_store);
        sqlite3* const control_db = SqliteStoreShadowAccess::database_handle(control_store);

        copy_sqlite_database(reader_db, branch_db);
        ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(reader_db),
                  test_reads_helper::describe_sqlite_v3_layout(branch_db));
        {
            const auto before = SqliteStoreShadowAccess::scope_stats(reader_store);
            const auto loaded = reader_store.load_sync(kOwner, run_id);
            const auto delta  = delta_of(before, SqliteStoreShadowAccess::scope_stats(reader_store));
            ASSERT_TRUE(loaded.has_value());
            EXPECT_EQ(loaded->id(), b.back().run_record.id());
            EXPECT_EQ(delta.kept, 0U);
            EXPECT_EQ(delta.cold, 2U);
            EXPECT_GT(delta.checks, 0U);
        }

        copy_sqlite_database(writer_db, branch_db);
        ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(writer_db),
                  test_reads_helper::describe_sqlite_v3_layout(control_db));
        {
            const auto b5     = build_step_publication(run_id, b.back(), 5, true);
            const auto before = SqliteStoreShadowAccess::scope_stats(writer_store);
            ASSERT_EQ(writer_store.compare_publish_sync(kOwner, b.back().journal_record.id, 1, b5),
                      ProgramTransitionPublishResult::Published);
            const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(writer_store));
            ASSERT_EQ(control_store.compare_publish_sync(kOwner, b.back().journal_record.id, 1, b5),
                      ProgramTransitionPublishResult::Published);
            EXPECT_EQ(delta.kept, 0U);
            EXPECT_GE(delta.cold, 2U);
            EXPECT_GT(delta.checks, 0U);
            ASSERT_EQ(test_reads_helper::describe_sqlite_v3_layout(writer_db),
                      test_reads_helper::describe_sqlite_v3_layout(control_db));
            writer_store.verify_stored_history_sync(kOwner, run_id);
        }
    }

    // 2. Same stream, sequence, head_id, and frame index, different profile_id: head read and write build cold.
    {
        const neograph::graph::test_support::UniqueTempDir alt_dir("neograph-sqlite-kept-key-alt-");
        const neograph::graph::test_support::UniqueTempDir reader_dir("neograph-sqlite-kept-key-pr-");
        const neograph::graph::test_support::UniqueTempDir writer_dir("neograph-sqlite-kept-key-pw-");
        const std::string                                  alt_path        = alt_dir.file("store.db");
        const std::string                                  prof_read_path  = reader_dir.file("store.db");
        const std::string                                  prof_write_path = writer_dir.file("store.db");
        const ShadowHookGuard                              alt_guard(alt_path);
        const ShadowHookGuard                              reader_guard(prof_read_path);
        const ShadowHookGuard                              writer_guard(prof_write_path);

        {
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                alt_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(8); });
            SQLiteProgramTransitionStore seed_profile(alt_path, key_test_options());
        }
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            alt_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
        SQLiteProgramTransitionStore alt_store(alt_path, key_test_options());

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            prof_read_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(8); });
        SQLiteProgramTransitionStore prof_reader(prof_read_path, key_test_options());

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            prof_write_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(8); });
        SQLiteProgramTransitionStore prof_writer(prof_write_path, key_test_options());

        const std::string run_id = "run-key-prof";
        const auto        s1     = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        const auto        s2     = build_step_publication(run_id, s1, 2, false);
        const auto        s3     = build_step_publication(run_id, s2, 3, false);

        for (SQLiteProgramTransitionStore* s : {&alt_store, &prof_reader, &prof_writer}) {
            ASSERT_EQ(s->compare_publish_sync(kOwner, {}, 1, s1), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(s->compare_publish_sync(kOwner, s1.journal_record.id, 1, s2),
                      ProgramTransitionPublishResult::Published);
        }

        // The files are replaced through connections of their own: a store's own connection is not a writer the store
        // supports (its header), and a kept head content is used without comparing the stored header's profile.
        sqlite3* const alt_db = SqliteStoreShadowAccess::database_handle(alt_store);
        for (const std::string* target_path : {&prof_read_path, &prof_write_path}) {
            sqlite3* target = nullptr;
            ASSERT_EQ(sqlite3_open_v2(target_path->c_str(), &target, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                      nullptr),
                      SQLITE_OK);
            sqlite3_busy_timeout(target, 30000);
            copy_sqlite_database(target, alt_db);
            sqlite3_close(target);
        }

        {
            const auto before = SqliteStoreShadowAccess::scope_stats(prof_reader);
            const auto loaded = prof_reader.load_sync(kOwner, run_id);
            const auto delta  = delta_of(before, SqliteStoreShadowAccess::scope_stats(prof_reader));
            ASSERT_TRUE(loaded.has_value());
            EXPECT_EQ(loaded->id(), s2.run_record.id());
            EXPECT_EQ(delta.kept, 0U);
            EXPECT_EQ(delta.cold, 1U);
            EXPECT_GT(delta.checks, 0U);
        }
        {
            const auto before = SqliteStoreShadowAccess::scope_stats(prof_writer);
            ASSERT_EQ(prof_writer.compare_publish_sync(kOwner, s2.journal_record.id, 1, s3),
                      ProgramTransitionPublishResult::Published);
            const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(prof_writer));
            EXPECT_EQ(delta.kept, 0U);
            EXPECT_GE(delta.cold, 1U);
            EXPECT_GT(delta.checks, 0U);
            prof_writer.verify_stored_history_sync(kOwner, run_id);
        }
    }

    // 3. Indexed read at sequence 1 while ref sits at sequence 2 and store holds stale entry at sequence 1.
    {
        const neograph::graph::test_support::UniqueTempDir gen_a_dir("neograph-sqlite-kept-key-ga-");
        const neograph::graph::test_support::UniqueTempDir gen_b_dir("neograph-sqlite-kept-key-gb-");
        const std::string                                  gen_a_path = gen_a_dir.file("store.db");
        const std::string                                  gen_b_path = gen_b_dir.file("store.db");
        const ShadowHookGuard                              gen_a_guard(gen_a_path);
        const ShadowHookGuard                              gen_b_guard(gen_b_path);

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            gen_a_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
        SQLiteProgramTransitionStore gen_store(gen_a_path, key_test_options());

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            gen_b_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
        SQLiteProgramTransitionStore gen_branch(gen_b_path, key_test_options());

        const std::string run_id = "run-key-gen";
        auto              g_a1   = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(g_a1);
        ASSERT_EQ(gen_store.compare_publish_sync(kOwner, {}, 1, g_a1), ProgramTransitionPublishResult::Published);

        auto g_b1 = mv3::first_pub(run_id, mv3::solo_budget(), 11);
        mv3::attach_initial_lineage(g_b1);
        ASSERT_NE(g_b1.journal_record.id, g_a1.journal_record.id);
        const auto g_b2 = build_step_publication(run_id, g_b1, 2, true);
        ASSERT_EQ(gen_branch.compare_publish_sync(kOwner, {}, 1, g_b1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(gen_branch.compare_publish_sync(kOwner, g_b1.journal_record.id, 1, g_b2),
                  ProgramTransitionPublishResult::Published);

        copy_sqlite_database(SqliteStoreShadowAccess::database_handle(gen_store),
                             SqliteStoreShadowAccess::database_handle(gen_branch));
        {
            const auto before = SqliteStoreShadowAccess::scope_stats(gen_store);
            const auto loaded = gen_store.load_generation_initial_publication_sync(
                kOwner, g_b1.run_lineage->lineage_id(), 1);
            const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(gen_store));
            ASSERT_TRUE(loaded.has_value());
            EXPECT_EQ(loaded->journal_record.id, g_b1.journal_record.id);
            EXPECT_EQ(delta.kept, 0U);
            EXPECT_GE(delta.cold, 1U);
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Revision 2 (R1): read snapshot, verified-only keeping, carried-through ref, and uncommitted write guard
// ---------------------------------------------------------------------------------------------------------------------

void exec_sql_text(sqlite3* db, std::string_view sql) {
    char*             err = nullptr;
    const std::string copy(sql);
    if (sqlite3_exec(db, copy.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
        const std::string msg = err ? err : sqlite3_errmsg(db);
        sqlite3_free(err);
        throw std::runtime_error("sqlite3_exec failed: " + msg);
    }
}

class SecondRefReadTamperLayout final : public mv3::V3LayoutSource {
public:
    explicit SecondRefReadTamperLayout(const SqliteLayoutSource& inner) noexcept : inner_(inner) {}

    [[nodiscard]] std::uint64_t                serial() const noexcept override { return inner_.serial(); }
    [[nodiscard]] bool                         has_external_writers() const noexcept override {
        return inner_.has_external_writers();
    }
    [[nodiscard]] std::optional<std::uint64_t> data_version() const override { return inner_.data_version(); }

    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const override {
        return inner_.find_owner(owner_scope);
    }
    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t owner, std::string_view run_id) const override {
        return inner_.find_run(owner, run_id);
    }
    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t owner,
                                                            std::string_view lineage_id) const override {
        return inner_.find_lineage(owner, lineage_id);
    }
    [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run_ordinal) const override {
        return inner_.run_owner(run_ordinal);
    }
    [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage_ordinal) const override {
        return inner_.lineage_owner(lineage_ordinal);
    }
    [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t run_ordinal) const override {
        return inner_.run_lineage(run_ordinal);
    }
    [[nodiscard]] bool has_owner(std::uint64_t owner_ordinal) const override {
        return inner_.has_owner(owner_ordinal);
    }
    [[nodiscard]] std::uint64_t next_ordinal(mv3::OrdinalSpace space) const override {
        return inner_.next_ordinal(space);
    }

    [[nodiscard]] std::optional<mv3::RunRef> run_ref(std::uint64_t run_ordinal) const override {
        ++run_ref_calls;
        auto r = inner_.run_ref(run_ordinal);
        if (run_ref_calls > 1 && r.has_value()) {
            r->head_id = mv3::digest('e');
        }
        return r;
    }
    [[nodiscard]] std::optional<mv3::RelationRef> relation_ref(mv3::RelationSubject subject) const override {
        ++relation_ref_calls;
        auto r = inner_.relation_ref(subject);
        if (relation_ref_calls > 1 && r.has_value()) {
            r->head_id = mv3::digest('e');
        }
        return r;
    }
    [[nodiscard]] std::optional<mv3::LineageRef> lineage_ref(std::uint64_t lineage_ordinal) const override {
        ++lineage_ref_calls;
        auto r = inner_.lineage_ref(lineage_ordinal);
        if (lineage_ref_calls > 1 && r.has_value()) {
            r->head_id = mv3::digest('e');
        }
        return r;
    }

    [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t owner, std::uint64_t run,
                                                                 std::string_view effect_id_digest) const override {
        return inner_.effect_id_segment(owner, run, effect_id_digest);
    }
    [[nodiscard]] std::optional<std::uint64_t> capsule_segment(std::uint64_t owner, std::uint64_t source_run,
                                                               std::string_view lineage_head_digest) const override {
        return inner_.capsule_segment(owner, source_run, lineage_head_digest);
    }
    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(
        std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest) const override {
        return inner_.synthesis_head_segment(owner, run, head_id_digest);
    }
    [[nodiscard]] std::optional<mv3::GenerationLocator> generation(std::uint64_t owner, std::uint64_t lineage,
                                                                   std::uint64_t generation_ordinal) const override {
        return inner_.generation(owner, lineage, generation_ordinal);
    }
    [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t owner, mv3::RelationSubject parent,
                                                             std::uint64_t child_run) const override {
        return inner_.child_segment(owner, parent, child_run);
    }
    [[nodiscard]] bool has_child_row(std::uint64_t owner, mv3::RelationSubject parent, std::uint64_t child_run,
                                     std::uint64_t relation_segment_sequence) const override {
        return inner_.has_child_row(owner, parent, child_run, relation_segment_sequence);
    }
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> children_of(
        std::uint64_t owner, mv3::RelationSubject parent) const override {
        return inner_.children_of(owner, parent);
    }
    [[nodiscard]] std::optional<mv3::StoredSegmentColumns> segment_columns(
        const rv3::SegmentKey& key) const override {
        return inner_.segment_columns(key);
    }
    [[nodiscard]] std::optional<std::uint64_t> head_sequence(rv3::StreamKind kind,
                                                             std::uint64_t subject) const override {
        return inner_.head_sequence(kind, subject);
    }
    [[nodiscard]] std::optional<rv3::StreamHead> head(rv3::StreamKind kind,
                                                      std::uint64_t subject) const override {
        return inner_.head(kind, subject);
    }
    [[nodiscard]] std::unique_ptr<rv3::SegmentSource> open_write_source(
        std::span<const mv3::StreamId> streams) const override {
        return inner_.open_write_source(streams);
    }
    [[nodiscard]] std::unique_ptr<rv3::SegmentSource> open_point_read_source(
        const rv3::SegmentKey& target) const override {
        return inner_.open_point_read_source(target);
    }
    [[nodiscard]] std::unique_ptr<rv3::SegmentSource> open_replay_source(mv3::StreamId stream) const override {
        return inner_.open_replay_source(stream);
    }
    [[nodiscard]] std::optional<mv3::SharedBlobRow> find_shared_blob(std::uint64_t    owner_ordinal,
                                                                     std::string_view digest) const override {
        return inner_.find_shared_blob(owner_ordinal, digest);
    }
    [[nodiscard]] bool has_segment_blob_edge(std::uint64_t    owner_ordinal,
                                             rv3::StreamKind  src_stream_kind,
                                             std::uint64_t    src_subject_ordinal,
                                             std::uint64_t    src_sequence,
                                             std::string_view blob_digest) const override {
        return inner_.has_segment_blob_edge(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence,
                                            blob_digest);
    }

    mutable int run_ref_calls      = 0;
    mutable int relation_ref_calls = 0;
    mutable int lineage_ref_calls  = 0;

private:
    const SqliteLayoutSource& inner_;
};

class EmptySqliteV2ReadBackend final : public SqliteV2ReadBackend {
public:
    std::optional<ProgramRunPublicationHead> run_publication_head(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramCommandPublicationHead> command_publication_head(std::string_view,
                                                                          std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramRunRecord> run(std::string_view, std::string_view) const override { return std::nullopt; }
    std::optional<ProgramJournalRecord> latest(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::vector<ProgramEvent> events(std::string_view, std::string_view, std::uint64_t) const override { return {}; }
    std::vector<ProgramEffectOutboxEntry> effects(std::string_view, std::string_view, std::uint64_t) const override {
        return {};
    }
    std::vector<ProgramJavaScriptCommandJournalEntry> javascript_commands(std::string_view, std::string_view,
                                                                          std::uint64_t) const override {
        return {};
    }
    std::vector<ProgramContextPublication> context_publications(std::string_view, std::string_view,
                                                                std::uint64_t) const override {
        return {};
    }
    std::vector<ProgramChildSynthesisRecord> child_syntheses(std::string_view, std::string_view) const override {
        return {};
    }
    std::vector<HookOutboxEntry> hook_outbox_entries(std::string_view, std::string_view) const override { return {}; }
    void verify_stored_history(std::string_view, std::string_view) const override {}
    std::optional<MigrationPlan> migration_plan(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramRunLineage> lineage(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::optional<std::string> run_lineage_id(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramRunLineage> run_lineage(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramRunLineage> lineage_head(std::string_view, std::string_view,
                                                  std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramRunGeneration> generation(std::string_view, std::string_view, std::uint64_t) const override {
        return std::nullopt;
    }
    std::optional<ProgramTransitionPublication> generation_initial_publication(std::string_view, std::string_view,
                                                                               std::uint64_t) const override {
        return std::nullopt;
    }
    std::optional<GraphMigrationCapsule> graph_migration_capsule(std::string_view, std::string_view,
                                                                 std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramExecutionLease> execution_lease(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramChildRelationHead> child_relation_head(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramChildRelation> child_relation(std::string_view, std::string_view,
                                                       std::string_view) const override {
        return std::nullopt;
    }
    std::vector<ProgramChildRelation> child_relations(std::string_view, std::string_view, bool) const override {
        return {};
    }
};

class EmptyTransitionReads final : public tr::TransitionReads {
public:
    std::optional<GraphMigrationCapsule> graph_migration_capsule(std::string_view, std::string_view) override {
        return std::nullopt;
    }
    bool effect_id_published(std::string_view, std::string_view) override { return false; }
    tr::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(std::string_view) override {
        return tr::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>(
            std::vector<ProgramJavaScriptCommandJournalEntry>{});
    }
    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view) override {
        return std::nullopt;
    }
    std::optional<ProgramRunRecord> run_record(std::string_view, Lock) override { return std::nullopt; }
    std::optional<ProgramRunLineage> lineage_head(std::string_view, Lock) override { return std::nullopt; }
    std::optional<ProgramRunGeneration> generation(std::string_view, std::uint64_t) override { return std::nullopt; }
    std::optional<std::string> run_lineage_id(std::string_view) override { return std::nullopt; }
    tr::Borrowed<std::vector<ProgramContextPublication>> context_history(std::string_view) override {
        return tr::Borrowed<std::vector<ProgramContextPublication>>(std::vector<ProgramContextPublication>{});
    }
    tr::Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(std::string_view) override {
        return tr::Borrowed<std::vector<ProgramChildSynthesisRecord>>(std::vector<ProgramChildSynthesisRecord>{});
    }
    tr::Borrowed<std::vector<HookOutboxEntry>> hook_heads(std::string_view, const ProgramRunRecord&) override {
        return tr::Borrowed<std::vector<HookOutboxEntry>>(std::vector<HookOutboxEntry>{});
    }
    std::optional<ProgramJournalRecord> journal_record(std::string_view, Lock) override { return std::nullopt; }
    std::optional<ProgramChildRelationHead> relation_head(std::string_view, Lock) override { return std::nullopt; }
    std::optional<ProgramChildRelation> relation_row(std::string_view, std::string_view, Lock) override {
        return std::nullopt;
    }
};

TEST(SqliteV3KeptReviewR1, Finding2AndCorruptHeadsNeverKeepOrEvictExistingEntries) {
    // 1. Reviewer's smallest test for finding 2.
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r1-f2-");
        const std::string                                  db_path = dir.file("store.db");
        SQLiteProgramTransitionStore                       store(db_path, default_v3_options());

        const auto first = mv3::first_pub("run-f2", mv3::solo_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
        exec_sql_text(SqliteStoreShadowAccess::database_handle(store),
                      "UPDATE run_ref SET head_id = '" + mv3::digest('f') + "';");

        SQLiteProgramTransitionStore store_r(db_path, default_v3_options());
        EXPECT_THROW((void)store_r.load_sync(kOwner, "run-f2"), mv3::StoredSegmentCorrupt);
        EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(store_r).empty());
        EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(store_r).kept_bytes, 0U);
    }

    // 2. Corrupt head leaves an already-populated, budget-bounded kept table unchanged across late failures.
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r1-corrupt-");
        const std::string                                  db_path = dir.file("store.db");
        const ShadowHookGuard                              guard(db_path);

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
        SQLiteProgramTransitionStore writer(db_path, default_v3_options());

        const std::string ok1_id = "run-ok-long-1";
        const std::string ok2_id = "run-ok-long-2";
        const auto        ok1_s1 = mv3::first_pub(ok1_id, mv3::solo_budget(), 10);
        const auto        ok1_s2 = mv3::interrupted_effect_pub(ok1_s1, 20);
        const auto        ok2_s1 = mv3::first_pub(ok2_id, mv3::solo_budget(), 10);
        const auto        ok2_s2 = mv3::interrupted_effect_pub(ok2_s1, 20);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, {}, 1, ok1_s1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, ok1_s1.journal_record.id, 1, ok1_s2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, {}, 1, ok2_s1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, ok2_s1.journal_record.id, 1, ok2_s2),
                  ProgramTransitionPublishResult::Published);

        const auto bad_ref_s1 = mv3::first_pub("run-bad-ref", mv3::solo_budget(), 10);
        const auto bad_ref_s2 = mv3::next_pub(bad_ref_s1, 20);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, {}, 1, bad_ref_s1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, bad_ref_s1.journal_record.id, 1, bad_ref_s2),
                  ProgramTransitionPublishResult::Published);

        const auto bad_eff_s1 = mv3::first_pub("run-bad-eff", mv3::solo_budget(), 10);
        const auto bad_eff_s2 = mv3::interrupted_effect_pub(bad_eff_s1, 20);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, {}, 1, bad_eff_s1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, bad_eff_s1.journal_record.id, 1, bad_eff_s2),
                  ProgramTransitionPublishResult::Published);

        const auto cmd_s1 = mv3::first_pub("run-cmd-bad", mv3::solo_budget(), 10);
        const auto cmd_s2 = mv3::next_pub(cmd_s1, 20);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, {}, 1, cmd_s1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, cmd_s1.journal_record.id, 1, cmd_s2),
                  ProgramTransitionPublishResult::Published);

        auto lin_s1 = mv3::first_pub("run-lin-bad", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(lin_s1);
        auto lin_s2 = mv3::next_pub(lin_s1, 20);
        mv3::attach_same_generation_lineage(lin_s2, *lin_s1.run_lineage);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, {}, 1, lin_s1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, lin_s1.journal_record.id, 1, lin_s2),
                  ProgramTransitionPublishResult::Published);
        const std::string bad_lin_id = lin_s1.run_lineage->lineage_id();

        const auto rel_p = mv3::first_pub("run-rel-bad", mv3::parent_budget(), 10);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, {}, 1, rel_p), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer.insert_child_relation_sync(
                      kOwner, "run-rel-bad", 1,
                      mv3::child_record("kid-1", mv3::leaf_grant(), "run-rel-bad", 1, ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(writer.insert_child_relation_sync(
                      kOwner, "run-rel-bad", 1,
                      mv3::child_record("kid-2", mv3::leaf_grant(), "run-rel-bad", 1, ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);

        std::size_t budget = 0;
        {
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
            SQLiteProgramTransitionStore probe(db_path, uncached_v3_options());
            ASSERT_TRUE(probe.load_sync(kOwner, ok1_id).has_value());
            ASSERT_TRUE(probe.load_sync(kOwner, ok2_id).has_value());
            budget = SqliteStoreShadowAccess::scope_stats(probe).kept_bytes;
            ASSERT_GT(budget, 0U);
        }

        sqlite3* const             db = SqliteStoreShadowAccess::database_handle(writer);
        const SqliteLayoutSource   src(db, 1);
        const auto                 owner_ord   = src.find_owner(kOwner);
        ASSERT_TRUE(owner_ord.has_value());
        const auto bad_ref_ord = src.find_run(*owner_ord, "run-bad-ref");
        const auto bad_eff_ord = src.find_run(*owner_ord, "run-bad-eff");
        const auto bad_cmd_ord = src.find_run(*owner_ord, "run-cmd-bad");
        const auto bad_lin_ord = src.find_lineage(*owner_ord, bad_lin_id);
        const auto bad_rel_ord = src.find_run(*owner_ord, "run-rel-bad");
        const auto ok1_ord     = src.find_run(*owner_ord, ok1_id);
        ASSERT_TRUE(bad_ref_ord && bad_eff_ord && bad_cmd_ord && bad_lin_ord && bad_rel_ord && ok1_ord);

        exec_sql_text(db, "UPDATE run_ref SET head_id = '" + mv3::digest('e') +
                              "' WHERE owner_ordinal = " + std::to_string(*owner_ord) +
                              " AND run_ordinal = " + std::to_string(*bad_ref_ord) + ";");
        exec_sql_text(db, "DELETE FROM effect_id_index WHERE owner_ordinal = " + std::to_string(*owner_ord) +
                              " AND run_ordinal = " + std::to_string(*bad_eff_ord) + ";");
        exec_sql_text(db, "UPDATE run_ref SET latest_command_sequence = 1 WHERE owner_ordinal = " +
                              std::to_string(*owner_ord) + " AND run_ordinal = " + std::to_string(*bad_cmd_ord) + ";");
        exec_sql_text(db, "UPDATE lineage_ref SET head_id = '" + mv3::digest('e') +
                              "' WHERE owner_ordinal = " + std::to_string(*owner_ord) +
                              " AND lineage_ordinal = " + std::to_string(*bad_lin_ord) + ";");
        exec_sql_text(db, "UPDATE relation_ref SET head_id = '" + mv3::digest('e') +
                              "' WHERE owner_ordinal = " + std::to_string(*owner_ord) +
                              " AND parent_run_ordinal = " + std::to_string(*bad_rel_ord) + ";");

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path, [budget](rv3::Configuration& cfg) {
                cfg = config_with_budget(2, static_cast<std::int64_t>(budget));
            });
        SQLiteProgramTransitionStore reader(db_path, uncached_v3_options());
        ASSERT_TRUE(reader.load_sync(kOwner, ok1_id).has_value());
        ASSERT_TRUE(reader.load_sync(kOwner, ok2_id).has_value());
        const auto kept_before  = SqliteStoreShadowAccess::kept_streams(reader);
        const auto stats_before = SqliteStoreShadowAccess::scope_stats(reader);
        ASSERT_EQ(kept_before.size(), 2U);
        ASSERT_EQ(stats_before.kept_bytes, budget);
        ASSERT_EQ(stats_before.evicted, 0U);

        const auto check_unchanged = [&](std::string_view label) {
            expect_same_kept_table(kept_before, SqliteStoreShadowAccess::kept_streams(reader), label);
            EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(reader).evicted, stats_before.evicted) << label;
        };

        EXPECT_THROW((void)reader.load_sync(kOwner, "run-bad-ref"), mv3::StoredSegmentCorrupt);
        check_unchanged("bad run ref head_id");
        EXPECT_THROW((void)reader.load_sync(kOwner, "run-bad-eff"), mv3::StoredSegmentCorrupt);
        check_unchanged("missing effect index row");
        EXPECT_THROW((void)reader.load_command_publication_head_sync(kOwner, "run-cmd-bad"),
                     mv3::StoredSegmentCorrupt);
        check_unchanged("late command column failure on load_command_publication_head_sync");
        EXPECT_THROW((void)reader.load_lineage_sync(kOwner, bad_lin_id), mv3::StoredSegmentCorrupt);
        check_unchanged("bad lineage ref head_id");
        EXPECT_THROW((void)reader.load_child_relation_head_sync(kOwner, "run-rel-bad"), mv3::StoredSegmentCorrupt);
        check_unchanged("bad relation ref head_id");

        // Failing a warm LRU hit later in build_run_segment_content must not reorder LRU or remove/add entries.
        exec_sql_text(db, "DELETE FROM effect_id_index WHERE owner_ordinal = " + std::to_string(*owner_ord) +
                              " AND run_ordinal = " + std::to_string(*ok1_ord) + ";");
        EXPECT_THROW((void)reader.load_sync(kOwner, ok1_id), mv3::StoredSegmentCorrupt);
        check_unchanged("warm hit failing late check preserves LRU order");
    }

    // 3. Carried-through ref: cold head reads read the ref once and keep under that exact ref.
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r1-carry-ref-");
        const std::string                                  db_path = dir.file("store.db");
        const ShadowHookGuard                              guard(db_path);

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
        SQLiteProgramTransitionStore store(db_path, default_v3_options());

        const std::string run_id = "run-carry";
        auto              s1     = mv3::first_pub(run_id, mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(s1);
        auto s2 = build_step_publication(run_id, s1, 2, true);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, s1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(kOwner, s1.journal_record.id, 1, s2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.insert_child_relation_sync(
                      kOwner, run_id, 1,
                      mv3::child_record("kid-carry", mv3::leaf_grant(), run_id, 1, ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
        const auto rel_head = store.load_child_relation_head_sync(kOwner, run_id);
        ASSERT_TRUE(rel_head.has_value());

        sqlite3* const             db = SqliteStoreShadowAccess::database_handle(store);
        SqliteV3Codec              codec(db, mv3::config_with_k(2), false);
        const SqliteLayoutSource   src(db, 1);
        SecondRefReadTamperLayout  tamper(src);
        const mv3::V3Reader        reader(codec.env(), tamper);

        const auto reset_tamper_counts = [&]() noexcept {
            tamper.run_ref_calls      = 0;
            tamper.lineage_ref_calls  = 0;
            tamper.relation_ref_calls = 0;
        };

        reset_tamper_counts();
        const auto loaded_run = reader.run(kOwner, run_id);
        ASSERT_TRUE(loaded_run.has_value());
        EXPECT_EQ(loaded_run->id(), s2.run_record.id());
        EXPECT_EQ(tamper.run_ref_calls, 1);
        EXPECT_LE(tamper.lineage_ref_calls, 1);

        reset_tamper_counts();
        const auto loaded_lin = reader.lineage(kOwner, s2.run_lineage->lineage_id());
        ASSERT_TRUE(loaded_lin.has_value());
        EXPECT_EQ(loaded_lin->id(), s2.run_lineage->id());
        EXPECT_EQ(tamper.lineage_ref_calls, 1);

        reset_tamper_counts();
        const auto loaded_rel = reader.child_relation_head(kOwner, run_id);
        ASSERT_TRUE(loaded_rel.has_value());
        EXPECT_EQ(loaded_rel->id(), rel_head->id());
        EXPECT_EQ(tamper.relation_ref_calls, 1);
        EXPECT_LE(tamper.run_ref_calls, 1);

        const auto kept = codec.kept_streams();
        ASSERT_EQ(kept.size(), 3U);
        for (const auto& entry : kept) {
            EXPECT_NE(entry.head_id, mv3::digest('e'));
        }
    }
}

TEST(SqliteV3KeptReviewR1, Finding6aConcurrentLineageAdoptionDuringLatestSyncSeesSingleSnapshot) {
    for (const bool zero_budget : {true, false}) {
        for (const std::size_t trigger_on : {std::size_t{1}, std::size_t{2}, std::size_t{3}, std::size_t{4}}) {
            SCOPED_TRACE("zero_budget=" + std::string(zero_budget ? "true" : "false") +
                         " trigger_on=" + std::to_string(trigger_on));
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r1-f6a-");
            const std::string                                  db_path = dir.file("store.db");
            const ShadowHookGuard                              guard(db_path);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [zero_budget](rv3::Configuration& cfg) {
                    cfg = zero_budget ? config_with_budget(2, 0) : mv3::config_with_k(2);
                });
            SQLiteProgramTransitionStore store_a(db_path, uncached_v3_options());
            SQLiteProgramTransitionStore store_b(db_path, default_v3_options());

            const std::string run_id = "run-f6a";
            const auto        first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
            ASSERT_EQ(store_a.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(store_a.compare_publish_takeover_sync(kOwner, run_id, first.journal_record.id, 1),
                      ProgramTransitionPublishResult::Published);

            const auto taken_run = store_a.load_sync(kOwner, run_id);
            const auto taken_j   = store_a.latest_sync(kOwner, run_id);
            ASSERT_TRUE(taken_run.has_value());
            ASSERT_TRUE(taken_j.has_value());
            auto adopted = mv3::next_pub(ProgramTransitionPublication{*taken_run, *taken_j, {}, {}}, 30);
            mv3::attach_initial_lineage(adopted);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [zero_budget](rv3::Configuration& cfg) {
                    cfg = zero_budget ? config_with_budget(2, 0) : mv3::config_with_k(2);
                });
            SQLiteProgramTransitionStore reader(db_path, uncached_v3_options());

            std::size_t obs_count             = 0;
            bool        committed_during_read = false;
            bool        saw_in_transaction    = false;
            SqliteStoreShadowAccess::set_lock_order_observer(
                reader, [&](const SqliteStoreShadowAccess::LockedRefObservation& obs) {
                    if (obs.kind != SqliteStoreShadowAccess::LockedRefKind::Run || obs.key != run_id) {
                        return;
                    }
                    ++obs_count;
                    if (obs.in_transaction) {
                        saw_in_transaction = true;
                    }
                    if (obs_count == trigger_on && !committed_during_read) {
                        committed_during_read = true;
                        EXPECT_EQ(store_b.compare_publish_sync(kOwner, taken_j->id, 2, adopted),
                                  ProgramTransitionPublishResult::Published);
                    }
                });

            const auto j = reader.latest_sync(kOwner, run_id);
            SqliteStoreShadowAccess::clear_lock_order_observer(reader);
            ASSERT_TRUE(j.has_value());
            EXPECT_EQ(j->id, taken_j->id);
            EXPECT_EQ(j->sequence, 2U);
            if (trigger_on == 1) {
                EXPECT_GE(obs_count, 1U);
                EXPECT_TRUE(committed_during_read);
                EXPECT_TRUE(saw_in_transaction);
                const auto after = reader.latest_sync(kOwner, run_id);
                ASSERT_TRUE(after.has_value());
                EXPECT_EQ(after->id, adopted.journal_record.id);
                EXPECT_EQ(after->sequence, 3U);
            }
        }
    }
}

TEST(SqliteV3KeptReviewR1, Finding9UncommittedWriteTransactionReadersNeverKeep) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r1-f9-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              guard(db_path);

    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
    SQLiteProgramTransitionStore store(db_path, default_v3_options());

    const std::string parent = "par-f9";
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub(parent, mv3::parent_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    const auto store_kept_before = SqliteStoreShadowAccess::kept_streams(store);
    ASSERT_EQ(store_kept_before.size(), 1U);

    sqlite3* const        db = SqliteStoreShadowAccess::database_handle(store);
    SqliteV3Codec         codec(db, mv3::config_with_k(2), true);
    SqliteLayoutSource    source(db, 1);
    EmptySqliteV2ReadBackend v2_backend;
    EmptyTransitionReads  v2_reads;
    ASSERT_TRUE(codec.kept_streams().empty());

    const auto child = mv3::child_record("kid-f9", mv3::leaf_grant(), parent, 1, ProgramChildState::Publishing);

    {
        SqlTransactionGuard tx(db);
        SqliteMixedReads    plan_reads(db, kOwner, v2_reads, codec, source, nullptr, false, false);
        const auto          rel_plan = tr::plan_relation_insert(plan_reads, kOwner, parent, 1, child, false);
        ASSERT_EQ(rel_plan.status, ProgramChildRelationStatus::Applied);

        SqliteStage          stage(db, source, 1);
        const mv3::WritePlan wp = mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) { return mv3::plan_v3_relation(stage, scoped_layout, codec.write_env(),
            mv3::RelationWrite{kOwner, *rel_plan.row, *rel_plan.head, std::nullopt, rel_plan.parent_read}); });
        mv3::apply_v3_write_plan(stage, wp);
        ASSERT_TRUE(commit_sqlite_stage(db, stage, {.manage_transaction = false}).ok());

        // Exact finding 9 scenario plus every reader constructor/overload inside an uncommitted write transaction.
        EXPECT_EQ(SqliteMixedReader(db, v2_backend, codec, source, nullptr, false)
                      .child_relations(kOwner, parent, false)
                      .size(),
                  1U);
        EXPECT_EQ(SqliteMixedReader(db, v2_backend, codec, source).child_relations(kOwner, parent, false).size(), 1U);
        EXPECT_TRUE(SqliteMixedReader(db, v2_backend, codec, source).child_relation_head(kOwner, parent).has_value());
        EXPECT_TRUE(SqliteMixedReader(db, v2_backend, codec, source).run(kOwner, parent).has_value());
        EXPECT_EQ(union_child_relations(v2_backend, codec, source, kOwner, parent, false).size(), 1U);
        EXPECT_TRUE(SqliteMixedReads(db, kOwner, v2_reads, codec, source)
                        .relation_head(parent, tr::TransitionReads::Lock::None)
                        .has_value());
        EXPECT_TRUE(mv3::V3Reader(codec.env(), source).child_relation_head(kOwner, parent).has_value());

        tx.rollback();
    }

    EXPECT_TRUE(codec.kept_streams().empty());
    EXPECT_EQ(codec.scope_stats().kept_bytes, 0U);

    // A transition reader constructed outside a write transaction also must not keep when called inside one.
    auto locked_reads = SqliteStoreShadowAccess::make_transition_reads(store, kOwner);
    {
        SqlTransactionGuard tx(db);
        SqliteMixedReads    plan_reads(db, kOwner, v2_reads, codec, source, nullptr, false, false);
        const auto          rel_plan = tr::plan_relation_insert(plan_reads, kOwner, parent, 1, child, false);
        ASSERT_EQ(rel_plan.status, ProgramChildRelationStatus::Applied);

        SqliteStage          stage(db, source, 1);
        const mv3::WritePlan wp = mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) { return mv3::plan_v3_relation(stage, scoped_layout, codec.write_env(),
            mv3::RelationWrite{kOwner, *rel_plan.row, *rel_plan.head, std::nullopt, rel_plan.parent_read}); });
        mv3::apply_v3_write_plan(stage, wp);
        ASSERT_TRUE(commit_sqlite_stage(db, stage, {.manage_transaction = false}).ok());

        EXPECT_TRUE(locked_reads->relation_head(parent, tr::TransitionReads::Lock::None).has_value());
        EXPECT_TRUE(locked_reads->relation_row(parent, "kid-f9", tr::TransitionReads::Lock::None).has_value());
        tx.rollback();
    }
    expect_same_kept_table(store_kept_before, SqliteStoreShadowAccess::kept_streams(store),
                           "LockedMixedTransitionReads inside uncommitted write tx");
}

TEST(SqliteV3KeptReviewR2, Finding1RestoreRelationAndRunStreamsRebuildColdAndWriteValidSegments) {
    mv3::ScopedSimulatedClock clock;

    const auto make_opts = [](SQLiteProgramTransitionStore::Options::JournalMode mode,
                              std::size_t                                      run_cache_cap = 0) {
        SQLiteProgramTransitionStore::Options opts = uncached_v3_options();
        opts.journal_mode                          = mode;
        opts.run_record_cache_capacity             = run_cache_cap;
        return opts;
    };

    const auto save_backup = [](SQLiteProgramTransitionStore& src, const fs::path& src_path,
                              const fs::path& backup_path, bool is_wal) {
        if (is_wal) {
            sqlite3* backup_db = nullptr;
            ASSERT_EQ(sqlite3_open_v2(backup_path.string().c_str(), &backup_db,
                                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr),
                      SQLITE_OK);
            copy_sqlite_database(backup_db, SqliteStoreShadowAccess::database_handle(src));
            sqlite3_close(backup_db);
        } else {
            fs::copy_file(src_path, backup_path, fs::copy_options::overwrite_existing);
        }
    };

    const auto restore_backup = [](SQLiteProgramTransitionStore& dst, const fs::path& dst_path,
                                 const fs::path& backup_path, bool is_wal) {
        if (is_wal) {
            sqlite3* backup_db = nullptr;
            ASSERT_EQ(sqlite3_open_v2(backup_path.string().c_str(), &backup_db,
                                      SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, nullptr),
                      SQLITE_OK);
            copy_sqlite_database(SqliteStoreShadowAccess::database_handle(dst), backup_db);
            sqlite3_close(backup_db);
        } else {
            fs::copy_file(backup_path, dst_path, fs::copy_options::overwrite_existing);
        }
    };

    for (const auto mode : {SQLiteProgramTransitionStore::Options::JournalMode::Rollback,
                            SQLiteProgramTransitionStore::Options::JournalMode::Wal}) {
        const bool is_wal = (mode == SQLiteProgramTransitionStore::Options::JournalMode::Wal);
        SCOPED_TRACE(is_wal ? "JournalMode::Wal" : "JournalMode::Rollback");

        // 1. Reviewer's restore scenario on a relation stream.
        {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r2-rel-");
            const neograph::graph::test_support::UniqueTempDir ctrl_dir("neograph-sqlite-r2-rel-ctrl-");
            const fs::path                                     db_path     = dir.path() / "store.db";
            const fs::path                                     backup_path = dir.path() / "backup.db";
            const fs::path                                     ctrl_path   = ctrl_dir.path() / "ctrl.db";
            const ShadowHookGuard                              guard_db(db_path.string());
            const ShadowHookGuard                              guard_ctrl(ctrl_path.string());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore store(db_path.string(), make_opts(mode));

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                ctrl_path.string(), [](rv3::Configuration& cfg) { cfg = config_with_budget(4, 0); });
            SQLiteProgramTransitionStore ctrl(ctrl_path.string(), make_opts(mode));

            const auto par_pub = mv3::first_pub("par-1", mv3::parent_budget(), 10);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, par_pub), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, par_pub), ProgramTransitionPublishResult::Published);

            save_backup(store, db_path, backup_path, is_wal);

            auto kid_a                 = mv3::child_record("kid-a", mv3::leaf_grant(), "par-1", 1,
                                                           ProgramChildState::Publishing);
            kid_a.invocation.trace_id  = "t-x";
            ASSERT_EQ(store.insert_child_relation_sync(kOwner, "par-1", 1, kid_a).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_FALSE(SqliteStoreShadowAccess::kept_streams(store).empty());

            // Restore backup and advance through a second connection store_b.
            if (!is_wal) {
                fs::copy_file(backup_path, db_path, fs::copy_options::overwrite_existing);
            }
            {
                SqliteStoreShadowAccess::set_next_open_configuration_hook(
                    db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
                SQLiteProgramTransitionStore store_b(db_path.string(), make_opts(mode));
                if (is_wal) {
                    restore_backup(store_b, db_path, backup_path, is_wal);
                }
                auto kid_b                = mv3::child_record("kid-b", mv3::leaf_grant(), "par-1", 1,
                                                            ProgramChildState::Publishing);
                kid_b.invocation.trace_id = "t-y";
                ASSERT_EQ(store_b.insert_child_relation_sync(kOwner, "par-1", 1, kid_b).status,
                          ProgramChildRelationStatus::Applied);
                ASSERT_EQ(ctrl.insert_child_relation_sync(kOwner, "par-1", 1, kid_b).status,
                          ProgramChildRelationStatus::Applied);
                if (!is_wal) {
                    const auto bump = mv3::first_pub("par-bump", mv3::solo_budget(), 11);
                    ASSERT_EQ(store_b.compare_publish_sync(kOwner, {}, 1, bump),
                              ProgramTransitionPublishResult::Published);
                    ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, bump),
                              ProgramTransitionPublishResult::Published);
                }
            }

            auto kid_c       = mv3::child_record("kid-c", mv3::leaf_grant(), "par-1", 1, ProgramChildState::Publishing);
            kid_c.invocation = kid_a.invocation;
            ASSERT_EQ(store.insert_child_relation_sync(kOwner, "par-1", 1, kid_c).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(ctrl.insert_child_relation_sync(kOwner, "par-1", 1, kid_c).status,
                      ProgramChildRelationStatus::Applied);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore fresh(db_path.string(), make_opts(mode));
            const auto                   loaded_c = fresh.load_child_relation_sync(kOwner, "par-1", "kid-c");
            ASSERT_TRUE(loaded_c.has_value());
            EXPECT_EQ(loaded_c->child_run_id(), "kid-c");
            EXPECT_EQ(loaded_c->child().invocation.trace_id, "t-x");
            const auto all_rows = fresh.load_child_relations_sync(kOwner, "par-1", false);
            ASSERT_EQ(all_rows.size(), 2U);
            EXPECT_EQ(all_rows[0].child_run_id(), "kid-b");
            EXPECT_EQ(all_rows[1].child_run_id(), "kid-c");

            EXPECT_EQ(test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(fresh)),
                      test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(ctrl)));
        }

        // 2a. Run-stream lease re-acquisition across restore (DuplicateEntry against stale kept first_segment).
        {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r2-run-lease-");
            const neograph::graph::test_support::UniqueTempDir ctrl_dir("neograph-sqlite-r2-run-lease-ctrl-");
            const fs::path                                     db_path     = dir.path() / "store.db";
            const fs::path                                     backup_path = dir.path() / "backup.db";
            const fs::path                                     ctrl_path   = ctrl_dir.path() / "ctrl.db";
            const ShadowHookGuard                              guard_db(db_path.string());
            const ShadowHookGuard                              guard_ctrl(ctrl_path.string());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore store(db_path.string(), make_opts(mode));

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                ctrl_path.string(), [](rv3::Configuration& cfg) { cfg = config_with_budget(4, 0); });
            SQLiteProgramTransitionStore ctrl(ctrl_path.string(), make_opts(mode));

            const auto seed = mv3::first_pub("run-seed", mv3::solo_budget(), 10);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, seed), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, seed), ProgramTransitionPublishResult::Published);

            save_backup(store, db_path, backup_path, is_wal);

            const auto start = mv3::with_run_data(mv3::first_pub("run-r2-lease", mv3::solo_budget(), 10),
                                                  [](ProgramRunRecordData& data) {
                                                      data.recorded_binding_set_fingerprint = mv3::digest('4');
                                                  });
            const auto lease1 = mv3::lease_for(start, mv3::digest('6'));
            auto       second = mv3::with_run_data(mv3::next_pub(start, 10),
                                                   [](ProgramRunRecordData& data) { data.event_sequence = 2; });
            second.events     = {mv3::make_event("run-r2-lease", 2, ProgramEventKind::Started,
                                                 ProgramStartedEvent{mv3::solo_budget()}, 10, 1)};
            const auto lease2 = mv3::lease_for(second, mv3::digest('6'));
            ASSERT_EQ(lease2.id(), lease1.id());

            ASSERT_EQ(store.compare_publish_execution_sync(kOwner, {}, 1, start, std::nullopt, lease1),
                      ProgramTransitionPublishResult::Published);

            if (!is_wal) {
                fs::copy_file(backup_path, db_path, fs::copy_options::overwrite_existing);
            }
            {
                SqliteStoreShadowAccess::set_next_open_configuration_hook(
                    db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
                SQLiteProgramTransitionStore store_b(db_path.string(), make_opts(mode));
                if (is_wal) {
                    restore_backup(store_b, db_path, backup_path, is_wal);
                }
                ASSERT_EQ(store_b.compare_publish_sync(kOwner, {}, 1, start),
                          ProgramTransitionPublishResult::Published);
                ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, start),
                          ProgramTransitionPublishResult::Published);
                if (!is_wal) {
                    const auto bump = mv3::first_pub("run-bump", mv3::solo_budget(), 11);
                    ASSERT_EQ(store_b.compare_publish_sync(kOwner, {}, 1, bump),
                              ProgramTransitionPublishResult::Published);
                    ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, bump),
                              ProgramTransitionPublishResult::Published);
                }
            }

            ASSERT_EQ(store.compare_publish_execution_sync(kOwner, start.journal_record.id, 1, second, std::nullopt,
                                                           lease2),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_execution_sync(kOwner, start.journal_record.id, 1, second, std::nullopt,
                                                          lease2),
                      ProgramTransitionPublishResult::Published);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore fresh(db_path.string(), make_opts(mode));
            EXPECT_TRUE(fresh.load_sync(kOwner, "run-r2-lease").has_value());
            const auto loaded_lease = fresh.load_execution_lease_sync(kOwner, "run-r2-lease");
            ASSERT_TRUE(loaded_lease.has_value());
            EXPECT_EQ(loaded_lease->id(), lease2.id());
            EXPECT_EQ(test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(fresh)),
                      test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(ctrl)));
        }

        // 2b. Run-stream RunInvocation idempotency_key collision across restore.
        {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r2-run-inv-");
            const neograph::graph::test_support::UniqueTempDir ctrl_dir("neograph-sqlite-r2-run-inv-ctrl-");
            const fs::path                                     db_path     = dir.path() / "store.db";
            const fs::path                                     backup_path = dir.path() / "backup.db";
            const fs::path                                     ctrl_path   = ctrl_dir.path() / "ctrl.db";
            const ShadowHookGuard                              guard_db(db_path.string());
            const ShadowHookGuard                              guard_ctrl(ctrl_path.string());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore store(db_path.string(), make_opts(mode));

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                ctrl_path.string(), [](rv3::Configuration& cfg) { cfg = config_with_budget(4, 0); });
            SQLiteProgramTransitionStore ctrl(ctrl_path.string(), make_opts(mode));

            const auto seed = mv3::first_pub("run-seed", mv3::solo_budget(), 10);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, seed), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, seed), ProgramTransitionPublishResult::Published);

            save_backup(store, db_path, backup_path, is_wal);

            const auto pub_a1 = mv3::first_pub("run-r2-inv", mv3::solo_budget(), 10);
            const auto pub_b1 = mv3::with_run_data(
                pub_a1, [](ProgramRunRecordData& d) { d.invocation.idempotency_key = "idem-branch-b"; });
            ASSERT_EQ(pub_a1.journal_record.id, pub_b1.journal_record.id);

            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, pub_a1), ProgramTransitionPublishResult::Published);

            if (!is_wal) {
                fs::copy_file(backup_path, db_path, fs::copy_options::overwrite_existing);
            }
            {
                SqliteStoreShadowAccess::set_next_open_configuration_hook(
                    db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
                SQLiteProgramTransitionStore store_b(db_path.string(), make_opts(mode));
                if (is_wal) {
                    restore_backup(store_b, db_path, backup_path, is_wal);
                }
                ASSERT_EQ(store_b.compare_publish_sync(kOwner, {}, 1, pub_b1),
                          ProgramTransitionPublishResult::Published);
                ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, pub_b1),
                          ProgramTransitionPublishResult::Published);
                if (!is_wal) {
                    const auto bump = mv3::first_pub("run-bump", mv3::solo_budget(), 11);
                    ASSERT_EQ(store_b.compare_publish_sync(kOwner, {}, 1, bump),
                              ProgramTransitionPublishResult::Published);
                    ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, bump),
                              ProgramTransitionPublishResult::Published);
                }
            }

            const auto pub_2 = mv3::next_pub(pub_b1, 20);
            ASSERT_EQ(store.compare_publish_sync(kOwner, pub_b1.journal_record.id, 1, pub_2),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_sync(kOwner, pub_b1.journal_record.id, 1, pub_2),
                      ProgramTransitionPublishResult::Published);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore fresh(db_path.string(), make_opts(mode));
            const auto                   loaded = fresh.load_sync(kOwner, "run-r2-inv");
            ASSERT_TRUE(loaded.has_value());
            EXPECT_EQ(loaded->invocation().idempotency_key, "idem-branch-b");
            EXPECT_EQ(test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(fresh)),
                      test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(ctrl)));
        }
    }
}

TEST(SqliteV3KeptReviewR2, TwoStoresAlternatingExercisesDigestPathAndMatchesZeroBudgetBytes) {
    constexpr std::uint64_t kFrameK = 4U;
    for (const auto mode : {SQLiteProgramTransitionStore::Options::JournalMode::Rollback,
                            SQLiteProgramTransitionStore::Options::JournalMode::Wal}) {
        SCOPED_TRACE(mode == SQLiteProgramTransitionStore::Options::JournalMode::Wal ? "JournalMode::Wal"
                                                                                      : "JournalMode::Rollback");
        const auto make_opts = [mode](bool with_budget) {
            SQLiteProgramTransitionStore::Options opts = default_v3_options();
            opts.run_record_cache_capacity             = 0;
            opts.journal_mode                          = mode;
            opts.own_head_hint_capacity                = with_budget ? 128U : 0U;
            return opts;
        };

        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r2-alt-");
        const neograph::graph::test_support::UniqueTempDir ctrl_dir("neograph-sqlite-r2-alt-ctrl-");
        const fs::path                                     db_path   = dir.path() / "store.db";
        const fs::path                                     ctrl_path = ctrl_dir.path() / "ctrl.db";
        const ShadowHookGuard                              guard_db(db_path.string());
        const ShadowHookGuard                              guard_ctrl(ctrl_path.string());

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(kFrameK); });
        SQLiteProgramTransitionStore store_a(db_path.string(), make_opts(true));

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(kFrameK); });
        SQLiteProgramTransitionStore store_b(db_path.string(), make_opts(true));

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            ctrl_path.string(), [](rv3::Configuration& cfg) { cfg = config_with_budget(kFrameK, 0); });
        SQLiteProgramTransitionStore ctrl(ctrl_path.string(), make_opts(false));

        test_support::ShadowSubjects subjects;
        subjects.owner = std::string(kOwner);

        const auto track_pub = [&](const ProgramTransitionPublication& pub) {
            subjects.runs.insert(pub.run_record.run_id());
            if (pub.run_lineage) {
                subjects.lineages.insert(pub.run_lineage->lineage_id());
                subjects.lineage_heads[pub.run_lineage->lineage_id()].insert(pub.run_lineage->id());
            }
        };

        // Initialize "run-a" on store_a and "run-b" on store_b across separate connections.
        auto a_head = mv3::first_pub("run-a", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(a_head);
        ASSERT_EQ(store_a.compare_publish_sync(kOwner, {}, 1, a_head), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, a_head), ProgramTransitionPublishResult::Published);
        track_pub(a_head);

        auto a_2 = build_step_publication("run-a", a_head, 2, true);
        ASSERT_EQ(store_a.compare_publish_sync(kOwner, a_head.journal_record.id, 1, a_2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(ctrl.compare_publish_sync(kOwner, a_head.journal_record.id, 1, a_2),
                  ProgramTransitionPublishResult::Published);
        a_head = std::move(a_2);
        track_pub(a_head);

        auto b_head = mv3::first_pub("run-b", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(b_head);
        ASSERT_EQ(store_b.compare_publish_sync(kOwner, {}, 1, b_head), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, b_head), ProgramTransitionPublishResult::Published);
        track_pub(b_head);

        auto b_2 = build_step_publication("run-b", b_head, 2, true);
        ASSERT_EQ(store_b.compare_publish_sync(kOwner, b_head.journal_record.id, 1, b_2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(ctrl.compare_publish_sync(kOwner, b_head.journal_record.id, 1, b_2),
                  ProgramTransitionPublishResult::Published);
        b_head = std::move(b_2);
        track_pub(b_head);

        // store_b changed the file: store_a's next read of "run-a" exercises the digest path with zero frame segments.
        {
            const auto before = SqliteStoreShadowAccess::scope_stats(store_a);
            SqliteStoreShadowAccess::reset_segment_fetch_stats(store_a);
            const auto loaded = store_a.load_sync(kOwner, "run-a");
            const auto delta  = delta_of(before, SqliteStoreShadowAccess::scope_stats(store_a));
            const auto fetch  = SqliteStoreShadowAccess::segment_fetch_stats(store_a);
            ASSERT_TRUE(loaded.has_value());
            EXPECT_EQ(loaded->id(), a_head.run_record.id());
            EXPECT_EQ(delta.digest_kept, 2U);
            EXPECT_EQ(delta.digest_checks, 2U * (1U + cold_frame_segments(2U, kFrameK)));
            EXPECT_EQ(delta.kept, 2U);
            EXPECT_EQ(delta.cold, 0U);
            EXPECT_EQ(delta.checks, 0U);
            EXPECT_EQ(fetch.frame_segments, 2U * cold_frame_segments(2U, kFrameK));
        }
        // Without another connection committing, store_a's next read uses data_version fast path (0 digest checks).
        {
            const auto before = SqliteStoreShadowAccess::scope_stats(store_a);
            SqliteStoreShadowAccess::reset_segment_fetch_stats(store_a);
            const auto j     = store_a.latest_sync(kOwner, "run-a");
            const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(store_a));
            const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store_a);
            ASSERT_TRUE(j.has_value());
            EXPECT_EQ(j->id, a_head.journal_record.id);
            EXPECT_EQ(delta.digest_checks, 0U);
            EXPECT_EQ(delta.digest_kept, 0U);
            EXPECT_GT(delta.kept, 0U);
            EXPECT_EQ(delta.cold, 0U);
            EXPECT_EQ(delta.checks, 0U);
            EXPECT_EQ(fetch.frame_segments, 0U);
        }

        // Advance "run-b" on store_b, then advance "run-a" on store_a: write hits digest path for "run-a" + lineage.
        {
            auto b_3 = build_step_publication("run-b", b_head, 3, true);
            ASSERT_EQ(store_b.compare_publish_sync(kOwner, b_head.journal_record.id, 1, b_3),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_sync(kOwner, b_head.journal_record.id, 1, b_3),
                      ProgramTransitionPublishResult::Published);
            b_head = std::move(b_3);
            track_pub(b_head);

            auto       a_3    = build_step_publication("run-a", a_head, 3, true);
            const auto before = SqliteStoreShadowAccess::scope_stats(store_a);
            SqliteStoreShadowAccess::reset_segment_fetch_stats(store_a);
            ASSERT_EQ(store_a.compare_publish_sync(kOwner, a_head.journal_record.id, 1, a_3),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_sync(kOwner, a_head.journal_record.id, 1, a_3),
                      ProgramTransitionPublishResult::Published);
            const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(store_a));
            const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store_a);
            EXPECT_GE(delta.digest_kept, 2U);
            EXPECT_EQ(delta.digest_kept, delta.kept);
            EXPECT_EQ(delta.digest_checks, delta.digest_kept * (1U + cold_frame_segments(2U, kFrameK)));
            EXPECT_EQ(delta.cold, 0U);
            EXPECT_EQ(delta.checks, 0U);
            EXPECT_EQ(fetch.frame_segments, 2U * cold_frame_segments(2U, kFrameK));
            a_head = std::move(a_3);
            track_pub(a_head);
        }

        // Symmetrically, store_b sees digest hit when reading "run-b" after store_a committed.
        {
            const auto before = SqliteStoreShadowAccess::scope_stats(store_b);
            SqliteStoreShadowAccess::reset_segment_fetch_stats(store_b);
            const auto loaded = store_b.load_sync(kOwner, "run-b");
            const auto delta  = delta_of(before, SqliteStoreShadowAccess::scope_stats(store_b));
            const auto fetch  = SqliteStoreShadowAccess::segment_fetch_stats(store_b);
            ASSERT_TRUE(loaded.has_value());
            EXPECT_EQ(loaded->id(), b_head.run_record.id());
            EXPECT_EQ(delta.digest_kept, 2U);
            EXPECT_EQ(delta.digest_checks, 2U * (1U + cold_frame_segments(3U, kFrameK)));
            EXPECT_EQ(delta.kept, 2U);
            EXPECT_EQ(delta.cold, 0U);
            EXPECT_EQ(delta.checks, 0U);
            EXPECT_EQ(fetch.frame_segments, 2U * cold_frame_segments(3U, kFrameK));
        }

        // Alternate writes on one shared run stream across multiple restart frames and relation rows.
        auto shared = mv3::first_pub("run-shared", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(shared);
        ASSERT_EQ(store_a.compare_publish_sync(kOwner, {}, 1, shared), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, shared), ProgramTransitionPublishResult::Published);
        track_pub(shared);
        for (std::uint64_t seq = 2; seq <= 2U * kFrameK + 2U; ++seq) {
            auto next = build_step_publication("run-shared", shared, seq, true);
            if (seq > 2) {
                next.commands = {mv3::await_for(seq - 1U)};
            }
            auto& writer = (seq % 2U == 0U) ? store_b : store_a;
            ASSERT_EQ(writer.compare_publish_sync(kOwner, shared.journal_record.id, 1, next),
                      ProgramTransitionPublishResult::Published)
                << "seq=" << seq;
            ASSERT_EQ(ctrl.compare_publish_sync(kOwner, shared.journal_record.id, 1, next),
                      ProgramTransitionPublishResult::Published)
                << "seq=" << seq;
            shared = std::move(next);
            track_pub(shared);
        }

        RunBudget par_budget          = mv3::parent_budget();
        par_budget.max_total_children = 32;
        const auto par                = mv3::first_pub("par-alt", par_budget, 10);
        ASSERT_EQ(store_a.compare_publish_sync(kOwner, {}, 1, par), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, par), ProgramTransitionPublishResult::Published);
        track_pub(par);
        for (std::uint64_t idx = 0; idx < 2U * kFrameK + 1U; ++idx) {
            const std::string cid    = "kid-alt-" + std::to_string(idx);
            const auto        child  = mv3::child_record(cid, mv3::leaf_grant(), "par-alt", 1,
                                                         ProgramChildState::Publishing);
            auto&             writer = (idx % 2U == 0U) ? store_a : store_b;
            ASSERT_EQ(writer.insert_child_relation_sync(kOwner, "par-alt", 1, child).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(ctrl.insert_child_relation_sync(kOwner, "par-alt", 1, child).status,
                      ProgramChildRelationStatus::Applied);
            subjects.runs.insert(cid);
            subjects.children.insert(cid);
        }
        {
            auto upd  = mv3::child_record("kid-alt-0", mv3::leaf_grant(), "par-alt", 1, ProgramChildState::Publishing);
            upd.state = ProgramChildState::Dispatched;
            ASSERT_EQ(store_b.update_child_relation_sync(kOwner, "par-alt", 1, std::nullopt, upd).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(ctrl.update_child_relation_sync(kOwner, "par-alt", 1, std::nullopt, upd).status,
                      ProgramChildRelationStatus::Applied);
        }

        EXPECT_EQ(test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(store_a)),
                  test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(ctrl)));
        compare_two_sql_stores_public_reads(store_a, ctrl, subjects, "alternating stores (store_a vs budget=0)");
        compare_two_sql_stores_public_reads(store_b, ctrl, subjects, "alternating stores (store_b vs budget=0)");
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Revision 2 (R3): replay refuses a continuation segment whose profile differs from its frame's
// ---------------------------------------------------------------------------------------------------------------------

void rewrite_segment_header_profile(sqlite3*         db,
                                    std::string_view table,
                                    std::string_view subject_col,
                                    std::uint64_t    owner_ord,
                                    std::uint64_t    subject_ord,
                                    std::uint64_t    sequence,
                                    std::uint64_t    new_profile_id) {
    struct StmtHolder {
        sqlite3_stmt* s = nullptr;
        ~StmtHolder() {
            if (s != nullptr) sqlite3_finalize(s);
        }
    };

    const std::string sel_sql = "SELECT header FROM " + std::string(table) + " WHERE owner_ordinal = ?1 AND " +
                                std::string(subject_col) + " = ?2 AND sequence = ?3;";
    StmtHolder sel;
    ASSERT_EQ(sqlite3_prepare_v2(db, sel_sql.c_str(), static_cast<int>(sel_sql.size()), &sel.s, nullptr), SQLITE_OK)
        << sqlite3_errmsg(db);
    ASSERT_EQ(sqlite3_bind_int64(sel.s, 1, static_cast<sqlite3_int64>(owner_ord)), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(sel.s, 2, static_cast<sqlite3_int64>(subject_ord)), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(sel.s, 3, static_cast<sqlite3_int64>(sequence)), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(sel.s), SQLITE_ROW) << "missing segment row in " << table << " at sequence " << sequence;
    const void*       blob = sqlite3_column_blob(sel.s, 0);
    const int         len  = sqlite3_column_bytes(sel.s, 0);
    const std::string header_bytes(blob != nullptr ? static_cast<const char*>(blob) : "", static_cast<std::size_t>(len));

    rv3::SegmentHeader hdr     = rv3::decode_segment_header(header_bytes);
    hdr.profile_id             = new_profile_id;
    const std::string  updated = rv3::encode_segment_header(hdr);

    const std::string upd_sql = "UPDATE " + std::string(table) + " SET header = ?1 WHERE owner_ordinal = ?2 AND " +
                                std::string(subject_col) + " = ?3 AND sequence = ?4;";
    StmtHolder upd;
    ASSERT_EQ(sqlite3_prepare_v2(db, upd_sql.c_str(), static_cast<int>(upd_sql.size()), &upd.s, nullptr), SQLITE_OK)
        << sqlite3_errmsg(db);
    ASSERT_EQ(sqlite3_bind_blob(upd.s, 1, updated.data(), static_cast<int>(updated.size()), SQLITE_TRANSIENT),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(upd.s, 2, static_cast<sqlite3_int64>(owner_ord)), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(upd.s, 3, static_cast<sqlite3_int64>(subject_ord)), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(upd.s, 4, static_cast<sqlite3_int64>(sequence)), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(upd.s), SQLITE_DONE) << sqlite3_errmsg(db);
    ASSERT_EQ(sqlite3_changes(db), 1);
}

template <typename Fn>
void expect_bad_profile(Fn&& fn, std::string_view label) {
    try {
        (void)std::forward<Fn>(fn)();
        ADD_FAILURE() << label << ": expected RecordV3Error(BadProfile), succeeded";
    } catch (const rv3::RecordV3Error& err) {
        EXPECT_EQ(err.code(), rv3::RecordV3ErrorCode::BadProfile) << label << ": " << err.what();
    }
}

class MapSegmentSource final : public rv3::SegmentSource {
public:
    void put(rv3::StoredSegment seg) {
        const rv3::SegmentKey k = seg.key;
        segments_.insert_or_assign(k, std::move(seg));
    }

    std::vector<std::optional<rv3::StoredSegment>> fetch(std::span<const rv3::SegmentKey> keys) override {
        std::vector<std::optional<rv3::StoredSegment>> out;
        out.reserve(keys.size());
        for (const auto& k : keys) {
            const auto it = segments_.find(k);
            if (it == segments_.end()) {
                out.emplace_back(std::nullopt);
            } else {
                out.push_back(it->second);
            }
        }
        return out;
    }

private:
    std::map<rv3::SegmentKey, rv3::StoredSegment> segments_;
};

TEST(SqliteV3KeptReviewR3, Finding3ContinuationSegmentWithDifferentProfileThrowsBadProfile) {
    // 1. Reviewer's smallest test on run_segment: k=4 profile 0 + uncompressed k=8 profile 1 on continuation seg 2.
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r3-run-");
        const std::string                                  db_path = dir.file("store.db");
        const ShadowHookGuard                              guard(db_path);

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        SQLiteProgramTransitionStore store(db_path, default_v3_options());

        const std::string run_id = "run-f3";
        const auto        s1     = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        const auto        s2     = build_step_publication(run_id, s1, 2, false);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, s1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(kOwner, s1.journal_record.id, 1, s2),
                  ProgramTransitionPublishResult::Published);

        sqlite3* const db = SqliteStoreShadowAccess::database_handle(store);
        {
            SqliteV3Codec reg_k8(db, mv3::config_with_k(8), true);
            ASSERT_EQ(reg_k8.write_profile_id(), 1U);
        }

        const SqliteLayoutSource src(db, 1);
        const auto               owner_ord = src.find_owner(kOwner);
        ASSERT_TRUE(owner_ord.has_value());
        const auto run_ord = src.find_run(*owner_ord, run_id);
        ASSERT_TRUE(run_ord.has_value());
        rewrite_segment_header_profile(db, "run_segment", "run_ordinal", *owner_ord, *run_ord, 2, 1);

        SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
        expect_bad_profile([&] { return fresh.load_sync(kOwner, run_id); }, "point read fresh.load_sync");
        expect_bad_profile([&] { return store.load_events_sync(kOwner, run_id, 0); }, "replay store.load_events_sync");
        expect_bad_profile([&] { return fresh.load_events_sync(kOwner, run_id, 0); }, "replay fresh.load_events_sync");
        expect_bad_profile(
            [&] {
                store.verify_stored_history_sync(kOwner, run_id);
                return 0;
            },
            "replay store.verify_stored_history_sync");
    }

    // 2. Lineage and relation streams with mixed profiles in one restart frame also throw BadProfile on replay.
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r3-lr-");
        const std::string                                  db_path = dir.file("store.db");
        const ShadowHookGuard                              guard(db_path);

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        SQLiteProgramTransitionStore store(db_path, default_v3_options());

        const std::string run_id = "run-f3-lr";
        auto              s1     = mv3::first_pub(run_id, mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(s1);
        auto s2 = build_step_publication(run_id, s1, 2, true);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, s1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(kOwner, s1.journal_record.id, 1, s2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.insert_child_relation_sync(
                      kOwner, run_id, 1,
                      mv3::child_record("kid-f3-1", mv3::leaf_grant(), run_id, 1, ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(store.insert_child_relation_sync(
                      kOwner, run_id, 1,
                      mv3::child_record("kid-f3-2", mv3::leaf_grant(), run_id, 1, ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);

        sqlite3* const db = SqliteStoreShadowAccess::database_handle(store);
        {
            SqliteV3Codec reg_k8(db, mv3::config_with_k(8), true);
            ASSERT_EQ(reg_k8.write_profile_id(), 1U);
        }

        const SqliteLayoutSource src(db, 1);
        const auto               owner_ord = src.find_owner(kOwner);
        ASSERT_TRUE(owner_ord.has_value());
        const auto run_ord = src.find_run(*owner_ord, run_id);
        ASSERT_TRUE(run_ord.has_value());
        const auto lin_ord = src.find_lineage(*owner_ord, s1.run_lineage->lineage_id());
        ASSERT_TRUE(lin_ord.has_value());

        rewrite_segment_header_profile(db, "lineage_segment", "lineage_ordinal", *owner_ord, *lin_ord, 2, 1);
        rewrite_segment_header_profile(db, "relation_segment", "parent_run_ordinal", *owner_ord, *run_ord, 2, 1);

        SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
        expect_bad_profile([&] { return fresh.load_lineage_sync(kOwner, s1.run_lineage->lineage_id()); },
                           "point read load_lineage_sync");
        expect_bad_profile(
            [&] { return store.load_lineage_head_sync(kOwner, s1.run_lineage->lineage_id(), s1.run_lineage->id()); },
            "replay load_lineage_head_sync");
        expect_bad_profile([&] { return fresh.load_child_relation_head_sync(kOwner, run_id); },
                           "point read load_child_relation_head_sync");
        expect_bad_profile([&] { return store.load_child_relations_sync(kOwner, run_id, false); },
                           "replay load_child_relations_sync");
    }

    // 3. Uncompressed segment 1 followed by a StreamedZstd profile continuation seg 2 gives BadProfile (not FrameBroken).
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r3-mixed-");
        const std::string                                  db_path = dir.file("store.db");
        const ShadowHookGuard                              guard(db_path);

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        SQLiteProgramTransitionStore store(db_path, default_v3_options());

        const std::string run_id = "run-f3-mixed";
        const auto        s1     = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        const auto        s2     = build_step_publication(run_id, s1, 2, false);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, s1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(kOwner, s1.journal_record.id, 1, s2),
                  ProgramTransitionPublishResult::Published);

        const mv3::MemoryV3Codec               base_codec(mv3::config_with_k(4));
        std::optional<rv3::CodecDeclaration>   streamed_decl;
        for (const auto& decl : base_codec.rules().codecs) {
            if (decl.construction == rv3::CodecConstruction::StreamedZstd && decl.decodes) {
                streamed_decl = decl;
                break;
            }
        }
        if (streamed_decl.has_value()) {
            rv3::CodecProfile streamed_p;
            streamed_p.container_version   = base_codec.rules().write_container_version;
            streamed_p.field_table_version = base_codec.rules().write_field_table_version;
            streamed_p.codec_id            = streamed_decl->id;
            streamed_p.dictionary_id       = 1;
            streamed_p.window_log          = 18;
            streamed_p.level               = 1;
            streamed_p.restart_frame_k     = 4;
            const rv3::CodecProfileTable mixed_profiles =
                rv3::CodecProfileTable::restore({base_codec.write_profile(), streamed_p}, base_codec.rules());
            const rv3::StreamReadEnv env(mixed_profiles, base_codec.rules());

            sqlite3* const           db = SqliteStoreShadowAccess::database_handle(store);
            const SqliteLayoutSource src(db, 1);
            const auto               owner_ord = src.find_owner(kOwner);
            ASSERT_TRUE(owner_ord.has_value());
            const auto run_ord = src.find_run(*owner_ord, run_id);
            ASSERT_TRUE(run_ord.has_value());
            auto seg_io = src.open_replay_source(mv3::StreamId{rv3::StreamKind::Run, *run_ord});
            const std::array<rv3::SegmentKey, 2> keys{rv3::SegmentKey{rv3::StreamKind::Run, *run_ord, 1},
                                                      rv3::SegmentKey{rv3::StreamKind::Run, *run_ord, 2}};
            auto fetched = seg_io->fetch(keys);
            ASSERT_EQ(fetched.size(), 2U);
            ASSERT_TRUE(fetched[0].has_value());
            ASSERT_TRUE(fetched[1].has_value());

            MapSegmentSource   mem_source;
            mem_source.put(std::move(*fetched[0]));
            rv3::StoredSegment seg2 = std::move(*fetched[1]);
            rv3::SegmentHeader h2   = rv3::decode_segment_header(seg2.segment.header);
            h2.profile_id           = 1;
            seg2.segment.header     = rv3::encode_segment_header(h2);
            mem_source.put(std::move(seg2));

            expect_bad_profile([&] { return rv3::assemble_point_read(env, mem_source, keys[1], nullptr); },
                               "point read uncompressed+streamed");
            expect_bad_profile(
                [&] {
                    rv3::StreamReplay replay(env, mem_source, rv3::StreamKind::Run, *run_ord, 2);
                    while (replay.next_checked().has_value()) {
                    }
                    return 0;
                },
                "replay uncompressed+streamed");
        }
    }

    // 4. Changing profile at a valid restart-frame boundary (index_in_frame == 0) remains valid.
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r3-ok-");
        const std::string                                  db_path = dir.file("store.db");
        const ShadowHookGuard                              guard(db_path);

        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        SQLiteProgramTransitionStore store(db_path, default_v3_options());

        const std::string run_id = "run-f3-ok";
        auto              head   = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        head.events              = {mv3::make_event(run_id, 1, ProgramEventKind::Started,
                                                    ProgramStartedEvent{mv3::solo_budget()}, 10)};
        head                     = mv3::with_run_data(std::move(head),
                                                      [](ProgramRunRecordData& data) { data.event_sequence = 1; });
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
        for (std::uint64_t seq = 2; seq <= 4; ++seq) {
            auto next = build_step_publication(run_id, head, seq, false);
            ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                      ProgramTransitionPublishResult::Published);
            head = std::move(next);
        }

        SqliteStoreShadowAccess::reconfigure_write_codec(store, mv3::config_with_k(8), true);
        for (std::uint64_t seq = 5; seq <= 6; ++seq) {
            auto next = build_step_publication(run_id, head, seq, false);
            ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                      ProgramTransitionPublishResult::Published);
            head = std::move(next);
        }

        const auto events = store.load_events_sync(kOwner, run_id, 0);
        EXPECT_EQ(events.size(), 6U);
        store.verify_stored_history_sync(kOwner, run_id);

        SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
        const auto                   loaded = fresh.load_sync(kOwner, run_id);
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(loaded->id(), head.run_record.id());
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Revision 2 (R4): typed refusals match before-change types and out-of-range corruption does not fail tail reads
// ---------------------------------------------------------------------------------------------------------------------

void delete_segment_row(sqlite3*         db,
                        std::string_view table,
                        std::string_view subject_col,
                        std::uint64_t    owner_ord,
                        std::uint64_t    subject_ord,
                        std::uint64_t    sequence) {
    struct StmtHolder {
        sqlite3_stmt* s = nullptr;
        ~StmtHolder() {
            if (s != nullptr) sqlite3_finalize(s);
        }
    };
    const std::string sql = "DELETE FROM " + std::string(table) + " WHERE owner_ordinal = ?1 AND " +
                            std::string(subject_col) + " = ?2 AND sequence = ?3;";
    exec_sql_text(db, "PRAGMA foreign_keys = OFF;");
    try {
        StmtHolder stmt;
        ASSERT_EQ(sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt.s, nullptr), SQLITE_OK)
            << sqlite3_errmsg(db);
        ASSERT_EQ(sqlite3_bind_int64(stmt.s, 1, static_cast<sqlite3_int64>(owner_ord)), SQLITE_OK);
        ASSERT_EQ(sqlite3_bind_int64(stmt.s, 2, static_cast<sqlite3_int64>(subject_ord)), SQLITE_OK);
        ASSERT_EQ(sqlite3_bind_int64(stmt.s, 3, static_cast<sqlite3_int64>(sequence)), SQLITE_OK);
        ASSERT_EQ(sqlite3_step(stmt.s), SQLITE_DONE) << sqlite3_errmsg(db);
        ASSERT_EQ(sqlite3_changes(db), 1);
    } catch (...) {
        exec_sql_text(db, "PRAGMA foreign_keys = ON;");
        throw;
    }
    exec_sql_text(db, "PRAGMA foreign_keys = ON;");
}

void corrupt_segment_body(sqlite3*         db,
                          std::string_view table,
                          std::string_view subject_col,
                          std::uint64_t    owner_ord,
                          std::uint64_t    subject_ord,
                          std::uint64_t    sequence) {
    struct StmtHolder {
        sqlite3_stmt* s = nullptr;
        ~StmtHolder() {
            if (s != nullptr) sqlite3_finalize(s);
        }
    };
    const std::string sql = "UPDATE " + std::string(table) + " SET body = X'FF' WHERE owner_ordinal = ?1 AND " +
                            std::string(subject_col) + " = ?2 AND sequence = ?3;";
    StmtHolder stmt;
    ASSERT_EQ(sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt.s, nullptr), SQLITE_OK)
        << sqlite3_errmsg(db);
    ASSERT_EQ(sqlite3_bind_int64(stmt.s, 1, static_cast<sqlite3_int64>(owner_ord)), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(stmt.s, 2, static_cast<sqlite3_int64>(subject_ord)), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(stmt.s, 3, static_cast<sqlite3_int64>(sequence)), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(stmt.s), SQLITE_DONE) << sqlite3_errmsg(db);
    ASSERT_EQ(sqlite3_changes(db), 1);
}

TEST(SqliteV3KeptReviewR4, Finding7TypedRefusalsAndOutOfRangeTailCorruptionTable) {
    struct CaseExpectation {
        enum class Kind { Succeeds, Corrupt, RecordError };
        Kind                 kind           = Kind::Succeeds;
        mv3::CorruptReason   corrupt_reason = mv3::CorruptReason::SegmentNotHeld;
        rv3::RecordV3ErrorCode record_error = rv3::RecordV3ErrorCode::MissingReference;
    };
    struct TableCase {
        const char*           name;
        CaseExpectation       expected;
        std::function<void()> run;
    };

    const auto make_started_pub = [](const std::string& run_id, std::int64_t time) {
        auto pub   = mv3::first_pub(run_id, mv3::solo_budget(), time);
        pub.events = {mv3::make_event(run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{mv3::solo_budget()},
                                      time)};
        return mv3::with_run_data(std::move(pub), [](ProgramRunRecordData& d) { d.event_sequence = 1; });
    };

    std::vector<TableCase> cases;

    // 1. Reviewer's smallest test for finding 7: missing segment 1 in k=1 replay gives Corrupt(SegmentNotHeld).
    cases.push_back(TableCase{
        "finding7_smallest_missing_run_seg1_k1_events_from_0",
        {CaseExpectation::Kind::Corrupt, mv3::CorruptReason::SegmentNotHeld, {}},
        [&] {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r4-c1-");
            const std::string                                  db_path = dir.file("store.db");
            const ShadowHookGuard                              guard(db_path);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(1); });
            SQLiteProgramTransitionStore store(db_path, default_v3_options());

            const std::string run_id = "run-r4-c1";
            const auto        s1     = make_started_pub(run_id, 10);
            const auto        s2     = build_step_publication(run_id, s1, 2, false);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, s1), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(store.compare_publish_sync(kOwner, s1.journal_record.id, 1, s2),
                      ProgramTransitionPublishResult::Published);

            sqlite3* const           db = SqliteStoreShadowAccess::database_handle(store);
            const SqliteLayoutSource src(db, 1);
            const auto               owner_ord = src.find_owner(kOwner);
            const auto               run_ord   = src.find_run(*owner_ord, run_id);
            delete_segment_row(db, "run_segment", "run_ordinal", *owner_ord, *run_ord, 1);

            (void)store.load_events_sync(kOwner, run_id, 0);
        }});

    // 2. Missing run continuation segment in k=2 history verification -> Corrupt(SegmentNotHeld).
    cases.push_back(TableCase{
        "missing_run_seg2_k2_verify_history",
        {CaseExpectation::Kind::Corrupt, mv3::CorruptReason::SegmentNotHeld, {}},
        [&] {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r4-c2-");
            const std::string                                  db_path = dir.file("store.db");
            const ShadowHookGuard                              guard(db_path);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
            SQLiteProgramTransitionStore store(db_path, default_v3_options());

            const std::string run_id = "run-r4-c2";
            const auto        s1     = make_started_pub(run_id, 10);
            const auto        s2     = build_step_publication(run_id, s1, 2, false);
            const auto        s3     = build_step_publication(run_id, s2, 3, false);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, s1), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(store.compare_publish_sync(kOwner, s1.journal_record.id, 1, s2),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(store.compare_publish_sync(kOwner, s2.journal_record.id, 1, s3),
                      ProgramTransitionPublishResult::Published);

            sqlite3* const           db = SqliteStoreShadowAccess::database_handle(store);
            const SqliteLayoutSource src(db, 1);
            const auto               owner_ord = src.find_owner(kOwner);
            const auto               run_ord   = src.find_run(*owner_ord, run_id);
            delete_segment_row(db, "run_segment", "run_ordinal", *owner_ord, *run_ord, 2);

            store.verify_stored_history_sync(kOwner, run_id);
        }});

    // 3. Missing lineage segment inside lineage_head scan -> Corrupt(SegmentNotHeld).
    cases.push_back(TableCase{
        "missing_lineage_seg2_k2_lineage_head",
        {CaseExpectation::Kind::Corrupt, mv3::CorruptReason::SegmentNotHeld, {}},
        [&] {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r4-c3-");
            const std::string                                  db_path = dir.file("store.db");
            const ShadowHookGuard                              guard(db_path);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
            SQLiteProgramTransitionStore store(db_path, default_v3_options());

            const std::string run_id = "run-r4-c3";
            auto              s1     = make_started_pub(run_id, 10);
            mv3::attach_initial_lineage(s1);
            const auto s2 = build_step_publication(run_id, s1, 2, true);
            const auto s3 = build_step_publication(run_id, s2, 3, true);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, s1), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(store.compare_publish_sync(kOwner, s1.journal_record.id, 1, s2),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(store.compare_publish_sync(kOwner, s2.journal_record.id, 1, s3),
                      ProgramTransitionPublishResult::Published);

            sqlite3* const           db = SqliteStoreShadowAccess::database_handle(store);
            const SqliteLayoutSource src(db, 1);
            const auto               owner_ord = src.find_owner(kOwner);
            const auto               lin_ord   = src.find_lineage(*owner_ord, s1.run_lineage->lineage_id());
            delete_segment_row(db, "lineage_segment", "lineage_ordinal", *owner_ord, *lin_ord, 2);

            (void)store.load_lineage_head_sync(kOwner, s1.run_lineage->lineage_id(), s1.run_lineage->id());
        }});

    // 4. Missing active relation segment inside child_relations -> Corrupt(SegmentNotHeld).
    cases.push_back(TableCase{
        "missing_relation_seg2_k2_child_relations",
        {CaseExpectation::Kind::Corrupt, mv3::CorruptReason::SegmentNotHeld, {}},
        [&] {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r4-c4-");
            const std::string                                  db_path = dir.file("store.db");
            const ShadowHookGuard                              guard(db_path);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
            SQLiteProgramTransitionStore store(db_path, default_v3_options());

            const std::string parent = "par-r4-c4";
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub(parent, mv3::parent_budget(), 10)),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(store.insert_child_relation_sync(
                          kOwner, parent, 1,
                          mv3::child_record("kid-1", mv3::leaf_grant(), parent, 1, ProgramChildState::Publishing))
                          .status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(store.insert_child_relation_sync(
                          kOwner, parent, 1,
                          mv3::child_record("kid-2", mv3::leaf_grant(), parent, 1, ProgramChildState::Publishing))
                          .status,
                      ProgramChildRelationStatus::Applied);

            sqlite3* const           db = SqliteStoreShadowAccess::database_handle(store);
            const SqliteLayoutSource src(db, 1);
            const auto               owner_ord  = src.find_owner(kOwner);
            const auto               parent_ord = src.find_run(*owner_ord, parent);
            delete_segment_row(db, "relation_segment", "parent_run_ordinal", *owner_ord, *parent_ord, 2);

            (void)store.load_child_relations_sync(kOwner, parent, false);
        }});

    // 5. Missing peer segment during full replay -> RecordV3Error(MissingReference).
    cases.push_back(TableCase{
        "missing_peer_lineage_seg2_replay_events_from_0",
        {CaseExpectation::Kind::RecordError, {}, rv3::RecordV3ErrorCode::MissingReference},
        [&] {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r4-c5-");
            const std::string                                  db_path = dir.file("store.db");
            const ShadowHookGuard                              guard(db_path);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
            SQLiteProgramTransitionStore store(db_path, default_v3_options());

            const std::string run_id = "run-r4-c5";
            auto              s1     = make_started_pub(run_id, 10);
            mv3::attach_initial_lineage(s1);
            const auto s2 = build_step_publication(run_id, s1, 2, true);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, s1), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(store.compare_publish_sync(kOwner, s1.journal_record.id, 1, s2),
                      ProgramTransitionPublishResult::Published);

            sqlite3* const           db = SqliteStoreShadowAccess::database_handle(store);
            const SqliteLayoutSource src(db, 1);
            const auto               owner_ord = src.find_owner(kOwner);
            const auto               lin_ord   = src.find_lineage(*owner_ord, s1.run_lineage->lineage_id());
            delete_segment_row(db, "lineage_segment", "lineage_ordinal", *owner_ord, *lin_ord, 2);

            (void)store.load_events_sync(kOwner, run_id, 0);
        }});

    // 6. Missing peer segment referenced by tail read -> RecordV3Error(MissingReference).
    cases.push_back(TableCase{
        "missing_peer_lineage_seg4_tail_events_after_2",
        {CaseExpectation::Kind::RecordError, {}, rv3::RecordV3ErrorCode::MissingReference},
        [&] {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r4-c6-");
            const std::string                                  db_path = dir.file("store.db");
            const ShadowHookGuard                              guard(db_path);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
            SQLiteProgramTransitionStore store(db_path, default_v3_options());

            const std::string run_id = "run-r4-c6";
            auto              head   = make_started_pub(run_id, 10);
            mv3::attach_initial_lineage(head);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
            for (std::uint64_t seq = 2; seq <= 4; ++seq) {
                auto next = build_step_publication(run_id, head, seq, true);
                ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                head = std::move(next);
            }

            sqlite3* const           db = SqliteStoreShadowAccess::database_handle(store);
            const SqliteLayoutSource src(db, 1);
            const auto               owner_ord = src.find_owner(kOwner);
            const auto               lin_ord   = src.find_lineage(*owner_ord, head.run_lineage->lineage_id());
            delete_segment_row(db, "lineage_segment", "lineage_ordinal", *owner_ord, *lin_ord, 4);

            (void)store.load_events_sync(kOwner, run_id, 2);
        }});

    // 7. Corrupt lineage segment 2 outside both unreferenced replay gap (other run) and tail range (after=3) succeeds.
    cases.push_back(TableCase{
        "corrupt_unreferenced_or_out_of_tail_peer_lineage_succeeds",
        {CaseExpectation::Kind::Succeeds, {}, {}},
        [&] {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r4-c7-");
            const std::string                                  db_path = dir.file("store.db");
            const ShadowHookGuard                              guard(db_path);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
            SQLiteProgramTransitionStore store(db_path, default_v3_options());

            // 7a. Full replay when a peer lineage segment is unreferenced by the run stream (e.g., debited by a fork).
            const std::string root_id = "run-r4-c7a";
            auto              r1      = make_started_pub(root_id, 10);
            mv3::attach_initial_lineage(r1);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, r1), ProgramTransitionPublishResult::Published);

            const std::string root_lineage_id = r1.run_lineage->lineage_id();
            sqlite3* const    db              = SqliteStoreShadowAccess::database_handle(store);
            const SqliteV3Codec write_codec(db, mv3::config_with_k(2), false);
            const auto          append_direct = [&](const std::string&                  prev_journal,
                                                    const ProgramTransitionPublication& pub) {
                const auto                     vouched = rv3::vouch_publication(pub);
                const tr::TransitionRequest    req{
                    kOwner, prev_journal, 1, pub, vouched.text(), nullptr, nullptr, nullptr, nullptr, true, &vouched};
                tr::TransitionPlan             tplan;
                const mv3::PublicationWrite    write{req, tplan, std::nullopt, std::nullopt};
                const SqliteLayoutSource       src(db, 1);
                SqliteStage                    stage(db, 1);
                const mv3::WritePlan           wp = mv3::with_v3_read_scope(src, [&](mv3::V3ScopedLayout scoped_layout) { return mv3::plan_v3_publication(stage, scoped_layout, write_codec.write_env(), write); });
                mv3::apply_v3_write_plan(stage, wp);
                ASSERT_TRUE(commit_sqlite_stage(db, stage).ok());
            };

            const std::string fork_id = "fork-r4-c7a";
            const auto        receipt =
                ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                                             std::string(kOwner), root_id, mv3::digest('1'), "checkpoint-1",
                                             mv3::digest('1'), ForkCompatibilityStatus::Compatible, {}})
                    .with_initial_resume_binding(std::nullopt, neograph::json{{"resume", true}});
            auto fork_pub = mv3::with_run_data(mv3::first_pub(fork_id, mv3::solo_budget(), 20),
                                               [&](ProgramRunRecordData& data) { data.fork_receipt = receipt; });
            mv3::attach_initial_lineage(fork_pub);
            fork_pub.fork_source_lineage = mv3::debited_head(*r1.run_lineage, 20);
            append_direct({}, fork_pub);

            auto r2 = build_step_publication(root_id, r1, 2, false);
            mv3::attach_same_generation_lineage(r2, *fork_pub.fork_source_lineage);
            append_direct(r1.journal_record.id, r2);

            // 7b. Tail read load_events_sync(..., after=3) skips corrupt lineage segment 2 of another 4-seg lineage.
            const std::string tail_id = "run-r4-c7b";
            auto              head    = make_started_pub(tail_id, 10);
            mv3::attach_initial_lineage(head);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
            for (std::uint64_t seq = 2; seq <= 4; ++seq) {
                auto next = build_step_publication(tail_id, head, seq, true);
                ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                head = std::move(next);
            }

            const SqliteLayoutSource src(db, 1);
            const auto               owner_ord      = src.find_owner(kOwner);
            const auto               root_lin_ord   = src.find_lineage(*owner_ord, root_lineage_id);
            const auto               tail_lin_ord   = src.find_lineage(*owner_ord, head.run_lineage->lineage_id());
            corrupt_segment_body(db, "lineage_segment", "lineage_ordinal", *owner_ord, *root_lin_ord, 2);
            corrupt_segment_body(db, "lineage_segment", "lineage_ordinal", *owner_ord, *tail_lin_ord, 2);

            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            EXPECT_EQ(fresh.load_events_sync(kOwner, root_id, 0).size(), 2U);
            const auto ev_tail = fresh.load_events_sync(kOwner, tail_id, 3);
            ASSERT_EQ(ev_tail.size(), 1U);
            EXPECT_EQ(ev_tail[0].sequence, 4U);
        }});

    // 8. Corrupt run segment 2 outside events tail (after=4) succeeds and returns events 5..6.
    cases.push_back(TableCase{
        "corrupt_run_seg2_outside_events_tail_succeeds",
        {CaseExpectation::Kind::Succeeds, {}, {}},
        [&] {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r4-c8-");
            const std::string                                  db_path = dir.file("store.db");
            const ShadowHookGuard                              guard(db_path);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
            SQLiteProgramTransitionStore store(db_path, default_v3_options());

            const std::string run_id = "run-r4-c8";
            auto              head   = make_started_pub(run_id, 10);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
            for (std::uint64_t seq = 2; seq <= 6; ++seq) {
                auto next = build_step_publication(run_id, head, seq, false);
                ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                head = std::move(next);
            }

            sqlite3* const           db = SqliteStoreShadowAccess::database_handle(store);
            const SqliteLayoutSource src(db, 1);
            const auto               owner_ord = src.find_owner(kOwner);
            const auto               run_ord   = src.find_run(*owner_ord, run_id);
            corrupt_segment_body(db, "run_segment", "run_ordinal", *owner_ord, *run_ord, 2);

            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            const auto                   events = fresh.load_events_sync(kOwner, run_id, 4);
            ASSERT_EQ(events.size(), 2U);
            EXPECT_EQ(events[0].sequence, 5U);
            EXPECT_EQ(events[1].sequence, 6U);
        }});

    // 9. Corrupt run segment 2 outside effects tail (after=1) succeeds and returns effect 2.
    cases.push_back(TableCase{
        "corrupt_run_seg2_outside_effects_tail_succeeds",
        {CaseExpectation::Kind::Succeeds, {}, {}},
        [&] {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r4-c9-");
            const std::string                                  db_path = dir.file("store.db");
            const ShadowHookGuard                              guard(db_path);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
            SQLiteProgramTransitionStore store(db_path, default_v3_options());

            const std::string run_id = "run-r4-c9";
            auto              head   = make_started_pub(run_id, 10);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
            for (std::uint64_t seq = 2; seq <= 3; ++seq) {
                auto next = build_step_publication(run_id, head, seq, false);
                ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                head = std::move(next);
            }

            sqlite3* const     db = SqliteStoreShadowAccess::database_handle(store);
            const SqliteV3Codec write_codec(db, mv3::config_with_k(2), false);
            const auto          append_direct = [&](const ProgramTransitionPublication& prev,
                                                    const ProgramTransitionPublication& pub) {
                const auto                     vouched = rv3::vouch_publication(pub);
                const tr::TransitionRequest    req{
                    kOwner, prev.journal_record.id, 1, pub, vouched.text(), nullptr, nullptr, nullptr, nullptr, true,
                    &vouched};
                tr::TransitionPlan             tplan;
                const mv3::PublicationWrite    write{req, tplan, std::nullopt, std::nullopt};
                const SqliteLayoutSource       src(db, 1);
                SqliteStage                    stage(db, 1);
                const mv3::WritePlan           wp = mv3::with_v3_read_scope(src, [&](mv3::V3ScopedLayout scoped_layout) { return mv3::plan_v3_publication(stage, scoped_layout, write_codec.write_env(), write); });
                mv3::apply_v3_write_plan(stage, wp);
                ASSERT_TRUE(commit_sqlite_stage(db, stage).ok());
            };

            auto s4 = mv3::with_run_data(mv3::next_pub(head, 40),
                                         [](ProgramRunRecordData& d) { d.effect_sequence = 1; });
            s4.effects = {{1, mv3::pending_effect("r4-eff-1")}};
            append_direct(head, s4);
            head = std::move(s4);

            auto s5 = mv3::with_run_data(mv3::next_pub(head, 50),
                                         [](ProgramRunRecordData& d) { d.effect_sequence = 2; });
            s5.effects = {{2, mv3::pending_effect("r4-eff-2")}};
            append_direct(head, s5);
            head = std::move(s5);

            auto s6 = mv3::next_pub(head, 60);
            append_direct(head, s6);

            const SqliteLayoutSource src(db, 1);
            const auto               owner_ord = src.find_owner(kOwner);
            const auto               run_ord   = src.find_run(*owner_ord, run_id);
            corrupt_segment_body(db, "run_segment", "run_ordinal", *owner_ord, *run_ord, 2);

            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            const auto                   effects = fresh.load_effects_sync(kOwner, run_id, 1);
            ASSERT_EQ(effects.size(), 1U);
            EXPECT_EQ(effects[0].sequence(), 2U);
            EXPECT_EQ(effects[0].effect().effect_id(), "r4-eff-2");
        }});

    // 10. Corrupt segments outside javascript_commands range ([3..4], after=1, segs 2 and 6 corrupt) succeeds.
    cases.push_back(TableCase{
        "corrupt_run_segs_outside_commands_range_succeeds",
        {CaseExpectation::Kind::Succeeds, {}, {}},
        [&] {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r4-c10-");
            const std::string                                  db_path = dir.file("store.db");
            const ShadowHookGuard                              guard(db_path);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
            SQLiteProgramTransitionStore store(db_path, default_v3_options());

            const std::string run_id = "run-r4-c10";
            auto              head   = make_started_pub(run_id, 10);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
            for (std::uint64_t seq = 2; seq <= 6; ++seq) {
                auto next     = mv3::next_pub(head, static_cast<std::int64_t>(10 * seq));
                next.commands.clear();
                if (seq == 3) {
                    next.commands = {mv3::command_for(run_id, 1)};
                } else if (seq == 4) {
                    next.commands = {mv3::await_for(2)};
                }
                ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                head = std::move(next);
            }

            sqlite3* const           db = SqliteStoreShadowAccess::database_handle(store);
            const SqliteLayoutSource src(db, 1);
            const auto               owner_ord = src.find_owner(kOwner);
            const auto               run_ord   = src.find_run(*owner_ord, run_id);
            corrupt_segment_body(db, "run_segment", "run_ordinal", *owner_ord, *run_ord, 2);
            corrupt_segment_body(db, "run_segment", "run_ordinal", *owner_ord, *run_ord, 6);

            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            const auto                   cmds = fresh.load_javascript_commands_sync(kOwner, run_id, 1);
            ASSERT_EQ(cmds.size(), 1U);
            EXPECT_EQ(cmds[0].sequence(), 2U);
        }});

    // 11. Corrupt lineage segment 2 outside lineage_head search target (seg 5) succeeds.
    cases.push_back(TableCase{
        "corrupt_lineage_seg2_outside_lineage_head_tail_succeeds",
        {CaseExpectation::Kind::Succeeds, {}, {}},
        [&] {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r4-c11-");
            const std::string                                  db_path = dir.file("store.db");
            const ShadowHookGuard                              guard(db_path);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
            SQLiteProgramTransitionStore store(db_path, default_v3_options());

            const std::string run_id = "run-r4-c11";
            auto              head   = make_started_pub(run_id, 10);
            mv3::attach_initial_lineage(head);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
            std::string seg5_head_id;
            for (std::uint64_t seq = 2; seq <= 6; ++seq) {
                auto next = build_step_publication(run_id, head, seq, true);
                if (seq == 5) {
                    seg5_head_id = next.run_lineage->id();
                }
                ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                head = std::move(next);
            }

            sqlite3* const           db = SqliteStoreShadowAccess::database_handle(store);
            const SqliteLayoutSource src(db, 1);
            const auto               owner_ord = src.find_owner(kOwner);
            const auto               lin_ord   = src.find_lineage(*owner_ord, head.run_lineage->lineage_id());
            corrupt_segment_body(db, "lineage_segment", "lineage_ordinal", *owner_ord, *lin_ord, 2);

            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            const auto                   found =
                fresh.load_lineage_head_sync(kOwner, head.run_lineage->lineage_id(), seg5_head_id);
            ASSERT_TRUE(found.has_value());
            EXPECT_EQ(found->id(), seg5_head_id);
        }});

    // 12. Corrupt historical relation segment 2 superseded by updates at 3 & 4 does not fail child_relations.
    cases.push_back(TableCase{
        "corrupt_relation_seg2_outside_active_children_succeeds",
        {CaseExpectation::Kind::Succeeds, {}, {}},
        [&] {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r4-c12-");
            const std::string                                  db_path = dir.file("store.db");
            const ShadowHookGuard                              guard(db_path);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
            SQLiteProgramTransitionStore store(db_path, default_v3_options());

            const std::string parent = "par-r4-c12";
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub(parent, mv3::parent_budget(), 10)),
                      ProgramTransitionPublishResult::Published);
            const auto k1_init =
                mv3::child_record("kid-1", mv3::leaf_grant(), parent, 1, ProgramChildState::Publishing);
            const auto k2_init =
                mv3::child_record("kid-2", mv3::leaf_grant(), parent, 1, ProgramChildState::Publishing);
            ASSERT_EQ(store.insert_child_relation_sync(kOwner, parent, 1, k1_init).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(store.insert_child_relation_sync(kOwner, parent, 1, k2_init).status,
                      ProgramChildRelationStatus::Applied);

            auto k1_upd  = k1_init;
            k1_upd.state = ProgramChildState::Dispatched;
            auto k2_upd  = k2_init;
            k2_upd.state = ProgramChildState::Dispatched;
            ASSERT_EQ(store.update_child_relation_sync(kOwner, parent, 1, std::nullopt, k1_upd).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(store.update_child_relation_sync(kOwner, parent, 1, std::nullopt, k2_upd).status,
                      ProgramChildRelationStatus::Applied);

            sqlite3* const           db = SqliteStoreShadowAccess::database_handle(store);
            const SqliteLayoutSource src(db, 1);
            const auto               owner_ord  = src.find_owner(kOwner);
            const auto               parent_ord = src.find_run(*owner_ord, parent);
            corrupt_segment_body(db, "relation_segment", "parent_run_ordinal", *owner_ord, *parent_ord, 2);

            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            const auto                   rows = fresh.load_child_relations_sync(kOwner, parent, false);
            ASSERT_EQ(rows.size(), 2U);
            EXPECT_EQ(rows[0].child_run_id(), "kid-1");
            EXPECT_EQ(rows[1].child_run_id(), "kid-2");
            EXPECT_EQ(rows[0].child().state, ProgramChildState::Dispatched);
            EXPECT_EQ(rows[1].child().state, ProgramChildState::Dispatched);
        }});

    // 13. Events tail fails newest-first (seg 6 RefFence) before older (seg 4 CommandColumn).
    cases.push_back(TableCase{
        "newest_first_refusal_order_in_events_tail",
        {CaseExpectation::Kind::Corrupt, mv3::CorruptReason::RefFence, {}},
        [&] {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r4-c13-");
            const std::string                                  db_path = dir.file("store.db");
            const ShadowHookGuard                              guard(db_path);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
            SQLiteProgramTransitionStore store(db_path, default_v3_options());

            const std::string run_id = "run-r4-c13";
            auto              head   = make_started_pub(run_id, 10);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
            for (std::uint64_t seq = 2; seq <= 6; ++seq) {
                auto next = mv3::with_run_data(mv3::next_pub(head, static_cast<std::int64_t>(10 * seq)),
                                              [seq](ProgramRunRecordData& data) { data.event_sequence = seq; });
                next.events = {mv3::make_event(run_id, seq, ProgramEventKind::Started,
                                               ProgramStartedEvent{mv3::solo_budget()},
                                               static_cast<std::int64_t>(10 * seq))};
                if (seq == 4) {
                    next.commands = {mv3::command_for(run_id, 1)};
                }
                ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                head = std::move(next);
            }

            sqlite3* const           db = SqliteStoreShadowAccess::database_handle(store);
            const SqliteLayoutSource src(db, 1);
            const auto               owner_ord = src.find_owner(kOwner);
            const auto               run_ord   = src.find_run(*owner_ord, run_id);
            exec_sql_text(db, "UPDATE run_ref SET latest_command_sequence = NULL, fence = 999 WHERE owner_ordinal = " +
                                  std::to_string(*owner_ord) + " AND run_ordinal = " + std::to_string(*run_ord) + ";");

            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            (void)fresh.load_events_sync(kOwner, run_id, 2);
        }});

    for (const TableCase& tc : cases) {
        SCOPED_TRACE(tc.name);
        switch (tc.expected.kind) {
            case CaseExpectation::Kind::Succeeds:
                try {
                    tc.run();
                } catch (const std::exception& e) {
                    ADD_FAILURE() << tc.name << ": expected success, threw: " << e.what();
                }
                break;
            case CaseExpectation::Kind::Corrupt:
                try {
                    tc.run();
                    ADD_FAILURE() << tc.name << ": expected StoredSegmentCorrupt, succeeded";
                } catch (const mv3::StoredSegmentCorrupt& e) {
                    EXPECT_EQ(e.reason(), tc.expected.corrupt_reason) << tc.name << ": " << e.what();
                } catch (const std::exception& e) {
                    ADD_FAILURE() << tc.name << ": expected StoredSegmentCorrupt, threw: " << e.what();
                }
                break;
            case CaseExpectation::Kind::RecordError:
                try {
                    tc.run();
                    ADD_FAILURE() << tc.name << ": expected RecordV3Error, succeeded";
                } catch (const rv3::RecordV3Error& e) {
                    EXPECT_EQ(e.code(), tc.expected.record_error) << tc.name << ": " << e.what();
                } catch (const std::exception& e) {
                    ADD_FAILURE() << tc.name << ": expected RecordV3Error, threw: " << e.what();
                }
                break;
        }
    }
}

std::uint64_t tail_frame_segment_bound(std::uint64_t frame_k,
                                       std::uint64_t lowest_seq_read,
                                       std::uint64_t highest_seq_read) noexcept {
    const std::uint64_t f_low  = (lowest_seq_read - 1U) / frame_k;
    const std::uint64_t f_high = (highest_seq_read - 1U) / frame_k;
    return (highest_seq_read - f_high * frame_k) + (f_high - f_low) * frame_k + (f_low > 0U ? 1U : 0U);
}

std::optional<std::size_t> current_heap_bytes() noexcept {
#if defined(NEOGRAPH_KEPT_TEST_HAS_ASAN)
    return __sanitizer_get_current_allocated_bytes();
#elif defined(__GLIBC__)
    const struct mallinfo2 mi = mallinfo2();
    return mi.uordblks + mi.hblkhd;
#elif defined(__APPLE__)
    malloc_statistics_t stats{};
    malloc_zone_statistics(nullptr, &stats);
    return stats.size_in_use;
#else
    return std::nullopt;
#endif
}

template <typename Fn>
std::size_t measure_peak_heap_delta(sqlite3* db, Fn&& fn, sqlite3* reader_db = nullptr) {
    struct HeapPeakCtx {
        std::size_t baseline = 0;
        std::size_t peak     = 0;
        void        sample() noexcept {
            const auto now = current_heap_bytes();
            if (now.has_value() && *now > baseline) {
                peak = std::max(peak, *now - baseline);
            }
        }
    };
    HeapPeakCtx ctx;
    if (const auto base = current_heap_bytes()) {
        ctx.baseline = *base;
    }
    const auto trace_cb = [](unsigned mask, void* raw_ctx, void*, void*) noexcept -> int {
        if ((mask & SQLITE_TRACE_STMT) != 0U) {
            static_cast<HeapPeakCtx*>(raw_ctx)->sample();
        }
        return 0;
    };
    if (db != nullptr) sqlite3_trace_v2(db, SQLITE_TRACE_STMT, trace_cb, &ctx);
    if (reader_db != nullptr) sqlite3_trace_v2(reader_db, SQLITE_TRACE_STMT, trace_cb, &ctx);
    try {
        std::forward<Fn>(fn)();
    } catch (...) {
        if (reader_db != nullptr) sqlite3_trace_v2(reader_db, 0, nullptr, nullptr);
        if (db != nullptr) sqlite3_trace_v2(db, 0, nullptr, nullptr);
        throw;
    }
    ctx.sample();
    if (reader_db != nullptr) sqlite3_trace_v2(reader_db, 0, nullptr, nullptr);
    if (db != nullptr) sqlite3_trace_v2(db, 0, nullptr, nullptr);
    return ctx.peak;
}

ProgramTransitionPublication make_r5_step(const std::string&                  run_id,
                                          const ProgramTransitionPublication& previous,
                                          std::uint64_t                       sequence,
                                          bool                                with_lineage) {
    auto pub = mv3::with_run_data(mv3::next_pub(previous, static_cast<std::int64_t>(10 * sequence)),
                                  [&](ProgramRunRecordData& data) { data.event_sequence = sequence; });
    pub.events = {mv3::make_event(run_id, sequence, ProgramEventKind::Started, ProgramStartedEvent{mv3::solo_budget()},
                                  static_cast<std::int64_t>(10 * sequence))};
    if (with_lineage) {
        mv3::attach_same_generation_lineage(pub, *previous.run_lineage);
    }
    return pub;
}

ProgramTransitionPublication make_large_first_pub(const std::string& run_id,
                                                  const RunBudget&   budget,
                                                  std::int64_t       time,
                                                  std::size_t        payload_bytes) {
    auto pub = mv3::with_run_data(mv3::first_pub(run_id, budget, time), [&](ProgramRunRecordData& data) {
        data.invocation.input = neograph::json{{"blob", std::string(payload_bytes, 'x')}};
    });
    mv3::attach_initial_lineage(pub);
    return pub;
}

TEST(SqliteV3KeptReviewR5, Finding10SmallestTestEventsTailBoundedByFrame) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r5-f10-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              guard(db_path);
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(8); });
    SQLiteProgramTransitionStore store(db_path, default_v3_options());
    exec_sql_text(SqliteStoreShadowAccess::database_handle(store), "PRAGMA synchronous = OFF;");

    const RunBudget   budget{1'000'000, 100'000, 100'000, 4, 100'000, 100'000, 4, 3, 64};
    const std::string run_id = "run-r5-5000";
    auto              head   = mv3::first_pub(run_id, budget, 10);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
    for (std::uint64_t seq = 2; seq <= 5000U; ++seq) {
        auto next = make_r5_step(run_id, head, seq, false);
        ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                  ProgramTransitionPublishResult::Published);
        head = std::move(next);
    }

    SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
    const auto events = store.load_events_sync(kOwner, run_id, 4999U);
    const auto fetch  = SqliteStoreShadowAccess::segment_fetch_stats(store);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].sequence, 5000U);
    EXPECT_LE(fetch.segments, tail_frame_segment_bound(8U, 4999U, 5000U));
}

TEST(SqliteV3KeptReviewR5, TailReadsBoundedByAnswerFramesAndReplayBoundsLiveDecodedSegments) {
    // Part A: tail reads across restart frame sizes {2, 8} stay bounded by the frames holding the answer.
    for (const std::uint64_t frame_k : {std::uint64_t{2}, std::uint64_t{8}}) {
        SCOPED_TRACE("frame_k=" + std::to_string(frame_k));
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r5-parta-");
        const std::string                                  db_path = dir.file("store.db");
        const ShadowHookGuard                              guard(db_path);
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path, [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });

        constexpr std::uint64_t kRunLen      = 400U;
        constexpr std::uint64_t kRelChildren = 300U;
        std::string             lin_id;
        std::string             lin_head_n_minus_1;
        std::string             lin_head_n;

        const std::string ev_run        = "run-r5-ev";
        const std::string eff_run       = "run-r5-eff";
        const std::string early_cmd_run = "run-r5-cmd-early";
        const std::string tail_cmd_run  = "run-r5-cmd-tail";
        const std::string dense_cmd_run = "run-r5-cmd-dense";
        const std::string lin_run       = "run-r5-lin";
        const std::string rel_parent    = "par-r5-rel";

        {
            SQLiteProgramTransitionStore store(db_path, default_v3_options());
            sqlite3* const               db = SqliteStoreShadowAccess::database_handle(store);
            exec_sql_text(db, "PRAGMA synchronous = OFF;");

            // 1. Events run of N segments (event sequence i at segment i).
            {
                auto head = mv3::first_pub(ev_run, mv3::solo_budget(), 10);
                ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
                for (std::uint64_t seq = 2; seq <= kRunLen; ++seq) {
                    auto next = make_r5_step(ev_run, head, seq, false);
                    ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                              ProgramTransitionPublishResult::Published);
                    head = std::move(next);
                }
            }

            // 2. Effects run where segments 1..N-2 have 0 effects and N-1, N have effects 1, 2.
            {
                auto head = mv3::first_pub(eff_run, mv3::solo_budget(), 10);
                ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
                for (std::uint64_t seq = 2; seq <= kRunLen - 2U; ++seq) {
                    auto next = mv3::next_pub(head, static_cast<std::int64_t>(10 * seq));
                    ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                              ProgramTransitionPublishResult::Published);
                    head = std::move(next);
                }
                const SqliteV3Codec write_codec(db, mv3::config_with_k(frame_k), false);
                const auto          append_direct = [&](const ProgramTransitionPublication& prev,
                                                        const ProgramTransitionPublication& pub) {
                    const auto                  vouched = rv3::vouch_publication(pub);
                    const tr::TransitionRequest req{kOwner, prev.journal_record.id, 1,   pub,  vouched.text(),
                                                    nullptr, nullptr,               nullptr, nullptr, true, &vouched};
                    tr::TransitionPlan          tplan;
                    const mv3::PublicationWrite write{req, tplan, std::nullopt, std::nullopt};
                    const SqliteLayoutSource    src(db, 1);
                    SqliteStage                 stage(db, 1);
                    const mv3::WritePlan wp = mv3::with_v3_read_scope(src, [&](mv3::V3ScopedLayout scoped_layout) { return mv3::plan_v3_publication(stage, scoped_layout, write_codec.write_env(), write); });
                    mv3::apply_v3_write_plan(stage, wp);
                    ASSERT_TRUE(commit_sqlite_stage(db, stage).ok());
                };
                auto e1 = mv3::with_run_data(mv3::next_pub(head, static_cast<std::int64_t>(10 * (kRunLen - 1U))),
                                             [](ProgramRunRecordData& d) { d.effect_sequence = 1U; });
                e1.effects = {{1U, mv3::pending_effect("r5-eff-1")}};
                append_direct(head, e1);
                head = std::move(e1);

                auto e2 = mv3::with_run_data(mv3::next_pub(head, static_cast<std::int64_t>(10 * kRunLen)),
                                             [](ProgramRunRecordData& d) { d.effect_sequence = 2U; });
                e2.effects = {{2U, mv3::pending_effect("r5-eff-2")}};
                append_direct(head, e2);
            }

            // 3a. Commands run with commands only in early segments 2 and 3, followed by empty tail up to N.
            {
                auto head = mv3::first_pub(early_cmd_run, mv3::solo_budget(), 10);
                ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
                for (std::uint64_t seq = 2; seq <= kRunLen; ++seq) {
                    auto next = mv3::next_pub(head, static_cast<std::int64_t>(10 * seq));
                    if (seq == 2U) {
                        next.commands = {mv3::command_for(early_cmd_run, 1U)};
                    } else if (seq == 3U) {
                        next.commands = {mv3::await_for(2U)};
                    }
                    ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                              ProgramTransitionPublishResult::Published);
                    head = std::move(next);
                }
            }

            // 3b. Commands run with commands only in tail segments N-1 and N.
            {
                auto head = mv3::first_pub(tail_cmd_run, mv3::solo_budget(), 10);
                ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
                for (std::uint64_t seq = 2; seq <= kRunLen; ++seq) {
                    auto next = mv3::next_pub(head, static_cast<std::int64_t>(10 * seq));
                    if (seq == kRunLen - 1U) {
                        next.commands = {mv3::command_for(tail_cmd_run, 1U)};
                    } else if (seq == kRunLen) {
                        next.commands = {mv3::await_for(2U)};
                    }
                    ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                              ProgramTransitionPublishResult::Published);
                    head = std::move(next);
                }
            }

            // 3c. Commands run with commands 1..N-1 in segments 2..N.
            {
                auto head = mv3::first_pub(dense_cmd_run, mv3::solo_budget(), 10);
                ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
                for (std::uint64_t seq = 2; seq <= kRunLen; ++seq) {
                    auto next     = mv3::next_pub(head, static_cast<std::int64_t>(10 * seq));
                    next.commands = {seq == 2U ? mv3::command_for(dense_cmd_run, 1U) : mv3::await_for(seq - 1U)};
                    ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                              ProgramTransitionPublishResult::Published);
                    head = std::move(next);
                }
            }

            // 4. Parent relation stream with 300 inserted child records.
            {
                const RunBudget parent_big{100'000'000, 100'000, 100'000, 4, 100'000, 100'000, 4, 3, 500};
                ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub(rel_parent, parent_big, 10)),
                          ProgramTransitionPublishResult::Published);
                for (std::uint64_t i = 0; i < kRelChildren; ++i) {
                    ASSERT_EQ(store.insert_child_relation_sync(
                                  kOwner, rel_parent, 1,
                                  mv3::child_record("kid-" + std::to_string(i), mv3::leaf_grant(), rel_parent, 1,
                                                    ProgramChildState::Publishing))
                                  .status,
                              ProgramChildRelationStatus::Applied);
                }
            }

            // 5. Lineage stream of N segments.
            {
                auto head = mv3::first_pub(lin_run, mv3::solo_budget(), 10);
                mv3::attach_initial_lineage(head);
                lin_id = head.run_lineage->lineage_id();
                ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
                for (std::uint64_t seq = 2; seq <= kRunLen; ++seq) {
                    auto next = make_r5_step(lin_run, head, seq, true);
                    if (seq == kRunLen - 1U) {
                        lin_head_n_minus_1 = next.run_lineage->id();
                    } else if (seq == kRunLen) {
                        lin_head_n = next.run_lineage->id();
                    }
                    ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                              ProgramTransitionPublishResult::Published);
                    head = std::move(next);
                }
            }
        }

        // Verify each tail read on a fresh uncached store so segment fetches reflect cold tail work.
        {
            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            SqliteStoreShadowAccess::reset_segment_fetch_stats(fresh);
            const auto ev1 = fresh.load_events_sync(kOwner, ev_run, kRunLen - 1U);
            const auto f1  = SqliteStoreShadowAccess::segment_fetch_stats(fresh);
            ASSERT_EQ(ev1.size(), 1U);
            EXPECT_EQ(ev1[0].sequence, kRunLen);
            EXPECT_LE(f1.segments, tail_frame_segment_bound(frame_k, kRunLen - 1U, kRunLen));

            SqliteStoreShadowAccess::reset_segment_fetch_stats(fresh);
            const auto ev2 = fresh.load_events_sync(kOwner, ev_run, kRunLen - frame_k - 1U);
            const auto f2  = SqliteStoreShadowAccess::segment_fetch_stats(fresh);
            ASSERT_EQ(ev2.size(), frame_k + 1U);
            EXPECT_EQ(ev2.front().sequence, kRunLen - frame_k);
            EXPECT_EQ(ev2.back().sequence, kRunLen);
            EXPECT_LE(f2.segments, tail_frame_segment_bound(frame_k, kRunLen - frame_k - 1U, kRunLen));
        }

        {
            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            SqliteStoreShadowAccess::reset_segment_fetch_stats(fresh);
            const auto eff1 = fresh.load_effects_sync(kOwner, eff_run, 1U);
            const auto f1   = SqliteStoreShadowAccess::segment_fetch_stats(fresh);
            ASSERT_EQ(eff1.size(), 1U);
            EXPECT_EQ(eff1[0].sequence(), 2U);
            EXPECT_LE(f1.segments, tail_frame_segment_bound(frame_k, kRunLen - 1U, kRunLen));
        }
        {
            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            SqliteStoreShadowAccess::reset_segment_fetch_stats(fresh);
            const auto eff0 = fresh.load_effects_sync(kOwner, eff_run, 0U);
            const auto f0   = SqliteStoreShadowAccess::segment_fetch_stats(fresh);
            ASSERT_EQ(eff0.size(), 2U);
            EXPECT_EQ(eff0[0].sequence(), 1U);
            EXPECT_EQ(eff0[1].sequence(), 2U);
            EXPECT_LE(f0.segments, tail_frame_segment_bound(frame_k, kRunLen - 2U, kRunLen));
        }

        {
            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            SqliteStoreShadowAccess::reset_segment_fetch_stats(fresh);
            const auto cmds = fresh.load_javascript_commands_sync(kOwner, early_cmd_run, 0U);
            const auto fc   = SqliteStoreShadowAccess::segment_fetch_stats(fresh);
            ASSERT_EQ(cmds.size(), 2U);
            EXPECT_EQ(cmds[0].sequence(), 1U);
            EXPECT_EQ(cmds[1].sequence(), 2U);
            EXPECT_LE(fc.segments, tail_frame_segment_bound(frame_k, 1U, 3U));
        }
        {
            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            SqliteStoreShadowAccess::reset_segment_fetch_stats(fresh);
            const auto cmds = fresh.load_javascript_commands_sync(kOwner, tail_cmd_run, 1U);
            const auto fc   = SqliteStoreShadowAccess::segment_fetch_stats(fresh);
            ASSERT_EQ(cmds.size(), 1U);
            EXPECT_EQ(cmds[0].sequence(), 2U);
            EXPECT_LE(fc.segments, tail_frame_segment_bound(frame_k, kRunLen - 1U, kRunLen));
        }
        {
            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            SqliteStoreShadowAccess::reset_segment_fetch_stats(fresh);
            const auto cmds = fresh.load_javascript_commands_sync(kOwner, dense_cmd_run, kRunLen - 2U);
            const auto fc   = SqliteStoreShadowAccess::segment_fetch_stats(fresh);
            ASSERT_EQ(cmds.size(), 1U);
            EXPECT_EQ(cmds[0].sequence(), kRunLen - 1U);
            EXPECT_LE(fc.segments, tail_frame_segment_bound(frame_k, kRunLen - 1U, kRunLen));
        }

        {
            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            SqliteStoreShadowAccess::reset_segment_fetch_stats(fresh);
            const auto latest_kid = fresh.load_child_relation_sync(kOwner, rel_parent, "kid-299");
            const auto fl         = SqliteStoreShadowAccess::segment_fetch_stats(fresh);
            ASSERT_TRUE(latest_kid.has_value());
            EXPECT_EQ(latest_kid->child_run_id(), "kid-299");
            EXPECT_LE(fl.segments, tail_frame_segment_bound(frame_k, kRelChildren, kRelChildren));
        }
        {
            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            SqliteStoreShadowAccess::reset_segment_fetch_stats(fresh);
            const auto early_kid = fresh.load_child_relation_sync(kOwner, rel_parent, "kid-1");
            const auto fe        = SqliteStoreShadowAccess::segment_fetch_stats(fresh);
            ASSERT_TRUE(early_kid.has_value());
            EXPECT_EQ(early_kid->child_run_id(), "kid-1");
            EXPECT_LE(fe.segments, tail_frame_segment_bound(frame_k, 2U, 2U));
        }

        {
            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            SqliteStoreShadowAccess::reset_segment_fetch_stats(fresh);
            const auto lh_n = fresh.load_lineage_head_sync(kOwner, lin_id, lin_head_n);
            const auto fh_n = SqliteStoreShadowAccess::segment_fetch_stats(fresh);
            ASSERT_TRUE(lh_n.has_value());
            EXPECT_EQ(lh_n->id(), lin_head_n);
            EXPECT_LE(fh_n.segments, tail_frame_segment_bound(frame_k, kRunLen, kRunLen));
        }
        {
            SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
            SqliteStoreShadowAccess::reset_segment_fetch_stats(fresh);
            const auto lh_prev = fresh.load_lineage_head_sync(kOwner, lin_id, lin_head_n_minus_1);
            const auto fh_prev = SqliteStoreShadowAccess::segment_fetch_stats(fresh);
            ASSERT_TRUE(lh_prev.has_value());
            EXPECT_EQ(lh_prev->id(), lin_head_n_minus_1);
            EXPECT_LE(fh_prev.segments, tail_frame_segment_bound(frame_k, kRunLen - 1U, kRunLen));
        }
    }

    // Part B: replay peak memory stays bounded across a 10x longer run (O(1) decoded segments live).
    ASSERT_TRUE(current_heap_bytes().has_value());
    const neograph::graph::test_support::UniqueTempDir mem_dir("neograph-sqlite-r5-partb-");
    const std::string                                  short_db = mem_dir.file("short.db");
    const std::string                                  long_db  = mem_dir.file("long.db");
    const ShadowHookGuard                              guard_short(short_db);
    const ShadowHookGuard                              guard_long(long_db);
    const std::string                                  mem_run = "run-r5-mem";

    const auto write_large_run = [&](const std::string& path, std::uint64_t count) {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(8); });
        SQLiteProgramTransitionStore store(path, default_v3_options());
        exec_sql_text(SqliteStoreShadowAccess::database_handle(store), "PRAGMA synchronous = OFF;");
        auto head = make_large_first_pub(mem_run, mv3::solo_budget(), 10, 32768U);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
        for (std::uint64_t seq = 2; seq <= count; ++seq) {
            auto next = make_r5_step(mem_run, head, seq, true);
            ASSERT_EQ(store.compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                      ProgramTransitionPublishResult::Published);
            head = std::move(next);
        }
    };
    write_large_run(short_db, 32U);
    write_large_run(long_db, 320U);

    std::size_t short_verify_delta = 0;
    std::size_t long_verify_delta  = 0;
    {
        SQLiteProgramTransitionStore s_read(short_db, uncached_v3_options());
        short_verify_delta = measure_peak_heap_delta(
            SqliteStoreShadowAccess::database_handle(s_read),
            [&] { s_read.verify_stored_history_sync(kOwner, mem_run); },
            SqliteStoreShadowAccess::reader_database_handle(s_read));
    }
    {
        SQLiteProgramTransitionStore l_read(long_db, uncached_v3_options());
        long_verify_delta = measure_peak_heap_delta(
            SqliteStoreShadowAccess::database_handle(l_read),
            [&] { l_read.verify_stored_history_sync(kOwner, mem_run); },
            SqliteStoreShadowAccess::reader_database_handle(l_read));
    }
    EXPECT_LT(long_verify_delta, 10ULL * 1024ULL * 1024ULL);
    EXPECT_LE(long_verify_delta, short_verify_delta + 4ULL * 1024ULL * 1024ULL);

    std::size_t short_events_delta = 0;
    std::size_t long_events_delta  = 0;
    {
        SQLiteProgramTransitionStore s_read(short_db, uncached_v3_options());
        short_events_delta = measure_peak_heap_delta(
            SqliteStoreShadowAccess::database_handle(s_read),
            [&] { EXPECT_EQ(s_read.load_events_sync(kOwner, mem_run, 0U).size(), 32U); },
            SqliteStoreShadowAccess::reader_database_handle(s_read));
    }
    {
        SQLiteProgramTransitionStore l_read(long_db, uncached_v3_options());
        long_events_delta = measure_peak_heap_delta(
            SqliteStoreShadowAccess::database_handle(l_read),
            [&] { EXPECT_EQ(l_read.load_events_sync(kOwner, mem_run, 0U).size(), 320U); },
            SqliteStoreShadowAccess::reader_database_handle(l_read));
    }
    EXPECT_LT(long_events_delta, 10ULL * 1024ULL * 1024ULL);
    EXPECT_LE(long_events_delta, short_events_delta + 4ULL * 1024ULL * 1024ULL);
}

TEST(SqliteV3KeptReviewR6, Finding4aSeededLayoutDuplicateEffectReturnsUniqueKeyTaken) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r6-4a-dup-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              guard(db_path);
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore store(db_path, default_v3_options());
    sqlite3* const               db = SqliteStoreShadowAccess::database_handle(store);
    const SqliteV3Codec          write_codec(db, mv3::config_with_k(4), true);

    const std::string run_id = "run-r6-4a-dup";
    auto              p1 = mv3::with_run_data(mv3::first_pub(run_id, mv3::solo_budget(), 10),
                                              [](ProgramRunRecordData& d) { d.effect_sequence = 1U; });
    p1.effects = {{1U, mv3::pending_effect("eff-4a-1")}};
    {
        const auto                  vouched = rv3::vouch_publication(p1);
        const tr::TransitionRequest req{kOwner, {}, 1, p1, vouched.text(), nullptr, nullptr, nullptr, nullptr, true,
                                        &vouched};
        tr::TransitionPlan          tplan;
        const mv3::PublicationWrite write{req, tplan, std::nullopt, std::nullopt};
        const SqliteLayoutSource    source(db, 1);
        SqliteStage                 stage1(db, 1);
        const mv3::WritePlan        wp1 = mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) { return mv3::plan_v3_publication(stage1, scoped_layout, write_codec.write_env(), write); });
        mv3::apply_v3_write_plan(stage1, wp1);
        ASSERT_TRUE(commit_sqlite_stage(db, stage1).ok());
    }

    auto p2 = mv3::with_run_data(mv3::next_pub(p1, 20), [](ProgramRunRecordData& d) { d.effect_sequence = 2U; });
    p2.effects = {{2U, mv3::pending_effect("eff-4a-1")}};
    const auto                  vouched2 = rv3::vouch_publication(p2);
    const tr::TransitionRequest req2{kOwner, p1.journal_record.id, 1,   p2,  vouched2.text(),
                                     nullptr, nullptr,               nullptr, nullptr, true, &vouched2};
    tr::TransitionPlan          tplan2;
    const mv3::PublicationWrite write2{req2, tplan2, std::nullopt, std::nullopt};
    const SqliteLayoutSource    source(db, 1);
    SqliteStage                 stage2(db, 1);
    const mv3::WritePlan        wp2 = mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) { return mv3::plan_v3_publication(stage2, scoped_layout, write_codec.write_env(), write2); });
    mv3::apply_v3_write_plan(stage2, wp2);

    const SqliteCommitResult res = commit_sqlite_stage(db, stage2, SqliteWriteOptions{.seeded_layout = &source});
    EXPECT_FALSE(res.ok());
    EXPECT_EQ(res.verdict.kind, mv3::VerdictKind::UniqueKeyTaken);
    EXPECT_EQ(res.verdict.index, std::optional<mv3::IndexKind>(mv3::IndexKind::EffectId));
}

TEST(SqliteV3KeptReviewR6, Finding4aSeededLayoutStaleReadRefReturnsRefMismatch) {
    class StaleParentRefLayout final : public mv3::V3LayoutSource {
    public:
        StaleParentRefLayout(const mv3::V3LayoutSource& inner,
                             std::uint64_t              parent_ord,
                             mv3::RunRef                stale_ref) noexcept
            : inner_(inner), parent_ord_(parent_ord), stale_ref_(std::move(stale_ref)) {}

        [[nodiscard]] std::uint64_t serial() const noexcept override { return inner_.serial(); }
        [[nodiscard]] bool          has_external_writers() const noexcept override {
            return inner_.has_external_writers();
        }
        [[nodiscard]] std::optional<std::uint64_t> data_version() const override { return inner_.data_version(); }
        [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view scope) const override {
            return inner_.find_owner(scope);
        }
        [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t owner, std::string_view id) const override {
            return inner_.find_run(owner, id);
        }
        [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t owner,
                                                                std::string_view id) const override {
            return inner_.find_lineage(owner, id);
        }
        [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run_ord) const override {
            return inner_.run_owner(run_ord);
        }
        [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lin_ord) const override {
            return inner_.lineage_owner(lin_ord);
        }
        [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t run_ord) const override {
            return inner_.run_lineage(run_ord);
        }
        [[nodiscard]] bool has_owner(std::uint64_t owner_ord) const override { return inner_.has_owner(owner_ord); }
        [[nodiscard]] std::uint64_t next_ordinal(mv3::OrdinalSpace space) const override {
            return inner_.next_ordinal(space);
        }
        [[nodiscard]] std::optional<mv3::RunRef> run_ref(std::uint64_t run_ord) const override {
            if (run_ord == parent_ord_) return stale_ref_;
            return inner_.run_ref(run_ord);
        }
        [[nodiscard]] std::optional<mv3::RelationRef> relation_ref(mv3::RelationSubject subj) const override {
            return inner_.relation_ref(subj);
        }
        [[nodiscard]] std::optional<mv3::LineageRef> lineage_ref(std::uint64_t lin_ord) const override {
            return inner_.lineage_ref(lin_ord);
        }
        [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t owner,
                                                                     std::uint64_t run,
                                                                     std::string_view d) const override {
            return inner_.effect_id_segment(owner, run, d);
        }
        [[nodiscard]] std::optional<std::uint64_t> capsule_segment(std::uint64_t owner,
                                                                   std::uint64_t source_run,
                                                                   std::string_view d) const override {
            return inner_.capsule_segment(owner, source_run, d);
        }
        [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(std::uint64_t owner,
                                                                          std::uint64_t run,
                                                                          std::string_view d) const override {
            return inner_.synthesis_head_segment(owner, run, d);
        }
        [[nodiscard]] std::optional<mv3::GenerationLocator> generation(std::uint64_t owner,
                                                                       std::uint64_t lineage,
                                                                       std::uint64_t gen) const override {
            return inner_.generation(owner, lineage, gen);
        }
        [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t owner,
                                                                 mv3::RelationSubject parent,
                                                                 std::uint64_t child_run) const override {
            return inner_.child_segment(owner, parent, child_run);
        }
        [[nodiscard]] bool has_child_row(std::uint64_t owner,
                                         mv3::RelationSubject parent,
                                         std::uint64_t child_run,
                                         std::uint64_t seq) const override {
            return inner_.has_child_row(owner, parent, child_run, seq);
        }
        [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> children_of(
            std::uint64_t owner, mv3::RelationSubject parent) const override {
            return inner_.children_of(owner, parent);
        }
        [[nodiscard]] std::optional<mv3::StoredSegmentColumns> segment_columns(
            const rv3::SegmentKey& key) const override {
            return inner_.segment_columns(key);
        }
        [[nodiscard]] std::optional<std::uint64_t> head_sequence(rv3::StreamKind kind,
                                                                 std::uint64_t subject) const override {
            return inner_.head_sequence(kind, subject);
        }
        [[nodiscard]] std::optional<rv3::StreamHead> head(rv3::StreamKind kind,
                                                          std::uint64_t subject) const override {
            return inner_.head(kind, subject);
        }
        [[nodiscard]] std::unique_ptr<rv3::SegmentSource> open_write_source(
            std::span<const mv3::StreamId> streams) const override {
            return inner_.open_write_source(streams);
        }
        [[nodiscard]] std::unique_ptr<rv3::SegmentSource> open_point_read_source(
            const rv3::SegmentKey& target) const override {
            return inner_.open_point_read_source(target);
        }
        [[nodiscard]] std::unique_ptr<rv3::SegmentSource> open_replay_source(mv3::StreamId stream) const override {
            return inner_.open_replay_source(stream);
        }
        [[nodiscard]] std::optional<mv3::SharedBlobRow> find_shared_blob(std::uint64_t    owner_ordinal,
                                                                         std::string_view digest) const override {
            return inner_.find_shared_blob(owner_ordinal, digest);
        }
        [[nodiscard]] bool has_segment_blob_edge(std::uint64_t    owner_ordinal,
                                                 rv3::StreamKind  src_stream_kind,
                                                 std::uint64_t    src_subject_ordinal,
                                                 std::uint64_t    src_sequence,
                                                 std::string_view blob_digest) const override {
            return inner_.has_segment_blob_edge(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence,
                                                blob_digest);
        }

    private:
        const mv3::V3LayoutSource& inner_;
        std::uint64_t              parent_ord_ = 0;
        mv3::RunRef                stale_ref_;
    };

    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r6-4a-readref-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              guard(db_path);
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore store(db_path, default_v3_options());

    const std::string parent = "par-r6-4a";
    const auto        p1     = mv3::first_pub(parent, mv3::parent_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, p1), ProgramTransitionPublishResult::Published);

    const auto reads = SqliteStoreShadowAccess::make_transition_reads(store, kOwner);
    const auto kid   = mv3::child_record("kid-r6-4a", mv3::leaf_grant(), parent, 1, ProgramChildState::Publishing);
    const auto rel_plan = tr::plan_relation_insert(*reads, kOwner, parent, 1, kid, false);
    ASSERT_EQ(rel_plan.status, ProgramChildRelationStatus::Applied);
    ASSERT_TRUE(rel_plan.parent_read.has_value());

    sqlite3* const           db = SqliteStoreShadowAccess::database_handle(store);
    const SqliteV3Codec      write_codec(db, mv3::config_with_k(4), false);
    const SqliteLayoutSource source(db, 1);
    const auto               owner_ord  = source.find_owner(kOwner);
    const auto               parent_ord = source.find_run(*owner_ord, parent);
    ASSERT_TRUE(parent_ord.has_value());
    const auto p1_ref = source.run_ref(*parent_ord);
    ASSERT_TRUE(p1_ref.has_value());

    SqliteStage              rel_stage(db, 1);
    const mv3::RelationWrite rel_write{kOwner, *rel_plan.row, *rel_plan.head, std::nullopt, rel_plan.parent_read};
    const mv3::WritePlan     rel_wp = mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) { return mv3::plan_v3_relation(rel_stage, scoped_layout, write_codec.write_env(), rel_write); });
    mv3::apply_v3_write_plan(rel_stage, rel_wp);

    ASSERT_EQ(store.compare_publish_sync(kOwner, p1.journal_record.id, 1, mv3::next_pub(p1, 20)),
              ProgramTransitionPublishResult::Published);

    const StaleParentRefLayout stale_seeded(source, *parent_ord, *p1_ref);
    const SqliteCommitResult   res =
        commit_sqlite_stage(db, rel_stage, SqliteWriteOptions{.seeded_layout = &stale_seeded});
    EXPECT_FALSE(res.ok());
    EXPECT_EQ(res.verdict.kind, mv3::VerdictKind::RefMismatch);
}

TEST(SqliteV3KeptReviewR6, Finding4bApplySqliteWritePlanAdvancesKeptStreams) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r6-4b-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              guard(db_path);
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore store(db_path, default_v3_options());

    const std::string run_id = "run-r6-4b";
    const auto        s1     = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, s1), ProgramTransitionPublishResult::Published);

    sqlite3* const           db = SqliteStoreShadowAccess::database_handle(store);
    SqliteV3Codec            codec(db, mv3::config_with_k(4), true);
    const SqliteLayoutSource source(db, 1);
    const auto               s2      = mv3::next_pub(s1, 20);
    const auto               vouched = rv3::vouch_publication(s2);
    const tr::TransitionRequest req{kOwner, s1.journal_record.id, 1, s2, vouched.text(), nullptr, nullptr, nullptr,
                                    nullptr, true,                &vouched};
    tr::TransitionPlan          tplan;
    const mv3::PublicationWrite write{req, tplan, std::nullopt, std::nullopt};
    SqliteStage                 plan_stage(db, 1);
    const mv3::WritePlan        plan = mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) { return mv3::plan_v3_publication(plan_stage, scoped_layout, codec.write_env(), write); });

    const SqliteCommitResult res = apply_sqlite_write_plan(db, plan);
    ASSERT_TRUE(res.ok());
    const auto kept = codec.kept_streams();
    ASSERT_EQ(kept.size(), 1U);
    EXPECT_EQ(kept[0].head_sequence, 2U);
}

TEST(SqliteV3KeptReviewR6, Finding5KeptTablePutBadAllocPreservesBudgetAndBytes) {
    std::size_t frame_bytes = 0;
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r6-5-probe-");
        const std::string                                  db_path = dir.file("probe.db");
        const ShadowHookGuard                              guard(db_path);
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        SQLiteProgramTransitionStore probe(db_path, default_v3_options());
        ASSERT_EQ(probe.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("run-probe", mv3::solo_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
        frame_bytes = SqliteStoreShadowAccess::scope_stats(probe).kept_bytes;
    }
    ASSERT_GT(frame_bytes, 0U);
    const std::size_t budget = 2U * frame_bytes;

    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r6-5-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              guard(db_path);
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path, [budget](rv3::Configuration& cfg) { cfg = config_with_budget(4, static_cast<std::int64_t>(budget)); });
    SQLiteProgramTransitionStore store(db_path, default_v3_options());

    const auto pub1 = mv3::with_run_data(mv3::first_pub("run-1", mv3::solo_budget(), 10), [](ProgramRunRecordData& d) {
        d.invocation.input = neograph::json{{"pad", std::string(256, 'a')}};
    });
    SqliteStoreShadowAccess::arm_next_kept_map_bad_alloc(store);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, pub1), ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(store).empty());
    EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(store).kept_streams, 0U);
    EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(store).kept_bytes, 0U);

    const auto pub2 = mv3::first_pub("run-2", mv3::solo_budget(), 20);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, pub2), ProgramTransitionPublishResult::Published);

    const auto pub3 = mv3::with_run_data(mv3::first_pub("run-3", mv3::solo_budget(), 30), [](ProgramRunRecordData& d) {
        d.invocation.input = neograph::json{{"pad", std::string(256, 'b')}};
    });
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, pub3), ProgramTransitionPublishResult::Published);

    const auto stats   = SqliteStoreShadowAccess::scope_stats(store);
    const auto streams = SqliteStoreShadowAccess::kept_streams(store);
    std::size_t sum    = 0;
    for (const auto& s : streams) {
        sum += s.byte_size();
    }
    EXPECT_LE(stats.kept_bytes, budget);
    EXPECT_EQ(stats.kept_streams, streams.size());
    EXPECT_EQ(stats.kept_bytes, sum);

    ASSERT_EQ(store.compare_publish_sync(kOwner, pub2.journal_record.id, 1, mv3::terminal_pub(pub2, 40)),
              ProgramTransitionPublishResult::Published);
    EXPECT_LE(SqliteStoreShadowAccess::scope_stats(store).kept_bytes, budget);
}

TEST(SqliteV3KeptReviewR6, Finding8TakeoverDropsOwnHeadHintInV3) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r6-8-");
    const std::string                                  db_path = dir.file("store.db");
    SQLiteProgramTransitionStore                       store(db_path, default_v3_options());

    auto s1 = mv3::first_pub("run-8", mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(s1);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, s1), ProgramTransitionPublishResult::Published);
    ASSERT_TRUE(store.own_head_hint(kOwner, "run-8").has_value());

    ASSERT_EQ(store.compare_publish_takeover_sync(kOwner, "run-8", s1.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(store.own_head_hint(kOwner, "run-8").has_value());
}

// ---------------------------------------------------------------------------------------------------------------------
// Revision 3 (R7): an unknown data version never counts as unchanged
// ---------------------------------------------------------------------------------------------------------------------

class UnknownDataVersionLayout final : public mv3::V3LayoutSource {
public:
    explicit UnknownDataVersionLayout(const mv3::V3LayoutSource& inner) noexcept : inner_(inner) {}

    [[nodiscard]] std::uint64_t                serial() const noexcept override { return inner_.serial(); }
    [[nodiscard]] bool                         has_external_writers() const noexcept override { return true; }
    [[nodiscard]] std::optional<std::uint64_t> data_version() const override { return std::nullopt; }

    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const override {
        return inner_.find_owner(owner_scope);
    }
    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t owner, std::string_view run_id) const override {
        return inner_.find_run(owner, run_id);
    }
    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t owner,
                                                            std::string_view lineage_id) const override {
        return inner_.find_lineage(owner, lineage_id);
    }
    [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run_ordinal) const override {
        return inner_.run_owner(run_ordinal);
    }
    [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage_ordinal) const override {
        return inner_.lineage_owner(lineage_ordinal);
    }
    [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t run_ordinal) const override {
        return inner_.run_lineage(run_ordinal);
    }
    [[nodiscard]] bool has_owner(std::uint64_t owner_ordinal) const override { return inner_.has_owner(owner_ordinal); }
    [[nodiscard]] std::uint64_t next_ordinal(mv3::OrdinalSpace space) const override {
        return inner_.next_ordinal(space);
    }
    [[nodiscard]] std::optional<mv3::RunRef> run_ref(std::uint64_t run_ordinal) const override {
        return inner_.run_ref(run_ordinal);
    }
    [[nodiscard]] std::optional<mv3::RelationRef> relation_ref(mv3::RelationSubject subject) const override {
        return inner_.relation_ref(subject);
    }
    [[nodiscard]] std::optional<mv3::LineageRef> lineage_ref(std::uint64_t lineage_ordinal) const override {
        return inner_.lineage_ref(lineage_ordinal);
    }
    [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t owner,
                                                                 std::uint64_t run,
                                                                 std::string_view digest) const override {
        return inner_.effect_id_segment(owner, run, digest);
    }
    [[nodiscard]] std::optional<std::uint64_t> capsule_segment(std::uint64_t owner,
                                                               std::uint64_t source_run,
                                                               std::string_view digest) const override {
        return inner_.capsule_segment(owner, source_run, digest);
    }
    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(std::uint64_t owner,
                                                                      std::uint64_t run,
                                                                      std::string_view digest) const override {
        return inner_.synthesis_head_segment(owner, run, digest);
    }
    [[nodiscard]] std::optional<mv3::GenerationLocator> generation(std::uint64_t owner,
                                                                   std::uint64_t lineage,
                                                                   std::uint64_t gen) const override {
        return inner_.generation(owner, lineage, gen);
    }
    [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t owner,
                                                             mv3::RelationSubject parent,
                                                             std::uint64_t child_run) const override {
        return inner_.child_segment(owner, parent, child_run);
    }
    [[nodiscard]] bool has_child_row(std::uint64_t owner,
                                     mv3::RelationSubject parent,
                                     std::uint64_t child_run,
                                     std::uint64_t seq) const override {
        return inner_.has_child_row(owner, parent, child_run, seq);
    }
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> children_of(
        std::uint64_t owner, mv3::RelationSubject parent) const override {
        return inner_.children_of(owner, parent);
    }
    [[nodiscard]] std::optional<mv3::StoredSegmentColumns> segment_columns(
        const rv3::SegmentKey& key) const override {
        return inner_.segment_columns(key);
    }
    [[nodiscard]] std::optional<std::uint64_t> head_sequence(rv3::StreamKind kind,
                                                             std::uint64_t subject) const override {
        return inner_.head_sequence(kind, subject);
    }
    [[nodiscard]] std::optional<rv3::StreamHead> head(rv3::StreamKind kind,
                                                      std::uint64_t subject) const override {
        return inner_.head(kind, subject);
    }
    [[nodiscard]] std::unique_ptr<rv3::SegmentSource> open_write_source(
        std::span<const mv3::StreamId> streams) const override {
        return inner_.open_write_source(streams);
    }
    [[nodiscard]] std::unique_ptr<rv3::SegmentSource> open_point_read_source(
        const rv3::SegmentKey& target) const override {
        return inner_.open_point_read_source(target);
    }
    [[nodiscard]] std::unique_ptr<rv3::SegmentSource> open_replay_source(mv3::StreamId stream) const override {
        return inner_.open_replay_source(stream);
    }
    [[nodiscard]] std::optional<mv3::SharedBlobRow> find_shared_blob(std::uint64_t    owner_ordinal,
                                                                     std::string_view digest) const override {
        return inner_.find_shared_blob(owner_ordinal, digest);
    }
    [[nodiscard]] bool has_segment_blob_edge(std::uint64_t    owner_ordinal,
                                             rv3::StreamKind  src_stream_kind,
                                             std::uint64_t    src_subject_ordinal,
                                             std::uint64_t    src_sequence,
                                             std::string_view blob_digest) const override {
        return inner_.has_segment_blob_edge(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence,
                                            blob_digest);
    }

private:
    const mv3::V3LayoutSource& inner_;
};

TEST(SqliteV3KeptReviewR7, UnreadableDataVersionFailsWithTypedReasonAndNeverUsesKeptEntry) {
    const auto expect_dv_unavailable = [](std::string_view label, auto&& fn) {
        try {
            (void)fn();
            ADD_FAILURE() << label << ": expected SqliteV3Error(DataVersionUnavailable)";
        } catch (const SqliteV3Error& err) {
            EXPECT_EQ(err.reason(), SqliteV3ErrorReason::DataVersionUnavailable) << label << ": " << err.what();
        } catch (const std::exception& err) {
            ADD_FAILURE() << label << ": unexpected exception: " << err.what();
        }
    };

    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r7-dv-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              guard(db_path);

    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore store(db_path, default_v3_options());

    auto s1 = mv3::first_pub("run-r7", mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(s1);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, s1), ProgramTransitionPublishResult::Published);

    const auto par = mv3::first_pub("par-r7", mv3::parent_budget(), 15);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, par), ProgramTransitionPublishResult::Published);
    const auto kid = mv3::child_record("kid-r7", mv3::leaf_grant(), "par-r7", 1, ProgramChildState::Publishing);
    ASSERT_EQ(store.insert_child_relation_sync(kOwner, "par-r7", 1, kid).status, ProgramChildRelationStatus::Applied);
    ASSERT_EQ(SqliteStoreShadowAccess::kept_streams(store).size(), 4U);

    // Other store instances on the same database remain unaffected when only `store` hits the fault seam.
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore other_store(db_path, default_v3_options());

    SqliteStoreShadowAccess::set_data_version_unavailable(store, true);
    const auto other_loaded = other_store.load_sync(kOwner, "run-r7");
    ASSERT_TRUE(other_loaded.has_value());
    EXPECT_EQ(other_loaded->id(), s1.run_record.id());

    const auto before_stats = SqliteStoreShadowAccess::scope_stats(store);
    const auto before_kept  = SqliteStoreShadowAccess::kept_streams(store);

    expect_dv_unavailable("load_sync", [&] { return store.load_sync(kOwner, "run-r7"); });
    expect_dv_unavailable("latest_sync", [&] { return store.latest_sync(kOwner, "run-r7"); });
    expect_dv_unavailable("load_run_publication_head_sync",
                          [&] { return store.load_run_publication_head_sync(kOwner, "run-r7"); });
    expect_dv_unavailable("load_lineage_sync",
                          [&] { return store.load_lineage_sync(kOwner, s1.run_lineage->lineage_id()); });
    expect_dv_unavailable("load_child_relation_head_sync",
                          [&] { return store.load_child_relation_head_sync(kOwner, "par-r7"); });

    auto s2 = mv3::next_pub(s1, 20);
    mv3::attach_same_generation_lineage(s2, *s1.run_lineage);
    expect_dv_unavailable("compare_publish_sync",
                          [&] { return store.compare_publish_sync(kOwner, s1.journal_record.id, 1, s2); });

    const auto after_delta = delta_of(before_stats, SqliteStoreShadowAccess::scope_stats(store));
    EXPECT_EQ(after_delta.kept, 0U);
    expect_same_kept_table(before_kept, SqliteStoreShadowAccess::kept_streams(store), "unreadable data_version");

    // Cold reads when data_version cannot be read also fail with DataVersionUnavailable and keep nothing.
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore cold_store(db_path, default_v3_options());
    SqliteStoreShadowAccess::set_data_version_unavailable(cold_store, true);
    expect_dv_unavailable("cold_store.load_sync", [&] { return cold_store.load_sync(kOwner, "run-r7"); });
    EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(cold_store).empty());

    // SQLite returning 0 rows for PRAGMA data_version also throws DataVersionUnavailable; unblocked it returns a number
    // regardless of layout_serial.
    {
        const ReadOnlySqlite ro(db_path);
        ASSERT_EQ(sqlite3_set_authorizer(
                      ro.db,
                      [](void*, int action, const char* arg1, const char*, const char*, const char*) -> int {
                          if (action == SQLITE_PRAGMA && arg1 != nullptr &&
                              std::string_view(arg1) == "data_version") {
                              return SQLITE_IGNORE;
                          }
                          return SQLITE_OK;
                      },
                      nullptr),
                  SQLITE_OK);
        const SqliteLayoutSource ro_source_1(ro.db, 1);
        const SqliteLayoutSource ro_source_0(ro.db, 0);
        EXPECT_TRUE(ro_source_1.has_external_writers());
        EXPECT_TRUE(ro_source_0.has_external_writers());
        expect_dv_unavailable("authorizer no-row serial=1", [&] { return ro_source_1.data_version(); });
        expect_dv_unavailable("authorizer no-row serial=0", [&] { return ro_source_0.data_version(); });

        ASSERT_EQ(sqlite3_set_authorizer(ro.db, nullptr, nullptr), SQLITE_OK);
        EXPECT_TRUE(ro_source_1.data_version().has_value());
        EXPECT_TRUE(ro_source_0.data_version().has_value());
    }

    // Clearing the fault restores kept-frame hits without digest checks.
    SqliteStoreShadowAccess::set_data_version_unavailable(store, false);
    {
        const auto before  = SqliteStoreShadowAccess::scope_stats(store);
        const auto loaded  = store.load_sync(kOwner, "run-r7");
        const auto delta   = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(loaded->id(), s1.run_record.id());
        EXPECT_GE(delta.kept, 1U);
        EXPECT_EQ(delta.digest_checks, 0U);
    }

    // In-memory layout has no external writers, answers "none" for data_version, and still uses its kept entries.
    {
        mv3::MemoryV3Storage             mem(mv3::config_with_k(4), mv3::LayoutOptions{3}, mv3::KeptScopeOptions{1 << 20});
        const mv3::MemoryV3LayoutAdapter adapter(mem.layout());
        EXPECT_FALSE(adapter.has_external_writers());
        EXPECT_FALSE(adapter.data_version().has_value());

        const auto m1       = mv3::first_pub("run-mem-r7", mv3::solo_budget(), 10);
        const auto vouched1 = rv3::vouch_publication(m1);
        const tr::TransitionRequest req1{kOwner, "",      1,       m1,      vouched1.text(), nullptr,
                                         nullptr, nullptr, nullptr, true,    &vouched1};
        tr::TransitionPlan          tplan1;
        const mv3::PublicationWrite write1{req1, tplan1, std::nullopt, std::nullopt};
        auto                        stage1 = mem.codec().write_publication(mem.layout(), write1);
        const auto                  v1     = stage1.check();
        ASSERT_TRUE(v1.ok()) << v1.detail;
        ASSERT_TRUE(stage1.commit());

        const auto before = mem.codec().scope_stats();
        const auto loaded = mv3::V3Reader(mv3::make_v3_codec_env(mem.codec()), adapter).run(kOwner, "run-mem-r7");
        const auto delta  = delta_of(before, mem.codec().scope_stats());
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(loaded->id(), m1.run_record.id());
        EXPECT_GE(delta.kept, 1U);
        EXPECT_EQ(delta.cold, 0U);
    }
}

TEST(SqliteV3KeptReviewR7, UnknownDataVersionOnExternalWriterLayoutNeverCountsAsUnchanged) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r7-unknown-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              guard(db_path);

    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore store(db_path, default_v3_options());

    const auto s1 = mv3::first_pub("run-r7-none", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, s1), ProgramTransitionPublishResult::Published);
    const auto s2 = mv3::next_pub(s1, 20);
    ASSERT_EQ(store.compare_publish_sync(kOwner, s1.journal_record.id, 1, s2),
              ProgramTransitionPublishResult::Published);

    const ReadOnlySqlite     ro(db_path);
    const SqliteLayoutSource base_source(ro.db, 1);
    UnknownDataVersionLayout unknown_layout(base_source);

    // 1. A cold read on an external-writer layout with unknown data_version keeps nothing and never hits kept frames.
    {
        SqliteV3Codec codec(ro.db, mv3::config_with_k(4), false);
        const auto    first = mv3::V3Reader(codec.env(true), unknown_layout).run(kOwner, "run-r7-none");
        ASSERT_TRUE(first.has_value());
        EXPECT_EQ(first->id(), s2.run_record.id());
        EXPECT_TRUE(codec.kept_streams().empty());

        const auto before = codec.scope_stats();
        const auto second = mv3::V3Reader(codec.env(true), unknown_layout).run(kOwner, "run-r7-none");
        const auto delta  = delta_of(before, codec.scope_stats());
        ASSERT_TRUE(second.has_value());
        EXPECT_EQ(second->id(), s2.run_record.id());
        EXPECT_EQ(delta.kept, 0U);
        EXPECT_GE(delta.cold, 1U);
    }

    // 2. Even if an entry with data_version = std::nullopt is in KeptTable, cur_dv = std::nullopt never matches it.
    {
        mv3::MemoryV3Codec mem_codec(mv3::config_with_k(4), mv3::KeptScopeOptions{1 << 20});
        const auto         warm = mv3::V3Reader(mv3::make_v3_codec_env(mem_codec), base_source).run(kOwner, "run-r7-none");
        ASSERT_TRUE(warm.has_value());
        auto entries = mem_codec.kept_streams();
        ASSERT_EQ(entries.size(), 1U);
        entries[0].data_version = std::nullopt;
        mem_codec.drop_kept_scopes();
        mem_codec.keep_stream(entries[0]);

        const auto before = mem_codec.scope_stats();
        const auto read   = mv3::V3Reader(mv3::make_v3_codec_env(mem_codec), unknown_layout).run(kOwner, "run-r7-none");
        const auto delta  = delta_of(before, mem_codec.scope_stats());
        ASSERT_TRUE(read.has_value());
        EXPECT_EQ(read->id(), s2.run_record.id());
        EXPECT_EQ(delta.kept, 0U);
        EXPECT_GE(delta.cold, 1U);
        EXPECT_EQ(delta.digest_checks, 0U);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Revision 4 (R8): kept frame validation over every segment in the frame (not head-only)
// ---------------------------------------------------------------------------------------------------------------------

TEST(SqliteV3KeptReviewR8, TwoBranchEqualHeadSegmentRestoreRebuildsColdInBothJournalModes) {
    mv3::ScopedSimulatedClock clock;

    const auto make_opts = [](SQLiteProgramTransitionStore::Options::JournalMode mode) {
        SQLiteProgramTransitionStore::Options opts = uncached_v3_options();
        opts.journal_mode                          = mode;
        return opts;
    };

    const auto save_backup_to_file = [&](SQLiteProgramTransitionStore& src, const fs::path& dst_path) {
        sqlite3* dst_db = nullptr;
        ASSERT_EQ(sqlite3_open_v2(dst_path.string().c_str(), &dst_db,
                                  SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr),
                  SQLITE_OK);
        copy_sqlite_database(dst_db, SqliteStoreShadowAccess::database_handle(src));
        ASSERT_EQ(sqlite3_close(dst_db), SQLITE_OK);
    };

    const auto restore_via_second_connection = [&](const fs::path&                                    target_path,
                                                   SQLiteProgramTransitionStore&                      branch_src,
                                                   SQLiteProgramTransitionStore::Options::JournalMode mode) {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            target_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        SQLiteProgramTransitionStore writer_b(target_path.string(), make_opts(mode));
        copy_sqlite_database(SqliteStoreShadowAccess::database_handle(writer_b),
                             SqliteStoreShadowAccess::database_handle(branch_src));
    };

    for (const auto mode : {SQLiteProgramTransitionStore::Options::JournalMode::Rollback,
                            SQLiteProgramTransitionStore::Options::JournalMode::Wal}) {
        SCOPED_TRACE(mode == SQLiteProgramTransitionStore::Options::JournalMode::Wal ? "JournalMode::Wal"
                                                                                      : "JournalMode::Rollback");

        // 1. Run stream: two branches with different segment 1 (lease_a vs lease_b) and byte-identical segment 2.
        {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r8-run-");
            const neograph::graph::test_support::UniqueTempDir ctrl_dir("neograph-sqlite-r8-run-ctrl-");
            const fs::path                                     db_path     = dir.path() / "store.db";
            const fs::path                                     branch_path = dir.path() / "branch.db";
            const fs::path                                     ctrl_path   = ctrl_dir.path() / "ctrl.db";
            const ShadowHookGuard                              guard_db(db_path.string());
            const ShadowHookGuard                              guard_branch(branch_path.string());
            const ShadowHookGuard                              guard_ctrl(ctrl_path.string());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore store(db_path.string(), make_opts(mode));

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                ctrl_path.string(), [](rv3::Configuration& cfg) { cfg = config_with_budget(4, 0); });
            SQLiteProgramTransitionStore ctrl(ctrl_path.string(), make_opts(mode));

            const auto seed = mv3::first_pub("run-r8-seed", mv3::solo_budget(), 10);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, seed), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, seed), ProgramTransitionPublishResult::Published);

            save_backup_to_file(store, branch_path);

            const auto start = mv3::with_run_data(mv3::first_pub("run-r8-1", mv3::solo_budget(), 10),
                                                  [](ProgramRunRecordData& d) {
                                                      d.recorded_binding_set_fingerprint = mv3::digest('4');
                                                  });
            const auto lease_a = mv3::lease_for(start, mv3::digest('6'));
            const auto lease_b = mv3::lease_for(start, mv3::digest('7'));
            ASSERT_NE(lease_a.id(), lease_b.id());

            auto second = mv3::with_run_data(mv3::next_pub(start, 10),
                                             [](ProgramRunRecordData& d) { d.event_sequence = 2; });
            second.events = {mv3::make_event("run-r8-1", 2, ProgramEventKind::Started,
                                             ProgramStartedEvent{mv3::solo_budget()}, 10, 1)};

            auto third = mv3::with_run_data(mv3::next_pub(second, 10),
                                            [](ProgramRunRecordData& d) { d.event_sequence = 3; });
            third.events = {mv3::make_event("run-r8-1", 3, ProgramEventKind::Started,
                                            ProgramStartedEvent{mv3::solo_budget()}, 10, 1)};
            const auto lease_a_3 = mv3::lease_for(third, mv3::digest('6'));
            ASSERT_EQ(lease_a_3.id(), lease_a.id());

            ASSERT_EQ(store.compare_publish_execution_sync(kOwner, {}, 1, start, std::nullopt, lease_a),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(store.compare_publish_execution_sync(kOwner, start.journal_record.id, 1, second, lease_a,
                                                           std::nullopt),
                      ProgramTransitionPublishResult::Published);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                branch_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore branch_store(branch_path.string(), make_opts(mode));
            ASSERT_EQ(branch_store.compare_publish_execution_sync(kOwner, {}, 1, start, std::nullopt, lease_b),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(branch_store.compare_publish_execution_sync(kOwner, start.journal_record.id, 1, second, lease_b,
                                                                  std::nullopt),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_execution_sync(kOwner, {}, 1, start, std::nullopt, lease_b),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_execution_sync(kOwner, start.journal_record.id, 1, second, lease_b,
                                                          std::nullopt),
                      ProgramTransitionPublishResult::Published);

            // Confirm segment 2 is byte-for-byte equal while segment 1 differs between the two branches.
            {
                const SqliteLayoutSource src_a(SqliteStoreShadowAccess::database_handle(store), 1);
                const SqliteLayoutSource src_b(SqliteStoreShadowAccess::database_handle(branch_store), 1);
                const auto               owner_a = src_a.find_owner(kOwner);
                const auto               owner_b = src_b.find_owner(kOwner);
                ASSERT_TRUE(owner_a.has_value());
                ASSERT_TRUE(owner_b.has_value());
                const auto run_a = src_a.find_run(*owner_a, "run-r8-1");
                const auto run_b = src_b.find_run(*owner_b, "run-r8-1");
                ASSERT_TRUE(run_a.has_value());
                ASSERT_TRUE(run_b.has_value());
                const rv3::SegmentKey key2_a{rv3::StreamKind::Run, *run_a, 2};
                const rv3::SegmentKey key2_b{rv3::StreamKind::Run, *run_b, 2};
                const rv3::SegmentKey key1_a{rv3::StreamKind::Run, *run_a, 1};
                const rv3::SegmentKey key1_b{rv3::StreamKind::Run, *run_b, 1};
                const auto            seg2_a = src_a.open_point_read_source(key2_a)->fetch(std::span(&key2_a, 1));
                const auto            seg2_b = src_b.open_point_read_source(key2_b)->fetch(std::span(&key2_b, 1));
                const auto            seg1_a = src_a.open_point_read_source(key1_a)->fetch(std::span(&key1_a, 1));
                const auto            seg1_b = src_b.open_point_read_source(key1_b)->fetch(std::span(&key1_b, 1));
                ASSERT_TRUE(seg2_a[0].has_value() && seg2_b[0].has_value());
                ASSERT_TRUE(seg1_a[0].has_value() && seg1_b[0].has_value());
                EXPECT_EQ(seg2_a[0]->segment, seg2_b[0]->segment);
                EXPECT_NE(seg1_a[0]->segment, seg1_b[0]->segment);
            }

            const ReadOnlySqlite     ro(db_path);
            const SqliteLayoutSource ro_src(ro.db, 1);
            const auto               dv_before = ro_src.data_version();
            ASSERT_TRUE(dv_before.has_value());

            restore_via_second_connection(db_path, branch_store, mode);

            const auto dv_after = ro_src.data_version();
            ASSERT_TRUE(dv_after.has_value());
            EXPECT_NE(*dv_after, *dv_before);

            const auto before_write = SqliteStoreShadowAccess::scope_stats(store);
            ASSERT_EQ(store.compare_publish_execution_sync(kOwner, second.journal_record.id, 1, third, std::nullopt,
                                                           lease_a_3),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_execution_sync(kOwner, second.journal_record.id, 1, third, std::nullopt,
                                                          lease_a_3),
                      ProgramTransitionPublishResult::Published);
            const auto write_delta = delta_of(before_write, SqliteStoreShadowAccess::scope_stats(store));
            EXPECT_EQ(write_delta.cold, 2U);
            EXPECT_EQ(write_delta.kept, 0U);
            EXPECT_EQ(write_delta.digest_kept, 0U);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore fresh(db_path.string(), make_opts(mode));

            const auto fresh_run   = fresh.load_sync(kOwner, "run-r8-1");
            const auto store_run   = store.load_sync(kOwner, "run-r8-1");
            const auto fresh_lease = fresh.load_execution_lease_sync(kOwner, "run-r8-1");
            ASSERT_TRUE(fresh_run.has_value());
            ASSERT_TRUE(store_run.has_value());
            ASSERT_TRUE(fresh_lease.has_value());
            EXPECT_EQ(fresh_run->id(), store_run->id());
            EXPECT_EQ(fresh_lease->id(), lease_a_3.id());
            EXPECT_EQ(test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(fresh)),
                      test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(ctrl)));
        }

        // 2. Relation stream: two branches with different segment 1 (kid-a vs kid-b) and byte-identical segment 2.
        {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r8-rel-");
            const neograph::graph::test_support::UniqueTempDir ctrl_dir("neograph-sqlite-r8-rel-ctrl-");
            const fs::path                                     db_path     = dir.path() / "store.db";
            const fs::path                                     branch_path = dir.path() / "branch.db";
            const fs::path                                     ctrl_path   = ctrl_dir.path() / "ctrl.db";
            const ShadowHookGuard                              guard_db(db_path.string());
            const ShadowHookGuard                              guard_branch(branch_path.string());
            const ShadowHookGuard                              guard_ctrl(ctrl_path.string());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore store(db_path.string(), make_opts(mode));

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                ctrl_path.string(), [](rv3::Configuration& cfg) { cfg = config_with_budget(4, 0); });
            SQLiteProgramTransitionStore ctrl(ctrl_path.string(), make_opts(mode));

            const auto par_pub = mv3::first_pub("par-r8", mv3::parent_budget(), 10);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, par_pub), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, par_pub), ProgramTransitionPublishResult::Published);

            save_backup_to_file(store, branch_path);

            auto kid_a                = mv3::child_record("kid-a", mv3::leaf_grant(), "par-r8", 1,
                                                          ProgramChildState::Publishing);
            kid_a.invocation.trace_id = "t-x";
            auto kid_common           = mv3::child_record("kid-common", mv3::leaf_grant(), "par-r8", 1,
                                                          ProgramChildState::Publishing);
            kid_common.invocation.trace_id = "t-common";

            ASSERT_EQ(store.insert_child_relation_sync(kOwner, "par-r8", 1, kid_a).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(store.insert_child_relation_sync(kOwner, "par-r8", 1, kid_common).status,
                      ProgramChildRelationStatus::Applied);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                branch_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore branch_store(branch_path.string(), make_opts(mode));
            auto kid_b                = mv3::child_record("kid-b", mv3::leaf_grant(), "par-r8", 1,
                                                          ProgramChildState::Publishing);
            kid_b.invocation.trace_id = "t-y";
            ASSERT_EQ(branch_store.insert_child_relation_sync(kOwner, "par-r8", 1, kid_b).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(branch_store.insert_child_relation_sync(kOwner, "par-r8", 1, kid_common).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(ctrl.insert_child_relation_sync(kOwner, "par-r8", 1, kid_b).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(ctrl.insert_child_relation_sync(kOwner, "par-r8", 1, kid_common).status,
                      ProgramChildRelationStatus::Applied);

            {
                const SqliteLayoutSource src_a(SqliteStoreShadowAccess::database_handle(store), 1);
                const SqliteLayoutSource src_b(SqliteStoreShadowAccess::database_handle(branch_store), 1);
                const auto               owner_a = src_a.find_owner(kOwner);
                const auto               owner_b = src_b.find_owner(kOwner);
                ASSERT_TRUE(owner_a.has_value() && owner_b.has_value());
                const auto par_a = src_a.find_run(*owner_a, "par-r8");
                const auto par_b = src_b.find_run(*owner_b, "par-r8");
                ASSERT_TRUE(par_a.has_value() && par_b.has_value());
                const rv3::SegmentKey key2_a{rv3::StreamKind::Relation, *par_a, 2};
                const rv3::SegmentKey key2_b{rv3::StreamKind::Relation, *par_b, 2};
                const auto            seg2_a = src_a.open_point_read_source(key2_a)->fetch(std::span(&key2_a, 1));
                const auto            seg2_b = src_b.open_point_read_source(key2_b)->fetch(std::span(&key2_b, 1));
                ASSERT_TRUE(seg2_a[0].has_value() && seg2_b[0].has_value());
                EXPECT_EQ(seg2_a[0]->segment, seg2_b[0]->segment);
            }

            restore_via_second_connection(db_path, branch_store, mode);

            auto kid_c       = mv3::child_record("kid-c", mv3::leaf_grant(), "par-r8", 1, ProgramChildState::Publishing);
            kid_c.invocation = kid_a.invocation;
            ASSERT_EQ(store.insert_child_relation_sync(kOwner, "par-r8", 1, kid_c).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(ctrl.insert_child_relation_sync(kOwner, "par-r8", 1, kid_c).status,
                      ProgramChildRelationStatus::Applied);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore fresh(db_path.string(), make_opts(mode));
            const auto                   loaded_c = fresh.load_child_relation_sync(kOwner, "par-r8", "kid-c");
            ASSERT_TRUE(loaded_c.has_value());
            EXPECT_EQ(loaded_c->child().invocation.trace_id, "t-x");
            EXPECT_EQ(test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(fresh)),
                      test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(ctrl)));
        }
    }
}

TEST(SqliteV3KeptReviewR8, DeletedOrCorruptedEarlierSegmentRefusesInsteadOfUsingKeptFrame) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r8-deleted-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              guard(db_path);

    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore store(db_path, uncached_v3_options());

    const auto make_started_pub = [](const std::string& run_id, std::int64_t time) {
        auto pub   = mv3::first_pub(run_id, mv3::solo_budget(), time);
        pub.events = {mv3::make_event(run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{mv3::solo_budget()},
                                      time)};
        return mv3::with_run_data(std::move(pub), [](ProgramRunRecordData& d) { d.event_sequence = 1; });
    };

    const auto del_1 = make_started_pub("run-del", 10);
    const auto del_2 = build_step_publication("run-del", del_1, 2, false);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, del_1), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(kOwner, del_1.journal_record.id, 1, del_2),
              ProgramTransitionPublishResult::Published);

    const auto cor_1 = make_started_pub("run-corrupt", 10);
    const auto cor_2 = build_step_publication("run-corrupt", cor_1, 2, false);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, cor_1), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(kOwner, cor_1.journal_record.id, 1, cor_2),
              ProgramTransitionPublishResult::Published);

    auto f2_head = make_started_pub("run-f2", 10);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, f2_head), ProgramTransitionPublishResult::Published);
    for (std::uint64_t seq = 2; seq <= 5; ++seq) {
        auto next = build_step_publication("run-f2", f2_head, seq, false);
        ASSERT_EQ(store.compare_publish_sync(kOwner, f2_head.journal_record.id, 1, next),
                  ProgramTransitionPublishResult::Published);
        f2_head = std::move(next);
    }

    const auto par_pub = mv3::first_pub("par-del", mv3::parent_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, par_pub), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.insert_child_relation_sync(
                  kOwner, "par-del", 1,
                  mv3::child_record("kid-1", mv3::leaf_grant(), "par-del", 1, ProgramChildState::Publishing))
                  .status,
              ProgramChildRelationStatus::Applied);
    ASSERT_EQ(store.insert_child_relation_sync(
                  kOwner, "par-del", 1,
                  mv3::child_record("kid-2", mv3::leaf_grant(), "par-del", 1, ProgramChildState::Publishing))
                  .status,
              ProgramChildRelationStatus::Applied);

    // Mutate segment 1 via a separate SQLite connection so PRAGMA data_version on `store` advances.
    {
        sqlite3* ext_db = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &ext_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr),
                  SQLITE_OK);
        sqlite3_busy_timeout(ext_db, 30000);
        struct CloseGuard {
            sqlite3* db = nullptr;
            ~CloseGuard() {
                if (db != nullptr) sqlite3_close(db);
            }
        } close_guard{ext_db};

        const SqliteLayoutSource src(ext_db, 1);
        const auto               owner_ord = src.find_owner(kOwner);
        ASSERT_TRUE(owner_ord.has_value());
        const auto run_del_ord = src.find_run(*owner_ord, "run-del");
        const auto run_cor_ord = src.find_run(*owner_ord, "run-corrupt");
        const auto run_f2_ord  = src.find_run(*owner_ord, "run-f2");
        const auto par_del_ord = src.find_run(*owner_ord, "par-del");
        ASSERT_TRUE(run_del_ord.has_value() && run_cor_ord.has_value() && run_f2_ord.has_value() &&
                    par_del_ord.has_value());

        delete_segment_row(ext_db, "run_segment", "run_ordinal", *owner_ord, *run_del_ord, 1);
        corrupt_segment_body(ext_db, "run_segment", "run_ordinal", *owner_ord, *run_cor_ord, 1);
        delete_segment_row(ext_db, "run_segment", "run_ordinal", *owner_ord, *run_f2_ord, 1);
        delete_segment_row(ext_db, "relation_segment", "parent_run_ordinal", *owner_ord, *par_del_ord, 1);
    }

    const auto expect_frame_broken = [](std::string_view label, auto&& fn) {
        try {
            (void)fn();
            ADD_FAILURE() << label << ": expected RecordV3Error(FrameBroken)";
        } catch (const rv3::RecordV3Error& err) {
            EXPECT_EQ(err.code(), rv3::RecordV3ErrorCode::FrameBroken) << label << ": " << err.what();
        } catch (const std::exception& err) {
            ADD_FAILURE() << label << ": unexpected exception: " << err.what();
        }
    };

    expect_frame_broken("store.load_sync(run-del)", [&] { return store.load_sync(kOwner, "run-del"); });
    expect_frame_broken("store.latest_sync(run-del)", [&] { return store.latest_sync(kOwner, "run-del"); });
    expect_frame_broken("store.load_run_publication_head_sync(run-del)",
                        [&] { return store.load_run_publication_head_sync(kOwner, "run-del"); });
    expect_frame_broken("store.load_sync(run-f2)", [&] { return store.load_sync(kOwner, "run-f2"); });
    expect_frame_broken("store.latest_sync(run-f2)", [&] { return store.latest_sync(kOwner, "run-f2"); });
    expect_frame_broken("store.load_child_relation_head_sync(par-del)",
                        [&] { return store.load_child_relation_head_sync(kOwner, "par-del"); });
    expect_frame_broken("store.compare_publish_sync(run-del)", [&] {
        return store.compare_publish_sync(kOwner, del_2.journal_record.id, 1,
                                          build_step_publication("run-del", del_2, 3, false));
    });
    EXPECT_THROW((void)store.load_sync(kOwner, "run-corrupt"), rv3::RecordV3Error);

    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore fresh(db_path, uncached_v3_options());
    expect_frame_broken("fresh.load_sync(run-del)", [&] { return fresh.load_sync(kOwner, "run-del"); });
    expect_frame_broken("fresh.load_sync(run-f2)", [&] { return fresh.load_sync(kOwner, "run-f2"); });
    expect_frame_broken("fresh.load_child_relation_head_sync(par-del)",
                        [&] { return fresh.load_child_relation_head_sync(kOwner, "par-del"); });
    EXPECT_THROW((void)fresh.load_sync(kOwner, "run-corrupt"), rv3::RecordV3Error);
}

TEST(SqliteV3KeptReviewR8, StatementCostAndPerFrameDigestStatsAcrossAlternatingStores) {
    for (const std::uint64_t frame_k : {std::uint64_t{2}, std::uint64_t{4}, std::uint64_t{8}}) {
        for (const bool with_lineage : {false, true}) {
            SCOPED_TRACE("frame_k=" + std::to_string(frame_k) + " with_lineage=" + (with_lineage ? "true" : "false"));
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r8-cost-");
            const neograph::graph::test_support::UniqueTempDir ctrl_dir("neograph-sqlite-r8-cost-ctrl-");
            const fs::path                                     db_path   = dir.path() / "store.db";
            const fs::path                                     ctrl_path = ctrl_dir.path() / "ctrl.db";
            const ShadowHookGuard                              guard_db(db_path.string());
            const ShadowHookGuard                              guard_ctrl(ctrl_path.string());

            const auto make_opts = [](bool with_hint) {
                SQLiteProgramTransitionStore::Options opts = default_v3_options();
                opts.run_record_cache_capacity             = 0;
                opts.own_head_hint_capacity                = with_hint ? 128U : 0U;
                return opts;
            };

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
            SQLiteProgramTransitionStore store_a(db_path.string(), make_opts(true));

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
            SQLiteProgramTransitionStore store_b(db_path.string(), make_opts(true));

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                ctrl_path.string(), [frame_k](rv3::Configuration& cfg) { cfg = config_with_budget(frame_k, 0); });
            SQLiteProgramTransitionStore ctrl(ctrl_path.string(), make_opts(false));

            const std::uint64_t data_version_stmts = measure_data_version_statements(db_path);
            const std::uint64_t profile_read_stmts = measure_profile_read_statements(db_path);
            SqliteStoreShadowAccess::reset_statement_count(store_a);
            EXPECT_FALSE(store_a.latest_sync(kOwner, "r8-absent").has_value());
            const std::uint64_t absent_routed_stmts   = SqliteStoreShadowAccess::statement_count(store_a);
            const std::uint64_t expected_read_base    = absent_routed_stmts + 1U + data_version_stmts;
            const std::uint64_t stream_count          = with_lineage ? 2U : 1U;

            auto a_head = mv3::first_pub("run-a", mv3::solo_budget(), 10);
            if (with_lineage) {
                mv3::attach_initial_lineage(a_head);
            }
            ASSERT_EQ(store_a.compare_publish_sync(kOwner, {}, 1, a_head), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, a_head), ProgramTransitionPublishResult::Published);

            auto b_head = mv3::first_pub("run-b", mv3::solo_budget(), 10);
            if (with_lineage) {
                mv3::attach_initial_lineage(b_head);
            }
            ASSERT_EQ(store_b.compare_publish_sync(kOwner, {}, 1, b_head), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, b_head), ProgramTransitionPublishResult::Published);

            std::uint64_t b_seq = 1;
            const auto    bump_other_connection = [&]() {
                ++b_seq;
                auto b_next = build_step_publication("run-b", b_head, b_seq, with_lineage);
                ASSERT_EQ(store_b.compare_publish_sync(kOwner, b_head.journal_record.id, 1, b_next),
                          ProgramTransitionPublishResult::Published);
                ASSERT_EQ(ctrl.compare_publish_sync(kOwner, b_head.journal_record.id, 1, b_next),
                          ProgramTransitionPublishResult::Published);
                b_head = std::move(b_next);
            };

            const std::uint64_t max_seq = frame_k + 2U;
            for (std::uint64_t seq = 1; seq <= max_seq; ++seq) {
                SCOPED_TRACE("seq=" + std::to_string(seq));
                const std::uint64_t earlier = cold_frame_segments(seq, frame_k);

                // First align store_a's kept state with the data version of now (after the initial b_head commit on
                // seq=1, or after the previous store_a publish): that read keeps the head's content, so the unchanged-dv
                // head read below is answered by it (the ref read and the data version, no segment), and the changed-dv
                // head read after it passes the kept frames by their digests.
                ASSERT_TRUE(store_a.load_sync(kOwner, "run-a").has_value());
                {
                    const auto before = SqliteStoreShadowAccess::scope_stats(store_a);
                    SqliteStoreShadowAccess::reset_segment_fetch_stats(store_a);
                    SqliteStoreShadowAccess::reset_statement_count(store_a);
                    const auto loaded = store_a.load_sync(kOwner, "run-a");
                    const auto after  = SqliteStoreShadowAccess::scope_stats(store_a);
                    const auto delta  = delta_of(before, after);
                    const auto fetch  = SqliteStoreShadowAccess::segment_fetch_stats(store_a);
                    const auto stmts  = SqliteStoreShadowAccess::statement_count(store_a);
                    ASSERT_TRUE(loaded.has_value());
                    EXPECT_EQ(loaded->id(), a_head.run_record.id());
                    EXPECT_EQ(stmts, expected_read_base - 1U);
                    EXPECT_EQ(fetch.segments, 0U);
                    EXPECT_EQ(delta.digest_checks, 0U);
                    EXPECT_EQ(delta.digest_kept, 0U);
                    EXPECT_EQ(delta.kept, 1U);
                    EXPECT_EQ(after.content_hits - before.content_hits, 1U);
                    EXPECT_EQ(delta.cold, 0U);
                    EXPECT_EQ(delta.checks, 0U);
                }

                bump_other_connection();
                {
                    const std::uint64_t extra_read_stmts = (earlier > 0U) ? stream_count : 0U;
                    const auto          before           = SqliteStoreShadowAccess::scope_stats(store_a);
                    SqliteStoreShadowAccess::reset_segment_fetch_stats(store_a);
                    SqliteStoreShadowAccess::reset_statement_count(store_a);
                    const auto loaded = store_a.load_sync(kOwner, "run-a");
                    const auto delta  = delta_of(before, SqliteStoreShadowAccess::scope_stats(store_a));
                    const auto fetch  = SqliteStoreShadowAccess::segment_fetch_stats(store_a);
                    const auto stmts  = SqliteStoreShadowAccess::statement_count(store_a);
                    ASSERT_TRUE(loaded.has_value());
                    EXPECT_EQ(loaded->id(), a_head.run_record.id());
                    // Another connection committed: the read also reads the profile table again before it decodes.
                    EXPECT_EQ(stmts, expected_read_base + extra_read_stmts + profile_read_stmts);
                    EXPECT_EQ(fetch.frame_segments, stream_count * earlier);
                    EXPECT_EQ(delta.digest_kept, stream_count);
                    EXPECT_EQ(delta.digest_checks, stream_count * (1U + earlier));
                    EXPECT_EQ(delta.kept, stream_count);
                    EXPECT_EQ(delta.cold, 0U);
                    EXPECT_EQ(delta.checks, 0U);
                }

                if (seq < max_seq) {
                    bump_other_connection();
                    auto       a_next    = build_step_publication("run-a", a_head, seq + 1U, with_lineage);
                    const auto vouched   = tr::prepare_vouched_transition(
                        kOwner, a_head.journal_record.id, 1, a_next, nullptr, nullptr, nullptr, nullptr);
                    ASSERT_TRUE(vouched.has_value());
                    const tr::PublicationLockPlan lock_plan = tr::plan_publication_locks(tr::TransitionRequest{
                        kOwner, a_head.journal_record.id, 1, a_next, vouched->text(),
                        nullptr, nullptr, nullptr, nullptr, false, &*vouched});

                    std::optional<mv3::WritePlan>    captured_wp;
                    std::optional<mv3::V3StageState> captured_staged;
                    SqliteStoreShadowAccess::set_next_write_plan_hook(
                        store_a, [&](const mv3::WritePlan& wp) { captured_wp = wp; });
                    SqliteStoreShadowAccess::set_next_stage_hook(
                        store_a, [&](const SqliteStage& st) { captured_staged = st.state().staged; });

                    const auto before = SqliteStoreShadowAccess::scope_stats(store_a);
                    SqliteStoreShadowAccess::reset_segment_fetch_stats(store_a);
                    SqliteStoreShadowAccess::reset_statement_count(store_a);
                    ASSERT_EQ(store_a.compare_publish_sync(kOwner, a_head.journal_record.id, 1, a_next),
                              ProgramTransitionPublishResult::Published);
                    const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(store_a));
                    const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store_a);
                    const auto stmts = SqliteStoreShadowAccess::statement_count(store_a);

                    ASSERT_EQ(ctrl.compare_publish_sync(kOwner, a_head.journal_record.id, 1, a_next),
                              ProgramTransitionPublishResult::Published);
                    ASSERT_TRUE(captured_wp.has_value());
                    ASSERT_TRUE(captured_staged.has_value());

                    const std::uint64_t unchanged_write_stmts = expected_publication_statements(
                        lock_plan, *captured_wp, *captured_staged, false, data_version_stmts);
                    // On the first write after another connection bumps data_version, EmptyV2Cache re-probes
                    // once to verify legacy v2 tables remain empty before skipping per-key scans.
                    std::uint64_t changed_extra_write_stmts = (data_version_stmts > 0U) ? 1U : 0U;
                    for (const auto& m : captured_wp->run_moves) {
                        if (m.expected.has_value() && cold_frame_segments(m.expected->sequence, frame_k) > 0U) {
                            changed_extra_write_stmts += 1U;
                        }
                    }
                    for (const auto& m : captured_wp->lineage_moves) {
                        if (m.expected.has_value() && cold_frame_segments(m.expected->sequence, frame_k) > 0U) {
                            changed_extra_write_stmts += 1U;
                        }
                    }
                    for (const auto& m : captured_wp->relation_moves) {
                        if (m.expected.has_value() && cold_frame_segments(m.expected->sequence, frame_k) > 0U) {
                            changed_extra_write_stmts += 1U;
                        }
                    }

                    EXPECT_EQ(stmts, unchanged_write_stmts + changed_extra_write_stmts);
                    EXPECT_EQ(fetch.frame_segments, stream_count * earlier);
                    EXPECT_GE(delta.digest_kept, stream_count);
                    EXPECT_EQ(delta.digest_kept, delta.kept);
                    EXPECT_EQ(delta.digest_checks, delta.digest_kept * (1U + earlier));
                    EXPECT_EQ(delta.cold, 0U);
                    EXPECT_EQ(delta.checks, 0U);

                    a_head = std::move(a_next);
                }
            }

            // Alternate writes between store_a and store_b on one shared stream and verify byte/read parity.
            test_support::ShadowSubjects subjects;
            subjects.owner = std::string(kOwner);
            subjects.runs.insert("run-a");
            subjects.runs.insert("run-b");
            subjects.runs.insert("run-shared-r8");
            if (with_lineage) {
                subjects.lineages.insert(a_head.run_lineage->lineage_id());
                subjects.lineages.insert(b_head.run_lineage->lineage_id());
                subjects.lineage_heads[a_head.run_lineage->lineage_id()].insert(a_head.run_lineage->id());
                subjects.lineage_heads[b_head.run_lineage->lineage_id()].insert(b_head.run_lineage->id());
            }

            auto shared = mv3::first_pub("run-shared-r8", mv3::solo_budget(), 10);
            if (with_lineage) {
                mv3::attach_initial_lineage(shared);
            }
            ASSERT_EQ(store_a.compare_publish_sync(kOwner, {}, 1, shared), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, shared), ProgramTransitionPublishResult::Published);
            if (with_lineage) {
                subjects.lineages.insert(shared.run_lineage->lineage_id());
                subjects.lineage_heads[shared.run_lineage->lineage_id()].insert(shared.run_lineage->id());
            }
            for (std::uint64_t seq = 2; seq <= 2U * frame_k + 2U; ++seq) {
                auto  next   = build_step_publication("run-shared-r8", shared, seq, with_lineage);
                auto& writer = (seq % 2U == 0U) ? store_b : store_a;
                ASSERT_EQ(writer.compare_publish_sync(kOwner, shared.journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                ASSERT_EQ(ctrl.compare_publish_sync(kOwner, shared.journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                shared = std::move(next);
            }

            EXPECT_EQ(test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(store_a)),
                      test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(ctrl)));
            compare_two_sql_stores_public_reads(store_a, ctrl, subjects, "R8 alternating stores");
        }
    }
}

TEST(SqliteV3KeptReviewR8, ReplacedFirstSegmentBeyondFirstFrameIsNotUsedByNextReadWriteOrPeer) {
    const auto make_started_pub = [](const std::string& run_id, std::int64_t time) {
        auto pub   = mv3::first_pub(run_id, mv3::solo_budget(), time);
        pub.events = {mv3::make_event(run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{mv3::solo_budget()},
                                      time)};
        return mv3::with_run_data(std::move(pub), [](ProgramRunRecordData& d) { d.event_sequence = 1; });
    };

    const auto replace_segment_bytes = [](sqlite3*            db,
                                          std::string_view    table,
                                          std::string_view    subject_col,
                                          std::uint64_t       owner_ord,
                                          std::uint64_t       subject_ord,
                                          std::uint64_t       sequence,
                                          const rv3::Segment& replacement) {
        struct StmtHolder {
            sqlite3_stmt* s = nullptr;
            ~StmtHolder() {
                if (s != nullptr) sqlite3_finalize(s);
            }
        };
        const std::string sql = "UPDATE " + std::string(table) +
                                " SET header = ?1, body = ?2 WHERE owner_ordinal = ?3 AND " +
                                std::string(subject_col) + " = ?4 AND sequence = ?5;";
        StmtHolder stmt;
        ASSERT_EQ(sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt.s, nullptr), SQLITE_OK)
            << sqlite3_errmsg(db);
        ASSERT_EQ(sqlite3_bind_blob(stmt.s, 1, replacement.header.data(), static_cast<int>(replacement.header.size()),
                                    SQLITE_TRANSIENT),
                  SQLITE_OK);
        ASSERT_EQ(sqlite3_bind_blob(stmt.s, 2, replacement.body.data(), static_cast<int>(replacement.body.size()),
                                    SQLITE_TRANSIENT),
                  SQLITE_OK);
        ASSERT_EQ(sqlite3_bind_int64(stmt.s, 3, static_cast<sqlite3_int64>(owner_ord)), SQLITE_OK);
        ASSERT_EQ(sqlite3_bind_int64(stmt.s, 4, static_cast<sqlite3_int64>(subject_ord)), SQLITE_OK);
        ASSERT_EQ(sqlite3_bind_int64(stmt.s, 5, static_cast<sqlite3_int64>(sequence)), SQLITE_OK);
        ASSERT_EQ(sqlite3_step(stmt.s), SQLITE_DONE) << sqlite3_errmsg(db);
        ASSERT_EQ(sqlite3_changes(db), 1);
    };

    const auto expect_id_mismatch = [](std::string_view label, auto&& fn) {
        try {
            (void)fn();
            ADD_FAILURE() << label << ": expected RecordV3Error(IdMismatch)";
        } catch (const rv3::RecordV3Error& err) {
            EXPECT_EQ(err.code(), rv3::RecordV3ErrorCode::IdMismatch) << label << ": " << err.what();
        } catch (const std::exception& err) {
            ADD_FAILURE() << label << ": unexpected exception: " << err.what();
        }
    };

    const auto expect_frame_broken = [](std::string_view label, auto&& fn) {
        try {
            (void)fn();
            ADD_FAILURE() << label << ": expected RecordV3Error(FrameBroken)";
        } catch (const rv3::RecordV3Error& err) {
            EXPECT_EQ(err.code(), rv3::RecordV3ErrorCode::FrameBroken) << label << ": " << err.what();
        } catch (const std::exception& err) {
            ADD_FAILURE() << label << ": unexpected exception: " << err.what();
        }
    };

    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r8-first-");
    const neograph::graph::test_support::UniqueTempDir donor_dir("neograph-sqlite-r8-first-donor-");
    const fs::path                                     db_path    = dir.path() / "store.db";
    const fs::path                                     donor_path = donor_dir.path() / "donor.db";
    const ShadowHookGuard                              guard_db(db_path.string());
    const ShadowHookGuard                              guard_donor(donor_path.string());

    const auto make_r8_first_opts = []() {
        SQLiteProgramTransitionStore::Options opts = default_v3_options();
        opts.run_record_cache_capacity             = 0;
        return opts;
    };

    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
    SQLiteProgramTransitionStore store(db_path.string(), make_r8_first_opts());

    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        donor_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
    SQLiteProgramTransitionStore donor_store(donor_path.string(), make_r8_first_opts());

    // 1. Run stream longer than k=2 (seq=1..4; current frame {3, 4}, frame_start=3 != 1).
    const auto pub_r1 = make_started_pub("run-r8-first-read", 10);
    const auto pub_r2 = build_step_publication("run-r8-first-read", pub_r1, 2, false);
    const auto pub_r3 = build_step_publication("run-r8-first-read", pub_r2, 3, false);
    const auto pub_r4 = build_step_publication("run-r8-first-read", pub_r3, 4, false);
    for (const auto& [expected_id, pub] : {std::pair{std::string{}, pub_r1},
                                           std::pair{pub_r1.journal_record.id, pub_r2},
                                           std::pair{pub_r2.journal_record.id, pub_r3},
                                           std::pair{pub_r3.journal_record.id, pub_r4}}) {
        ASSERT_EQ(store.compare_publish_sync(kOwner, expected_id, 1, pub), ProgramTransitionPublishResult::Published);
    }

    const auto pub_w1 = make_started_pub("run-r8-first-write", 10);
    const auto pub_w2 = build_step_publication("run-r8-first-write", pub_w1, 2, false);
    const auto pub_w3 = build_step_publication("run-r8-first-write", pub_w2, 3, false);
    const auto pub_w4 = build_step_publication("run-r8-first-write", pub_w3, 4, false);
    for (const auto& [expected_id, pub] : {std::pair{std::string{}, pub_w1},
                                           std::pair{pub_w1.journal_record.id, pub_w2},
                                           std::pair{pub_w2.journal_record.id, pub_w3},
                                           std::pair{pub_w3.journal_record.id, pub_w4}}) {
        ASSERT_EQ(store.compare_publish_sync(kOwner, expected_id, 1, pub), ProgramTransitionPublishResult::Published);
    }
    const auto pub_w5 = build_step_publication("run-r8-first-write", pub_w4, 5, false);

    // Donor segment 1 differs only in invocation.idempotency_key (not covered by RunInvocation's own id).
    const auto donor_r1 = mv3::with_run_data(
        pub_r1, [](ProgramRunRecordData& d) { d.invocation.idempotency_key = "idem-branch-b"; });
    const auto donor_w1 = mv3::with_run_data(
        pub_w1, [](ProgramRunRecordData& d) { d.invocation.idempotency_key = "idem-branch-b"; });
    ASSERT_EQ(donor_r1.journal_record.id, pub_r1.journal_record.id);
    ASSERT_EQ(donor_w1.journal_record.id, pub_w1.journal_record.id);
    ASSERT_EQ(donor_store.compare_publish_sync(kOwner, {}, 1, donor_r1), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(donor_store.compare_publish_sync(kOwner, {}, 1, donor_w1), ProgramTransitionPublishResult::Published);

    // 2. Peer streams (Lineage longer than k=2: current frame {3, 4}, frame_start=3 != 1).
    auto       pub_p1 = make_started_pub("run-r8-peer", 10);
    mv3::attach_initial_lineage(pub_p1);
    const auto pub_p2 = build_step_publication("run-r8-peer", pub_p1, 2, true);
    const auto pub_p3 = build_step_publication("run-r8-peer", pub_p2, 3, true);
    const auto pub_p4 = build_step_publication("run-r8-peer", pub_p3, 4, true);
    for (const auto& [expected_id, pub] : {std::pair{std::string{}, pub_p1},
                                           std::pair{pub_p1.journal_record.id, pub_p2},
                                           std::pair{pub_p2.journal_record.id, pub_p3},
                                           std::pair{pub_p3.journal_record.id, pub_p4}}) {
        ASSERT_EQ(store.compare_publish_sync(kOwner, expected_id, 1, pub), ProgramTransitionPublishResult::Published);
    }
    const auto pub_p5 = build_step_publication("run-r8-peer", pub_p4, 5, true);

    auto donor_p1 = make_started_pub("run-r8-peer-donor", 99);
    mv3::attach_initial_lineage(donor_p1);
    ASSERT_EQ(donor_store.compare_publish_sync(kOwner, {}, 1, donor_p1), ProgramTransitionPublishResult::Published);

    auto       pub_pd1 = make_started_pub("run-r8-peer-del", 10);
    mv3::attach_initial_lineage(pub_pd1);
    const auto pub_pd2 = build_step_publication("run-r8-peer-del", pub_pd1, 2, true);
    const auto pub_pd3 = build_step_publication("run-r8-peer-del", pub_pd2, 3, true);
    const auto pub_pd4 = build_step_publication("run-r8-peer-del", pub_pd3, 4, true);
    for (const auto& [expected_id, pub] : {std::pair{std::string{}, pub_pd1},
                                           std::pair{pub_pd1.journal_record.id, pub_pd2},
                                           std::pair{pub_pd2.journal_record.id, pub_pd3},
                                           std::pair{pub_pd3.journal_record.id, pub_pd4}}) {
        ASSERT_EQ(store.compare_publish_sync(kOwner, expected_id, 1, pub), ProgramTransitionPublishResult::Published);
    }
    const auto pub_pd5 = build_step_publication("run-r8-peer-del", pub_pd4, 5, true);

    // Warm reads before tampering confirm kept hits: the head content each run's last write kept answers its head read
    // (one lookup, which looks at no peer's frame).
    {
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        const auto r      = store.load_sync(kOwner, "run-r8-first-read");
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(r->invocation().idempotency_key, "idem-run-r8-first-read");
        const auto after = SqliteStoreShadowAccess::scope_stats(store);
        const auto d     = delta_of(before, after);
        EXPECT_EQ(d.kept, 1U);
        EXPECT_EQ(d.cold, 0U);
        EXPECT_EQ(after.content_hits - before.content_hits, 1U);
    }
    {
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        const auto p      = store.load_sync(kOwner, "run-r8-peer");
        ASSERT_TRUE(p.has_value());
        const auto after = SqliteStoreShadowAccess::scope_stats(store);
        const auto d     = delta_of(before, after);
        EXPECT_EQ(d.kept, 1U);
        EXPECT_EQ(d.cold, 0U);
        EXPECT_EQ(after.content_hits - before.content_hits, 1U);
    }

    rv3::Segment  donor_lin_seg1;
    std::uint64_t orig_peer_lin_ord = 0;
    {
        const SqliteLayoutSource donor_src(SqliteStoreShadowAccess::database_handle(donor_store), 1);
        const auto               donor_owner = donor_src.find_owner(kOwner);
        ASSERT_TRUE(donor_owner.has_value());
        const auto donor_r_ord = donor_src.find_run(*donor_owner, "run-r8-first-read");
        const auto donor_w_ord = donor_src.find_run(*donor_owner, "run-r8-first-write");
        const auto donor_l_ord = donor_src.find_lineage(*donor_owner, donor_p1.run_lineage->lineage_id());
        ASSERT_TRUE(donor_r_ord.has_value() && donor_w_ord.has_value() && donor_l_ord.has_value());

        const rv3::SegmentKey dr_k{rv3::StreamKind::Run, *donor_r_ord, 1};
        const rv3::SegmentKey dw_k{rv3::StreamKind::Run, *donor_w_ord, 1};
        const rv3::SegmentKey dl_k{rv3::StreamKind::Lineage, *donor_l_ord, 1};
        const auto            dr_seg = donor_src.open_point_read_source(dr_k)->fetch(std::span(&dr_k, 1));
        const auto            dw_seg = donor_src.open_point_read_source(dw_k)->fetch(std::span(&dw_k, 1));
        const auto            dl_seg = donor_src.open_point_read_source(dl_k)->fetch(std::span(&dl_k, 1));
        ASSERT_TRUE(dr_seg[0].has_value() && dw_seg[0].has_value() && dl_seg[0].has_value());
        donor_lin_seg1 = dl_seg[0]->segment;

        sqlite3* ext_db = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &ext_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr),
                  SQLITE_OK);
        sqlite3_busy_timeout(ext_db, 30000);
        struct CloseGuard {
            sqlite3* db = nullptr;
            ~CloseGuard() {
                if (db != nullptr) sqlite3_close(db);
            }
        } close_guard{ext_db};

        const SqliteLayoutSource src(ext_db, 1);
        const auto               owner_ord = src.find_owner(kOwner);
        ASSERT_TRUE(owner_ord.has_value());
        const auto run_r_ord   = src.find_run(*owner_ord, "run-r8-first-read");
        const auto run_w_ord   = src.find_run(*owner_ord, "run-r8-first-write");
        const auto lin_p_ord   = src.find_lineage(*owner_ord, pub_p4.run_lineage->lineage_id());
        const auto lin_pd_ord  = src.find_lineage(*owner_ord, pub_pd4.run_lineage->lineage_id());
        ASSERT_TRUE(run_r_ord.has_value() && run_w_ord.has_value() && lin_p_ord.has_value() && lin_pd_ord.has_value());
        orig_peer_lin_ord = *lin_p_ord;

        replace_segment_bytes(ext_db, "run_segment", "run_ordinal", *owner_ord, *run_r_ord, 1, dr_seg[0]->segment);
        replace_segment_bytes(ext_db, "run_segment", "run_ordinal", *owner_ord, *run_w_ord, 1, dw_seg[0]->segment);
        replace_segment_bytes(ext_db, "lineage_segment", "lineage_ordinal", *owner_ord, *lin_p_ord, 1, donor_lin_seg1);
        delete_segment_row(ext_db, "lineage_segment", "lineage_ordinal", *owner_ord, *lin_pd_ord, 1);
    }

    // Next read on run-r8-first-read must not use kept segment 1 and must fail with IdMismatch like a fresh store.
    {
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        expect_id_mismatch("store.load_sync(run-r8-first-read)",
                           [&] { return store.load_sync(kOwner, "run-r8-first-read"); });
        const auto d = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
        EXPECT_EQ(d.kept, 0U);
        EXPECT_EQ(d.digest_kept, 0U);
        EXPECT_EQ(d.cold, 1U);
    }

    // Next write on run-r8-first-write must not use kept segment 1 and must fail before publishing seq=5.
    {
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        expect_id_mismatch("store.compare_publish_sync(run-r8-first-write)", [&] {
            return store.compare_publish_sync(kOwner, pub_w4.journal_record.id, 1, pub_w5);
        });
        const auto d = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
        EXPECT_EQ(d.kept, 0U);
        EXPECT_EQ(d.digest_kept, 0U);
        EXPECT_EQ(d.cold, 1U);
    }

    // Next read & write on run-r8-peer must detect replaced segment 1 on the peer Lineage stream (not use kept first).
    {
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        const auto loaded = store.load_sync(kOwner, "run-r8-peer");
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(loaded->id(), pub_p4.run_record.id());
        const auto d = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
        EXPECT_EQ(d.kept, 1U);
        EXPECT_EQ(d.digest_kept, 1U);
        EXPECT_EQ(d.cold, 1U);
        EXPECT_EQ(d.digest_checks, 4U);
    }
    {
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        ASSERT_EQ(store.compare_publish_sync(kOwner, pub_p4.journal_record.id, 1, pub_p5),
                  ProgramTransitionPublishResult::Published);
        const auto d = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
        EXPECT_GE(d.cold, 1U);
        const std::string expected_lin_seg1_digest = rv3::segment_digest(donor_lin_seg1);
        const auto        kept_list                = SqliteStoreShadowAccess::kept_streams(store);
        const auto        lin_it =
            std::find_if(kept_list.begin(), kept_list.end(), [orig_peer_lin_ord](const mv3::KeptStream& ks) {
                return ks.stream.kind == rv3::StreamKind::Lineage && ks.stream.subject == orig_peer_lin_ord &&
                       ks.head_sequence == 5U;
            });
        ASSERT_NE(lin_it, kept_list.end());
        ASSERT_FALSE(lin_it->frame_digests.empty());
        EXPECT_EQ(lin_it->frame_digests.front().sequence, 1U);
        EXPECT_EQ(lin_it->frame_digests.front().digest, expected_lin_seg1_digest);
    }

    // Deleted peer segment 1 beyond first frame must throw FrameBroken on both read and write, matching fresh.
    {
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        expect_frame_broken("store.load_sync(run-r8-peer-del)",
                            [&] { return store.load_sync(kOwner, "run-r8-peer-del"); });
        const auto d = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
        EXPECT_EQ(d.kept, 1U);
        EXPECT_EQ(d.cold, 1U);
    }
    {
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        expect_frame_broken("store.compare_publish_sync(run-r8-peer-del)", [&] {
            return store.compare_publish_sync(kOwner, pub_pd4.journal_record.id, 1, pub_pd5);
        });
        const auto d = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
        EXPECT_GE(d.cold, 1U);
    }

    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
    SQLiteProgramTransitionStore fresh(db_path.string(), make_r8_first_opts());
    expect_id_mismatch("fresh.load_sync(run-r8-first-read)", [&] { return fresh.load_sync(kOwner, "run-r8-first-read"); });
    expect_id_mismatch("fresh.load_sync(run-r8-first-write)", [&] { return fresh.load_sync(kOwner, "run-r8-first-write"); });
    expect_id_mismatch("fresh.compare_publish_sync(run-r8-first-write)", [&] {
        return fresh.compare_publish_sync(kOwner, pub_w4.journal_record.id, 1, pub_w5);
    });
    expect_frame_broken("fresh.load_sync(run-r8-peer-del)", [&] { return fresh.load_sync(kOwner, "run-r8-peer-del"); });
    expect_frame_broken("fresh.compare_publish_sync(run-r8-peer-del)", [&] {
        return fresh.compare_publish_sync(kOwner, pub_pd4.journal_record.id, 1, pub_pd5);
    });
}

// ---------------------------------------------------------------------------------------------------------------------
// Revision 4 (R9): what data_version does not see across sqlite3_backup restores and TEMP table shadowing
// ---------------------------------------------------------------------------------------------------------------------

TEST(SqliteV3KeptReviewR9, BackupRestoreDataVersionAndKeptValidityInWalAndRollback) {
    mv3::ScopedSimulatedClock clock;

    const auto make_opts = [](SQLiteProgramTransitionStore::Options::JournalMode mode) {
        SQLiteProgramTransitionStore::Options opts = uncached_v3_options();
        opts.journal_mode                          = mode;
        return opts;
    };

    const auto save_backup_to_file = [&](SQLiteProgramTransitionStore& src, const fs::path& dst_path) {
        sqlite3* dst_db = nullptr;
        ASSERT_EQ(sqlite3_open_v2(dst_path.string().c_str(), &dst_db,
                                  SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr),
                  SQLITE_OK);
        copy_sqlite_database(dst_db, SqliteStoreShadowAccess::database_handle(src));
        ASSERT_EQ(sqlite3_close(dst_db), SQLITE_OK);
    };

    // The restore runs on a connection of its own that does nothing but the backup.
    const auto restore_via_second_connection = [&](const fs::path& target_path, SQLiteProgramTransitionStore& branch_src) {
        sqlite3* restorer = nullptr;
        ASSERT_EQ(sqlite3_open_v2(target_path.string().c_str(), &restorer, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                  nullptr),
                  SQLITE_OK);
        sqlite3_busy_timeout(restorer, 30000);
        copy_sqlite_database(restorer, SqliteStoreShadowAccess::database_handle(branch_src));
        ASSERT_EQ(sqlite3_close(restorer), SQLITE_OK);
    };

    for (const auto mode : {SQLiteProgramTransitionStore::Options::JournalMode::Rollback,
                            SQLiteProgramTransitionStore::Options::JournalMode::Wal}) {
        const bool is_wal = (mode == SQLiteProgramTransitionStore::Options::JournalMode::Wal);
        SCOPED_TRACE(is_wal ? "JournalMode::Wal" : "JournalMode::Rollback");

        // 1. Equal commit count after backup via sqlite3_backup: seq=1 relation stream kid-a vs kid-b + kid-c.
        {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r9-rel-");
            const neograph::graph::test_support::UniqueTempDir ctrl_dir("neograph-sqlite-r9-rel-ctrl-");
            const fs::path                                     db_path     = dir.path() / "store.db";
            const fs::path                                     branch_path = dir.path() / "branch.db";
            const fs::path                                     ctrl_path   = ctrl_dir.path() / "ctrl.db";
            const ShadowHookGuard                              guard_db(db_path.string());
            const ShadowHookGuard                              guard_branch(branch_path.string());
            const ShadowHookGuard                              guard_ctrl(ctrl_path.string());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore store(db_path.string(), make_opts(mode));

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                ctrl_path.string(), [](rv3::Configuration& cfg) { cfg = config_with_budget(4, 0); });
            SQLiteProgramTransitionStore ctrl(ctrl_path.string(), make_opts(mode));

            const auto par_pub = mv3::first_pub("par-r9", mv3::parent_budget(), 10);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, par_pub), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, par_pub), ProgramTransitionPublishResult::Published);

            save_backup_to_file(store, branch_path);

            auto kid_a                = mv3::child_record("kid-a", mv3::leaf_grant(), "par-r9", 1,
                                                          ProgramChildState::Publishing);
            kid_a.invocation.trace_id = "t-x";
            ASSERT_EQ(store.insert_child_relation_sync(kOwner, "par-r9", 1, kid_a).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_FALSE(SqliteStoreShadowAccess::kept_streams(store).empty());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                branch_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore branch_store(branch_path.string(), make_opts(mode));
            auto kid_b                = mv3::child_record("kid-b", mv3::leaf_grant(), "par-r9", 1,
                                                          ProgramChildState::Publishing);
            kid_b.invocation.trace_id = "t-y";
            ASSERT_EQ(branch_store.insert_child_relation_sync(kOwner, "par-r9", 1, kid_b).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(ctrl.insert_child_relation_sync(kOwner, "par-r9", 1, kid_b).status,
                      ProgramChildRelationStatus::Applied);

            const SqliteLayoutSource store_src(SqliteStoreShadowAccess::database_handle(store), 1);
            const auto               dv_before = store_src.data_version();
            ASSERT_TRUE(dv_before.has_value());

            restore_via_second_connection(db_path, branch_store);

            const auto dv_after = store_src.data_version();
            ASSERT_TRUE(dv_after.has_value());
            // Both branches committed once after the backup point; the restore is a commit by another connection, and
            // the store's connection sees it as a changed data version in both journal modes.
            EXPECT_NE(*dv_after, *dv_before);

            auto kid_c       = mv3::child_record("kid-c", mv3::leaf_grant(), "par-r9", 1, ProgramChildState::Publishing);
            kid_c.invocation = kid_a.invocation;
            ASSERT_EQ(store.insert_child_relation_sync(kOwner, "par-r9", 1, kid_c).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(ctrl.insert_child_relation_sync(kOwner, "par-r9", 1, kid_c).status,
                      ProgramChildRelationStatus::Applied);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore fresh(db_path.string(), make_opts(mode));
            const auto                   loaded_c = fresh.load_child_relation_sync(kOwner, "par-r9", "kid-c");
            ASSERT_TRUE(loaded_c.has_value());
            EXPECT_EQ(loaded_c->child().invocation.trace_id, "t-x");
            EXPECT_EQ(test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(fresh)),
                      test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(ctrl)));
        }

        // 2. Two-branch equal-head (seq=2) backup restore via sqlite3_backup with equal commit count.
        {
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r9-run-");
            const neograph::graph::test_support::UniqueTempDir ctrl_dir("neograph-sqlite-r9-run-ctrl-");
            const fs::path                                     db_path     = dir.path() / "store.db";
            const fs::path                                     branch_path = dir.path() / "branch.db";
            const fs::path                                     ctrl_path   = ctrl_dir.path() / "ctrl.db";
            const ShadowHookGuard                              guard_db(db_path.string());
            const ShadowHookGuard                              guard_branch(branch_path.string());
            const ShadowHookGuard                              guard_ctrl(ctrl_path.string());

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore store(db_path.string(), make_opts(mode));

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                ctrl_path.string(), [](rv3::Configuration& cfg) { cfg = config_with_budget(4, 0); });
            SQLiteProgramTransitionStore ctrl(ctrl_path.string(), make_opts(mode));

            const auto seed = mv3::first_pub("run-r9-seed", mv3::solo_budget(), 10);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, seed), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_sync(kOwner, {}, 1, seed), ProgramTransitionPublishResult::Published);

            save_backup_to_file(store, branch_path);

            const auto start = mv3::with_run_data(mv3::first_pub("run-r9-1", mv3::solo_budget(), 10),
                                                  [](ProgramRunRecordData& d) {
                                                      d.recorded_binding_set_fingerprint = mv3::digest('4');
                                                  });
            const auto lease_a = mv3::lease_for(start, mv3::digest('6'));
            const auto lease_b = mv3::lease_for(start, mv3::digest('7'));
            auto       second  = mv3::with_run_data(mv3::next_pub(start, 10),
                                                    [](ProgramRunRecordData& d) { d.event_sequence = 2; });
            second.events      = {mv3::make_event("run-r9-1", 2, ProgramEventKind::Started,
                                                  ProgramStartedEvent{mv3::solo_budget()}, 10, 1)};
            auto third         = mv3::with_run_data(mv3::next_pub(second, 10),
                                                    [](ProgramRunRecordData& d) { d.event_sequence = 3; });
            third.events       = {mv3::make_event("run-r9-1", 3, ProgramEventKind::Started,
                                                  ProgramStartedEvent{mv3::solo_budget()}, 10, 1)};
            const auto lease_a_3 = mv3::lease_for(third, mv3::digest('6'));

            ASSERT_EQ(store.compare_publish_execution_sync(kOwner, {}, 1, start, std::nullopt, lease_a),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(store.compare_publish_execution_sync(kOwner, start.journal_record.id, 1, second, lease_a,
                                                           std::nullopt),
                      ProgramTransitionPublishResult::Published);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                branch_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore branch_store(branch_path.string(), make_opts(mode));
            ASSERT_EQ(branch_store.compare_publish_execution_sync(kOwner, {}, 1, start, std::nullopt, lease_b),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(branch_store.compare_publish_execution_sync(kOwner, start.journal_record.id, 1, second, lease_b,
                                                                  std::nullopt),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_execution_sync(kOwner, {}, 1, start, std::nullopt, lease_b),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_execution_sync(kOwner, start.journal_record.id, 1, second, lease_b,
                                                          std::nullopt),
                      ProgramTransitionPublishResult::Published);

            const SqliteLayoutSource store_src(SqliteStoreShadowAccess::database_handle(store), 1);
            const auto               dv_before = store_src.data_version();
            ASSERT_TRUE(dv_before.has_value());

            restore_via_second_connection(db_path, branch_store);

            const auto dv_after = store_src.data_version();
            ASSERT_TRUE(dv_after.has_value());
            EXPECT_NE(*dv_after, *dv_before);

            // The read before the write compares the kept frame with the restored segments.
            const auto loaded_before_write = store.load_sync(kOwner, "run-r9-1");
            ASSERT_TRUE(loaded_before_write.has_value());
            EXPECT_EQ(loaded_before_write->id(), second.run_record.id());

            ASSERT_EQ(store.compare_publish_execution_sync(kOwner, second.journal_record.id, 1, third, std::nullopt,
                                                           lease_a_3),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(ctrl.compare_publish_execution_sync(kOwner, second.journal_record.id, 1, third, std::nullopt,
                                                          lease_a_3),
                      ProgramTransitionPublishResult::Published);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
            SQLiteProgramTransitionStore fresh(db_path.string(), make_opts(mode));
            EXPECT_TRUE(fresh.load_sync(kOwner, "run-r9-1").has_value());
            EXPECT_EQ(test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(fresh)),
                      test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(ctrl)));
        }
    }
}

// What a restore through SQLite's backup interface, run by a connection of its own, does to the data version the store's
// connection reads: opening that connection changes nothing, the restore changes it, in both journal modes and whether
// the restored copy holds fewer, as many or more commits after the backup point than the file it replaces. The store's
// next read of a stream whose kept entry matches the restored ref compares the entry with the stored segments.
TEST(SqliteV3KeptDataVersion, RestoreThroughTheBackupInterfaceByAnotherConnectionChangesItInBothJournalModes) {
    RecordProperty("sqlite_version", sqlite3_libversion());
    using JournalMode                       = SQLiteProgramTransitionStore::Options::JournalMode;
    constexpr std::uint64_t kLiveCommits    = 2;
    constexpr std::uint64_t kFrameK         = 4;
    const auto publish_commits = [](SQLiteProgramTransitionStore& store, const std::string& run_id,
                                    std::uint64_t commits) {
        auto pub = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, pub), ProgramTransitionPublishResult::Published);
        for (std::uint64_t seq = 2; seq <= commits; ++seq) {
            auto next = build_step_publication(run_id, pub, seq, false);
            ASSERT_EQ(store.compare_publish_sync(kOwner, pub.journal_record.id, 1, next),
                      ProgramTransitionPublishResult::Published);
            pub = std::move(next);
        }
    };

    for (const JournalMode mode : {JournalMode::Rollback, JournalMode::Wal}) {
        for (const std::uint64_t branch_commits : {kLiveCommits - 1U, kLiveCommits, kLiveCommits + 1U}) {
            SCOPED_TRACE(std::string(mode == JournalMode::Wal ? "wal" : "rollback") +
                         " branch_commits=" + std::to_string(branch_commits));
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-dv-restore-");
            const fs::path                                     live_path   = dir.path() / "live.db";
            const fs::path                                     branch_path = dir.path() / "branch.db";
            const ShadowHookGuard                              guard_live(live_path.string());
            const ShadowHookGuard                              guard_branch(branch_path.string());
            SQLiteProgramTransitionStore::Options              opts = uncached_v3_options();
            opts.journal_mode                                       = mode;

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                live_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(kFrameK); });
            SQLiteProgramTransitionStore live(live_path.string(), opts);
            const auto seed = mv3::first_pub("run-dv-seed", mv3::solo_budget(), 10);
            ASSERT_EQ(live.compare_publish_sync(kOwner, {}, 1, seed), ProgramTransitionPublishResult::Published);
            {
                sqlite3* copy = nullptr;
                ASSERT_EQ(sqlite3_open_v2(branch_path.string().c_str(), &copy,
                                          SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr),
                          SQLITE_OK);
                copy_sqlite_database(copy, SqliteStoreShadowAccess::database_handle(live));
                ASSERT_EQ(sqlite3_close(copy), SQLITE_OK);
            }
            publish_commits(live, "run-dv-live", kLiveCommits);
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                branch_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(kFrameK); });
            SQLiteProgramTransitionStore branch(branch_path.string(), opts);
            publish_commits(branch, "run-dv-branch", branch_commits);

            {
                const auto before = SqliteStoreShadowAccess::scope_stats(live);
                ASSERT_TRUE(live.load_sync(kOwner, "run-dv-seed").has_value());
                const auto d = delta_of(before, SqliteStoreShadowAccess::scope_stats(live));
                EXPECT_EQ(d.kept, 1U);
                EXPECT_EQ(d.digest_kept, 0U) << "nobody else changed the file: the entry is used as it is";
            }

            const SqliteLayoutSource live_source(SqliteStoreShadowAccess::database_handle(live), 1);
            const auto               before_open = live_source.data_version();
            sqlite3*                 restorer    = nullptr;
            ASSERT_EQ(sqlite3_open_v2(live_path.string().c_str(), &restorer,
                                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr),
                      SQLITE_OK);
            sqlite3_busy_timeout(restorer, 30000);
            const auto after_open = live_source.data_version();
            copy_sqlite_database(restorer, SqliteStoreShadowAccess::database_handle(branch));
            ASSERT_EQ(sqlite3_close(restorer), SQLITE_OK);
            const auto after_restore = live_source.data_version();
            ASSERT_TRUE(before_open.has_value() && after_open.has_value() && after_restore.has_value());
            EXPECT_EQ(*after_open, *before_open) << "opening a connection is not a change of the file";
            EXPECT_NE(*after_restore, *after_open) << "the restore is a commit by another connection";

            {
                const auto before = SqliteStoreShadowAccess::scope_stats(live);
                const auto loaded = live.load_sync(kOwner, "run-dv-seed");
                ASSERT_TRUE(loaded.has_value());
                EXPECT_EQ(loaded->id(), seed.run_record.id());
                const auto d = delta_of(before, SqliteStoreShadowAccess::scope_stats(live));
                // The seed's frame is its one segment, which the read fetches anyway: one digest, compared.
                EXPECT_EQ(d.kept, 1U);
                EXPECT_EQ(d.digest_kept, 1U);
                EXPECT_EQ(d.digest_checks, 1U);
            }
            EXPECT_TRUE(live.load_sync(kOwner, "run-dv-branch").has_value());
            EXPECT_FALSE(live.load_sync(kOwner, "run-dv-live").has_value());
        }
    }
}

TEST(SqliteV3KeptReviewR9, TemporaryTablesCannotShadowMainLayoutTables) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-r9-temp-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard_db(db_path.string());

    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore store(db_path.string(), uncached_v3_options());

    auto p1 = mv3::first_pub("run-r9-temp", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(p1);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, p1), ProgramTransitionPublishResult::Published);
    const auto kid = mv3::child_record("kid-r9", mv3::leaf_grant(), "run-r9-temp", 1, ProgramChildState::Publishing);
    ASSERT_EQ(store.insert_child_relation_sync(kOwner, "run-r9-temp", 1, kid).status,
              ProgramChildRelationStatus::Applied);

    SqliteStoreShadowAccess::set_next_open_pragma_hook(db_path.string(), [&](sqlite3* db) {
        for (const auto& tbl : schema::kTables) {
            exec_sql_text(db, "CREATE TEMP TABLE " + std::string(tbl.name) + " AS SELECT * FROM main." +
                                  std::string(tbl.name) + " WHERE 0;");
        }
        for (const auto& tbl : schema::kLegacyV2Tables) {
            exec_sql_text(db, "CREATE TEMP TABLE " + std::string(tbl) + " AS SELECT * FROM main." +
                                  std::string(tbl) + " WHERE 0;");
        }
    });
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore shadowed(db_path.string(), uncached_v3_options());

    const auto loaded_run = shadowed.load_sync(kOwner, "run-r9-temp");
    ASSERT_TRUE(loaded_run.has_value());
    EXPECT_EQ(loaded_run->id(), p1.run_record.id());
    const auto loaded_child = shadowed.load_child_relation_sync(kOwner, "run-r9-temp", "kid-r9");
    ASSERT_TRUE(loaded_child.has_value());
    EXPECT_EQ(loaded_child->child_run_id(), "kid-r9");
    const auto loaded_lin = shadowed.load_run_lineage_sync(kOwner, "run-r9-temp");
    ASSERT_TRUE(loaded_lin.has_value());
    EXPECT_EQ(loaded_lin->id(), p1.run_lineage->id());

    const auto p2 = build_step_publication("run-r9-temp", p1, 2, true);
    ASSERT_EQ(shadowed.compare_publish_sync(kOwner, p1.journal_record.id, 1, p2),
              ProgramTransitionPublishResult::Published);

    sqlite3* sdb = SqliteStoreShadowAccess::database_handle(shadowed);
    sqlite3_stmt* count_stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(sdb, "SELECT COUNT(*) FROM temp.run_segment;", -1, &count_stmt, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(count_stmt), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int64(count_stmt, 0), 0);
    sqlite3_finalize(count_stmt);

    const auto main_run = store.load_sync(kOwner, "run-r9-temp");
    ASSERT_TRUE(main_run.has_value());
    EXPECT_EQ(main_run->id(), p2.run_record.id());
}


// ---------------------------------------------------------------------------------------------------------------------
// The profile table follows the file: a call that sees another connection's change (the data version) reads it again
// before any segment of the call is decoded, and a definition that changed under an id drops every kept frame.
// ---------------------------------------------------------------------------------------------------------------------

void expect_record_v3_error(std::string_view label, rv3::RecordV3ErrorCode code, const std::function<void()>& fn) {
    try {
        fn();
        ADD_FAILURE() << label << ": expected RecordV3Error " << static_cast<int>(code) << ", the call succeeded";
    } catch (const rv3::RecordV3Error& err) {
        EXPECT_EQ(err.code(), code) << label << ": " << err.what();
    } catch (const std::exception& err) {
        ADD_FAILURE() << label << ": unexpected exception: " << err.what();
    }
}

// Publishes `commits` segments of a run without a lineage through `store` and returns the last publication.
ProgramTransitionPublication publish_run_segments(SQLiteProgramTransitionStore& store, const std::string& run_id,
                                                  std::uint64_t commits) {
    auto pub = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    EXPECT_EQ(store.compare_publish_sync(kOwner, {}, 1, pub), ProgramTransitionPublishResult::Published);
    for (std::uint64_t seq = 2; seq <= commits; ++seq) {
        auto next = build_step_publication(run_id, pub, seq, false);
        EXPECT_EQ(store.compare_publish_sync(kOwner, pub.journal_record.id, 1, next),
                  ProgramTransitionPublishResult::Published);
        pub = std::move(next);
    }
    return pub;
}

// Runs `sql` on a connection of its own to `db_path`, binding `values` as integers from ?1.
void exec_on_own_connection(const fs::path& db_path, const std::string& sql, std::span<const std::int64_t> values,
                            std::optional<std::string_view> leading_blob = std::nullopt) {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(db_path.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr),
              SQLITE_OK);
    struct CloseGuard {
        sqlite3* db;
        ~CloseGuard() { sqlite3_close(db); }
    } close_guard{db};
    sqlite3_busy_timeout(db, 30000);
    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr), SQLITE_OK) << sqlite3_errmsg(db);
    int at = 1;
    if (leading_blob) {
        ASSERT_EQ(sqlite3_bind_blob(stmt, at++, leading_blob->data(), static_cast<int>(leading_blob->size()),
                                    SQLITE_TRANSIENT),
                  SQLITE_OK);
    }
    for (const std::int64_t value : values) {
        ASSERT_EQ(sqlite3_bind_int64(stmt, at++, value), SQLITE_OK);
    }
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    ASSERT_EQ(rc, SQLITE_DONE) << sqlite3_errmsg(db);
    ASSERT_EQ(sqlite3_changes(db), 1);
}

// Rewrites, on a connection of its own, the frame position the stored header of a run segment names.
void rewrite_run_segment_index_in_frame(const fs::path& db_path, std::string_view run_id, std::uint64_t sequence,
                                        std::uint64_t index_in_frame) {
    std::uint64_t owner = 0;
    std::uint64_t run   = 0;
    std::string   header_bytes;
    {
        const ReadOnlySqlite     ro(db_path);
        const SqliteLayoutSource source(ro.db, 1);
        const auto               owner_ord = source.find_owner(kOwner);
        ASSERT_TRUE(owner_ord.has_value());
        const auto run_ord = source.find_run(*owner_ord, run_id);
        ASSERT_TRUE(run_ord.has_value());
        owner = *owner_ord;
        run   = *run_ord;
        const rv3::SegmentKey key{rv3::StreamKind::Run, run, sequence};
        const auto            fetched = source.open_point_read_source(key)->fetch(std::span(&key, 1));
        ASSERT_TRUE(fetched[0].has_value());
        rv3::SegmentHeader header = rv3::decode_segment_header(fetched[0]->segment.header);
        header.index_in_frame     = index_in_frame;
        header_bytes              = rv3::encode_segment_header(header);
    }
    const std::array<std::int64_t, 3> keys{static_cast<std::int64_t>(owner), static_cast<std::int64_t>(run),
                                           static_cast<std::int64_t>(sequence)};
    exec_on_own_connection(
        db_path, "UPDATE main.run_segment SET header = ?1 WHERE owner_ordinal = ?2 AND run_ordinal = ?3 AND sequence = ?4;",
        keys, header_bytes);
}

// The reviewer's case: a store holding profile 0 with a restart frame of 8 has its file replaced, through the backup
// interface on a connection of its own, by one whose profile 0 declares a frame of 2 and whose head names a frame
// position only a frame of 8 allows. The read refuses it as a fresh store does, and keeps nothing of the old table.
TEST(SqliteV3KeptProfilesFollowTheFile, ARestoredProfileTableIsReadAgainBeforeAnySegmentIsDecodedOrKept) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-profiles-restore-");
    const fs::path                                     live_path = dir.path() / "live.db";
    const fs::path                                     alt_path  = dir.path() / "alt.db";
    const ShadowHookGuard                              guard_live(live_path.string());
    const ShadowHookGuard                              guard_alt(alt_path.string());

    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        live_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(8); });
    SQLiteProgramTransitionStore store(live_path.string(), uncached_v3_options());
    (void)publish_run_segments(store, "run-own", 1);
    ASSERT_TRUE(store.load_sync(kOwner, "run-own").has_value());
    ASSERT_FALSE(SqliteStoreShadowAccess::kept_streams(store).empty());
    {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            alt_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
        SQLiteProgramTransitionStore alt(alt_path.string(), uncached_v3_options());
        (void)publish_run_segments(alt, "run-alt", 4);
    }
    rewrite_run_segment_index_in_frame(alt_path, "run-alt", 4, 3);
    {
        sqlite3* restorer = nullptr;
        ASSERT_EQ(sqlite3_open_v2(live_path.string().c_str(), &restorer, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                  nullptr),
                  SQLITE_OK);
        sqlite3_busy_timeout(restorer, 30000);
        const ReadOnlySqlite source(alt_path);
        copy_sqlite_database(restorer, source.db);
        ASSERT_EQ(sqlite3_close(restorer), SQLITE_OK);
    }

    expect_record_v3_error("store.load_sync", rv3::RecordV3ErrorCode::BadFramePosition,
                           [&] { (void)store.load_sync(kOwner, "run-alt"); });
    EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(store).empty())
        << "a frame kept under the replaced definition of profile 0 is dropped";

    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        live_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
    const SQLiteProgramTransitionStore fresh(live_path.string(), uncached_v3_options());
    expect_record_v3_error("fresh.load_sync", rv3::RecordV3ErrorCode::BadFramePosition,
                           [&] { (void)fresh.load_sync(kOwner, "run-alt"); });
}

// Another connection changes the definition of the store's profile in place (its restart frame of 4 becomes 2): the next
// read of the store reads the table again, drops every kept frame (their keys name the profile by its id only), refuses
// a head whose position the new definition does not allow, and builds the others cold under the new definition.
TEST(SqliteV3KeptProfilesFollowTheFile, AProfileRowChangedInPlaceByAnotherConnectionDropsEveryKeptFrame) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-profiles-in-place-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore store(db_path.string(), uncached_v3_options());
    (void)publish_run_segments(store, "run-three", 3);
    (void)publish_run_segments(store, "run-one", 1);
    ASSERT_TRUE(store.load_sync(kOwner, "run-three").has_value());
    ASSERT_TRUE(store.load_sync(kOwner, "run-one").has_value());
    ASSERT_EQ(SqliteStoreShadowAccess::kept_streams(store).size(), 2U);

    const auto profile = SqliteStoreShadowAccess::codec_profile_state(store).write_profile_id;
    ASSERT_TRUE(profile.has_value());
    const std::array<std::int64_t, 1> key{static_cast<std::int64_t>(*profile)};
    exec_on_own_connection(db_path, "UPDATE main.codec_profile SET restart_frame_k = 2 WHERE profile_id = ?1;", key);

    expect_record_v3_error("store.load_sync(run-three)", rv3::RecordV3ErrorCode::BadFramePosition,
                           [&] { (void)store.load_sync(kOwner, "run-three"); });
    EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(store).empty());
    {
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        ASSERT_TRUE(store.load_sync(kOwner, "run-one").has_value());
        const auto d = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
        EXPECT_EQ(d.kept, 0U);
        EXPECT_EQ(d.cold, 1U);
    }
    EXPECT_EQ(SqliteStoreShadowAccess::kept_streams(store).size(), 1U);

    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
    const SQLiteProgramTransitionStore fresh(db_path.string(), uncached_v3_options());
    expect_record_v3_error("fresh.load_sync(run-three)", rv3::RecordV3ErrorCode::BadFramePosition,
                           [&] { (void)fresh.load_sync(kOwner, "run-three"); });
    EXPECT_TRUE(fresh.load_sync(kOwner, "run-one").has_value());
}

// A head written by another connection under a profile this store has not seen (the other store declares another
// restart frame size, so it registers a profile of its own) is read and continued by this store.
TEST(SqliteV3KeptProfilesFollowTheFile, AHeadWrittenByAnotherConnectionUnderAProfileThisStoreHasNotSeenIsReadAndContinued) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-profiles-unseen-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore store_a(db_path.string(), uncached_v3_options());
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(2); });
    SQLiteProgramTransitionStore store_b(db_path.string(), uncached_v3_options());
    ASSERT_NE(SqliteStoreShadowAccess::codec_profile_state(store_a).write_profile_id,
              SqliteStoreShadowAccess::codec_profile_state(store_b).write_profile_id);

    const auto last = publish_run_segments(store_b, "run-b", 2);
    const auto read = store_a.load_sync(kOwner, "run-b");
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read->id(), last.run_record.id());
    EXPECT_EQ(store_a.load_events_sync(kOwner, "run-b", 0).size(), store_b.load_events_sync(kOwner, "run-b", 0).size());

    const auto next = build_step_publication("run-b", last, 3, false);
    ASSERT_EQ(store_a.compare_publish_sync(kOwner, last.journal_record.id, 1, next),
              ProgramTransitionPublishResult::Published);
    const auto continued = store_b.load_sync(kOwner, "run-b");
    ASSERT_TRUE(continued.has_value());
    EXPECT_EQ(continued->id(), next.run_record.id());
}

// A write that read the changed table and then failed gives back the profile state it began with: the next read reads the
// table again instead of trusting the restored one, and refuses what a fresh store refuses.
TEST(SqliteV3KeptProfilesFollowTheFile, AWriteThatFailsAfterReadingAChangedTableLeavesTheNextReadToReadItAgain) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-profiles-failed-write-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore store(db_path.string(), uncached_v3_options());
    (void)publish_run_segments(store, "run-three", 3);
    const auto one = publish_run_segments(store, "run-one", 1);
    ASSERT_TRUE(store.load_sync(kOwner, "run-three").has_value());

    const auto profile = SqliteStoreShadowAccess::codec_profile_state(store).write_profile_id;
    ASSERT_TRUE(profile.has_value());
    const std::array<std::int64_t, 1> key{static_cast<std::int64_t>(*profile)};
    exec_on_own_connection(db_path, "UPDATE main.codec_profile SET restart_frame_k = 2 WHERE profile_id = ?1;", key);

    SqliteStoreShadowAccess::arm_v3_fault(store, ProgramTransitionFaultPoint::AfterValidate);
    const auto next = build_step_publication("run-one", one, 2, false);
    EXPECT_ANY_THROW((void)store.compare_publish_sync(kOwner, one.journal_record.id, 1, next));
    SqliteStoreShadowAccess::clear_v3_faults(store);

    expect_record_v3_error("store.load_sync(run-three) after the failed write", rv3::RecordV3ErrorCode::BadFramePosition,
                           [&] { (void)store.load_sync(kOwner, "run-three"); });
}

// ---------------------------------------------------------------------------------------------------------------------
// Nothing is kept from a read that failed: a read's keeps are committed after the last check the public call makes.
// ---------------------------------------------------------------------------------------------------------------------

// Writes `publication` straight through the codec, so that no validator refuses it, as the head after `expected_head`.
void write_without_validation(const fs::path& db_path, const std::string& expected_head, std::uint64_t fence,
                              const ProgramTransitionPublication& publication) {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(db_path.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr),
              SQLITE_OK);
    struct CloseGuard {
        sqlite3* db;
        ~CloseGuard() { sqlite3_close(db); }
    } close_guard{db};
    sqlite3_busy_timeout(db, 30000);
    SqliteV3Codec                       codec(db, mv3::config_with_k(4), true);
    const SqliteLayoutSource            source(db, 1);
    SqliteStage                         stage(db, 1);
    const auto                          vouched = rv3::vouch_publication(publication);
    const transition::TransitionRequest request{kOwner,  expected_head, fence,   publication, vouched.text(),
                                                nullptr, nullptr,       nullptr, nullptr,     true,
                                                &vouched};
    transition::TransitionPlan          plan;
    const mv3::PublicationWrite         write{request, plan, std::nullopt, std::nullopt};
    const mv3::WritePlan written = mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) { return mv3::plan_v3_publication(stage, scoped_layout, codec.write_env(), write); });
    mv3::apply_v3_write_plan(stage, written);
    ASSERT_TRUE(commit_sqlite_stage(db, stage).ok());
}

// A run whose head carries a context epoch that does not follow the stored chain, written without validation: every
// segment decodes and checks, and only the history check of the public call refuses the run. That call keeps nothing,
// though its replay reads, and would keep, frames by point reads; a read without that check keeps the head as before.
TEST(SqliteV3KeptReadsThatFailKeepNothing, AHistoryCheckThatFailsAfterTheSegmentsCheckedLeavesTheKeptTableEmpty) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-failed-read-keeps-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         open_store = [&] {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        return std::make_unique<SQLiteProgramTransitionStore>(db_path.string(), uncached_v3_options());
    };
    const auto expect_failed_reads_keep_nothing = [&](const std::string& run_id) {
        const auto store = open_store();
        ASSERT_TRUE(SqliteStoreShadowAccess::kept_streams(*store).empty());
        EXPECT_THROW(store->verify_stored_history_sync(kOwner, run_id), std::invalid_argument);
        EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(*store).empty()) << run_id << " verify_stored_history_sync";
        EXPECT_THROW((void)store->load_context_publications_sync(kOwner, run_id, 0), std::invalid_argument);
        EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(*store).empty()) << run_id << " load_context_publications_sync";
        ASSERT_TRUE(store->load_sync(kOwner, run_id).has_value());
        EXPECT_FALSE(SqliteStoreShadowAccess::kept_streams(*store).empty()) << run_id << " a read without the check keeps";
    };

    // 1. Epoch 3 after epoch 1 on a run without a lineage: the replay makes no point read.
    {
        const std::string run_id = "run-broken-chain";
        const auto        start  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        auto              ctx1   = mv3::next_pub(start, 20);
        ctx1.commands            = {mv3::command_for(run_id, 1)};
        ctx1.context_publication = make_context_pub(run_id, 1);
        {
            const auto writer = open_store();
            ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(writer->compare_publish_sync(kOwner, start.journal_record.id, 1, ctx1),
                      ProgramTransitionPublishResult::Published);
        }
        auto broken                = mv3::keep_pub(ctx1, 30, 2);
        broken.context_publication = make_context_pub(run_id, 3, ctx1.context_publication->epoch.id());
        write_without_validation(db_path, ctx1.journal_record.id, 1, broken);
        expect_failed_reads_keep_nothing(run_id);
    }

    // 2. The reviewer's case: a takeover, then the head adopts lineage generation 1 and carries context epoch 5. The
    //    replay reads the publication that carried the generation by a point read, which keeps frames.
    {
        const std::string run_id = "run-adopts-after-takeover";
        const auto        start  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        std::optional<ProgramTransitionPublication> taken;
        {
            const auto writer = open_store();
            ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(writer->compare_publish_takeover_sync(kOwner, run_id, start.journal_record.id, 1),
                      ProgramTransitionPublishResult::Published);
            taken.emplace(ProgramTransitionPublication{*writer->load_sync(kOwner, run_id),
                                                       *writer->latest_sync(kOwner, run_id), {}, {}});
        }
        auto adopting = mv3::next_pub(*taken, 60);
        mv3::attach_initial_lineage(adopting);
        adopting.context_publication = make_context_pub(run_id, 5, mv3::digest('7'));  // names no stored epoch
        write_without_validation(db_path, taken->journal_record.id, taken->run_record.continuation().fence, adopting);
        expect_failed_reads_keep_nothing(run_id);
    }
}

// The validator's reads of a write (`SqliteMixedReads`) replay a run's histories, and a check runs on what the replay
// returned after it (the context chain by the validator, the hook history by the reads themselves). They run inside
// the write's transaction and are made without keeping, so a write whose context-chain check fails after a replay that
// reads frames by point reads keeps nothing, and the refused write leaves the table as it was. The hook-history check
// of those reads cannot fail on what the codec wrote: a publication whose hook entry binds another run is refused when
// it is written (shown below), and the heads it checks come from the publications of one run.
TEST(SqliteV3KeptReadsThatFailKeepNothing, AWriteWhoseHistoryCheckFailsAfterItsReplayKeepsNothing) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-failed-write-reads-keep-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         open_store = [&] {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        return std::make_unique<SQLiteProgramTransitionStore>(db_path.string(), uncached_v3_options());
    };

    // A takeover, then a head that adopts lineage generation 1 and carries context epoch 5, which names no stored
    // epoch: every segment decodes and checks; only the context-chain check refuses the run.
    const std::string run_id = "run-write-after-broken-chain";
    const auto        start  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    std::optional<ProgramTransitionPublication> taken;
    {
        const auto writer = open_store();
        ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer->compare_publish_takeover_sync(kOwner, run_id, start.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
        taken.emplace(ProgramTransitionPublication{*writer->load_sync(kOwner, run_id),
                                                   *writer->latest_sync(kOwner, run_id), {}, {}});
    }
    const std::uint64_t fence    = taken->run_record.continuation().fence;
    auto                adopting = mv3::next_pub(*taken, 60);
    mv3::attach_initial_lineage(adopting);
    {
        auto bound_elsewhere                = adopting;
        bound_elsewhere.hook_outbox_entries = {make_pending_hook("run-the-hook-binds")};
        EXPECT_THROW(write_without_validation(db_path, taken->journal_record.id, fence, bound_elsewhere),
                     std::invalid_argument)
            << "the codec wrote a hook entry that binds another run";
    }
    adopting.context_publication = make_context_pub(run_id, 5, mv3::digest('7'));  // names no stored epoch
    write_without_validation(db_path, taken->journal_record.id, fence, adopting);

    auto next = mv3::next_pub(adopting, 70);
    mv3::attach_same_generation_lineage(next, *adopting.run_lineage);

    const auto store = open_store();
    ASSERT_TRUE(SqliteStoreShadowAccess::kept_streams(*store).empty());
    bool refused = false;
    try {
        refused = store->compare_publish_sync(kOwner, adopting.journal_record.id, fence, next) !=
                  ProgramTransitionPublishResult::Published;
    } catch (const std::invalid_argument&) {
        refused = true;
    }
    EXPECT_TRUE(refused) << "a write on a run whose stored context chain is broken";
    EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(*store).empty()) << "the refused write kept frames";

    // The same run keeps through a read that makes no hook-history check.
    ASSERT_TRUE(store->load_sync(kOwner, run_id).has_value());
    EXPECT_FALSE(SqliteStoreShadowAccess::kept_streams(*store).empty()) << "a read without the check keeps";
}

// ---------------------------------------------------------------------------------------------------------------------
// One snapshot on every path, a read transaction that cannot leak, and no call back into the store under its lock.
// ---------------------------------------------------------------------------------------------------------------------

// Watches the statements one connection runs: how many return rows, how many of those ran outside a transaction, and,
// once, runs `before_second` just before the second statement that returns rows starts.
struct StatementWatch {
    sqlite3*              db                  = nullptr;
    std::size_t           row_statements      = 0;
    std::size_t           outside_transaction = 0;
    std::function<void()> before_second;
    bool                  before_second_threw = false;
};

int watch_statements(unsigned mask, void* ctx, void* statement, void*) noexcept {
    if ((mask & SQLITE_TRACE_STMT) == 0U) return 0;
    auto* watch = static_cast<StatementWatch*>(ctx);
    if (sqlite3_column_count(static_cast<sqlite3_stmt*>(statement)) == 0) return 0;
    ++watch->row_statements;
    if (sqlite3_get_autocommit(watch->db) != 0) ++watch->outside_transaction;
    if (watch->row_statements == 2 && watch->before_second) {
        const auto run = std::move(watch->before_second);
        watch->before_second = nullptr;
        try {
            run();
        } catch (...) {
            watch->before_second_threw = true;
        }
    }
    return 0;
}

// A store that writes the older format and holds no kept frame routes each read by a probe of the older layout first.
// When the probe finds the stream in the binary layout it only routes: the read it hands over to routes again and reads
// the whole answer inside one read transaction of its own, so a commit made by another connection between the two
// gives the later state whole (the binary layout of a stream is never written in the older one again).
TEST(SqliteV3KeptOneSnapshot, ACommitBetweenTheOlderLayoutProbeAndTheReadItHandsOverToGivesOneStateWhole) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-one-snapshot-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore writer(db_path.string(), uncached_v3_options());
    const std::string            run_id = "run-one-snapshot";
    const auto                   last   = publish_run_segments(writer, run_id, 3);

    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = config_with_budget(4, 0); });
    SQLiteProgramTransitionStore::Options older = uncached_v3_options();
    older.write_format                          = 2;
    SQLiteProgramTransitionStore reader(db_path.string(), older);
    sqlite3*                     handle = SqliteStoreShadowAccess::reader_database_handle(reader);
    if (handle == nullptr) handle = SqliteStoreShadowAccess::database_handle(reader);

    const auto     before = reader.load_events_sync(kOwner, run_id, 0);
    const auto     next   = build_step_publication(run_id, last, 4, false);
    StatementWatch watch{handle};
    watch.before_second = [&] {
        if (writer.compare_publish_sync(kOwner, last.journal_record.id, 1, next) !=
            ProgramTransitionPublishResult::Published)
            throw std::runtime_error("the commit between two statements of a read was refused");
    };
    sqlite3_trace_v2(handle, SQLITE_TRACE_STMT, &watch_statements, &watch);
    const auto during = reader.load_events_sync(kOwner, run_id, 0);
    sqlite3_trace_v2(handle, 0, nullptr, nullptr);
    ASSERT_FALSE(watch.before_second_threw);
    ASSERT_EQ(watch.before_second, nullptr) << "the read ran fewer than two statements that return rows";

    const auto after = writer.load_events_sync(kOwner, run_id, 0);
    ASSERT_EQ(after.size(), before.size() + 1U);
    ASSERT_EQ(during.size(), after.size()) << "the read mixed the states before and after the commit";
    for (std::size_t i = 0; i < after.size(); ++i) {
        EXPECT_EQ(during[i].serialize_canonical(), after[i].serialize_canonical()) << i;
    }
}


int deny_commit(void*, int action, const char* operation, const char*, const char*, const char*) {
    if (action == SQLITE_TRANSACTION && operation != nullptr && std::string_view(operation) == "COMMIT") return SQLITE_DENY;
    return SQLITE_OK;
}

// A read whose COMMIT fails rolls its read transaction back: the connection holds no snapshot afterwards, and the next
// read sees what another connection committed since.
TEST(SqliteV3KeptOneSnapshot, AReadWhoseCommitFailsRollsBackAndTheNextReadSeesNewCommits) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-read-commit-fails-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore store(db_path.string(), uncached_v3_options());
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore other(db_path.string(), uncached_v3_options());
    const auto                   first = publish_run_segments(store, "run-read-tx", 1);

    sqlite3* handle = SqliteStoreShadowAccess::reader_database_handle(store);
    if (handle == nullptr) handle = SqliteStoreShadowAccess::database_handle(store);
    ASSERT_EQ(sqlite3_set_authorizer(handle, &deny_commit, nullptr), SQLITE_OK);
    EXPECT_ANY_THROW((void)store.load_sync(kOwner, "run-read-tx"));
    ASSERT_EQ(sqlite3_set_authorizer(handle, nullptr, nullptr), SQLITE_OK);
    EXPECT_NE(sqlite3_get_autocommit(handle), 0) << "the failed read left its read transaction open";

    const auto next = build_step_publication("run-read-tx", first, 2, false);
    ASSERT_EQ(other.compare_publish_sync(kOwner, first.journal_record.id, 1, next),
              ProgramTransitionPublishResult::Published);
    const auto loaded = store.load_sync(kOwner, "run-read-tx");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->id(), next.run_record.id());
}

// The ref-read observer runs while the store holds its lock and the call's transaction. A call into the same store from
// inside it is refused with a typed reason; the call that ran the observer completes.
TEST(SqliteV3KeptOneSnapshot, AnObserverThatCallsIntoTheSameStoreIsRefusedAndTheOuterCallCompletes) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-observer-reentry-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    SQLiteProgramTransitionStore store(db_path.string(), uncached_v3_options());
    const std::string            run_id = "run-observer-reentry";
    const auto                   first  = publish_run_segments(store, run_id, 1);

    std::size_t                        observed = 0;
    std::vector<SqliteV3ErrorReason>   refusals;
    std::size_t                        other_failures = 0;
    SqliteStoreShadowAccess::set_lock_order_observer(
        store, [&](const SqliteStoreShadowAccess::LockedRefObservation&) {
            if (++observed != 1) return;
            try {
                (void)store.latest_sync(kOwner, run_id);
            } catch (const SqliteV3Error& error) {
                refusals.push_back(error.reason());
            } catch (...) {
                ++other_failures;
            }
        });
    const auto latest = store.latest_sync(kOwner, run_id);
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, first.journal_record.id);

    observed   = 0;
    const auto next = build_step_publication(run_id, first, 2, false);
    EXPECT_EQ(store.compare_publish_sync(kOwner, first.journal_record.id, 1, next),
              ProgramTransitionPublishResult::Published);
    SqliteStoreShadowAccess::clear_lock_order_observer(store);

    EXPECT_EQ(other_failures, 0U);
    EXPECT_EQ(refusals, (std::vector<SqliteV3ErrorReason>{SqliteV3ErrorReason::ReentrantStoreCall,
                                                          SqliteV3ErrorReason::ReentrantStoreCall}));
    EXPECT_EQ(store.latest_sync(kOwner, run_id)->id, next.journal_record.id);
}

// A write whose caller manages the transaction changes no kept entry: the entries advance only when the caller completes
// the stage after its own COMMIT, so a caller that rolls back leaves the table as it was.
TEST(SqliteV3KeptNonCommittedWrites, ACallerManagedWriteWhoseTransactionRollsBackLeavesTheKeptTableAsItWas) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-caller-managed-rollback-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    { const SQLiteProgramTransitionStore create_the_tables(db_path.string(), uncached_v3_options()); }

    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(db_path.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr),
              SQLITE_OK);
    struct CloseGuard {
        sqlite3* db;
        ~CloseGuard() { sqlite3_close(db); }
    } close_guard{db};
    SqliteV3Codec            codec(db, mv3::config_with_k(4), true);
    const SqliteLayoutSource source(db, 1);
    const auto               write = [&](const std::string& expected_head, const ProgramTransitionPublication& pub,
                           bool manage) {
        SqliteStage                         stage(db, 1);
        const auto                          vouched = rv3::vouch_publication(pub);
        const transition::TransitionRequest request{kOwner,  expected_head, 1,       pub,     vouched.text(),
                                                    nullptr, nullptr,       nullptr, nullptr, true,
                                                    &vouched};
        transition::TransitionPlan          plan;
        const mv3::PublicationWrite         publication_write{request, plan, std::nullopt, std::nullopt};
        const mv3::WritePlan written = mv3::with_v3_read_scope(source, [&](mv3::V3ScopedLayout scoped_layout) { return mv3::plan_v3_publication(stage, scoped_layout, codec.write_env(), publication_write); });
        mv3::apply_v3_write_plan(stage, written);
        SqliteWriteOptions options;
        options.manage_transaction = manage;
        EXPECT_TRUE(commit_sqlite_stage(db, stage, options).ok());
    };

    const std::string run_id = "run-caller-managed";
    const auto        first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    write({}, first, true);
    const auto before = codec.kept_streams();
    ASSERT_FALSE(before.empty());

    const auto next = build_step_publication(run_id, first, 2, false);
    ASSERT_EQ(sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr), SQLITE_OK);
    write(first.journal_record.id, next, false);
    ASSERT_EQ(sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr), SQLITE_OK);
    expect_same_kept_table(before, codec.kept_streams(), "after the caller's ROLLBACK");

    write(first.journal_record.id, next, true);
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
    const SQLiteProgramTransitionStore fresh(db_path.string(), uncached_v3_options());
    const auto                         loaded = fresh.load_sync(kOwner, run_id);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->id(), next.run_record.id());
}

// ---------------------------------------------------------------------------------------------------------------------
// One answer per corruption: a read that walks a stream backward refuses as a point read of the same segment does.
// ---------------------------------------------------------------------------------------------------------------------

// Segment 1 of a run is deleted by another connection while segments 2 and 3, whose restart frame it starts, stay. A
// point read of the head refuses with FrameBroken; so do the reads that walk back from the head to a tail, which read
// segment 3 and 2 as targets and need segment 1 only as part of their frame. A replay from the first segment reads
// segment 1 itself as a target and refuses with SegmentNotHeld, as before.
TEST(SqliteV3KeptOneAnswerPerCorruption, AMissingChainSegmentGivesTailReadsThePointReadsRefusal) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-missing-chain-segment-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         open_store = [&] {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        return std::make_unique<SQLiteProgramTransitionStore>(db_path.string(), uncached_v3_options());
    };
    const std::string run_id = "run-missing-chain";
    {
        const auto writer = open_store();
        (void)publish_run_segments(*writer, run_id, 3);
        ASSERT_EQ(writer->load_events_sync(kOwner, run_id, 1).size(), 2U);
    }
    {
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db_path.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                  nullptr),
                  SQLITE_OK);
        struct CloseGuard {
            sqlite3* db;
            ~CloseGuard() { sqlite3_close(db); }
        } close_guard{db};
        const SqliteLayoutSource source(db, 1);
        const auto               owner_ord = source.find_owner(kOwner);
        ASSERT_TRUE(owner_ord.has_value());
        const auto run_ord = source.find_run(*owner_ord, run_id);
        ASSERT_TRUE(run_ord.has_value());
        delete_segment_row(db, "run_segment", "run_ordinal", *owner_ord, *run_ord, 1);
    }

    const auto store = open_store();
    expect_record_v3_error("load_sync (point read of the head)", rv3::RecordV3ErrorCode::FrameBroken,
                           [&] { (void)store->load_sync(kOwner, run_id); });
    expect_record_v3_error("load_events_sync after 1 (backward to the tail)", rv3::RecordV3ErrorCode::FrameBroken,
                           [&] { (void)store->load_events_sync(kOwner, run_id, 1); });
    expect_record_v3_error("load_effects_sync after 0 (backward from the head)", rv3::RecordV3ErrorCode::FrameBroken,
                           [&] { (void)store->load_effects_sync(kOwner, run_id, 0); });
    EXPECT_THROW((void)store->load_events_sync(kOwner, run_id, 0), mv3::StoredSegmentCorrupt)
        << "a replay from the first segment reads the missing segment as a target";
}

// The same for a lineage stream: segment 1 of a lineage of three segments in one restart frame is deleted by another
// connection. A point read of the lineage head and the read that walks back from the head to an earlier head both
// refuse with FrameBroken.
TEST(SqliteV3KeptOneAnswerPerCorruption, AMissingLineageChainSegmentGivesTheBackwardReadThePointReadsRefusal) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-missing-lineage-chain-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         open_store = [&] {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        return std::make_unique<SQLiteProgramTransitionStore>(db_path.string(), uncached_v3_options());
    };
    const std::string run_id = "run-missing-lineage-chain";
    auto              first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(first);
    const auto second = build_step_publication(run_id, first, 2, true);
    const auto third  = build_step_publication(run_id, second, 3, true);
    const std::string lineage_id = first.run_lineage->lineage_id();
    {
        const auto writer = open_store();
        ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer->compare_publish_sync(kOwner, first.journal_record.id, 1, second),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer->compare_publish_sync(kOwner, second.journal_record.id, 1, third),
                  ProgramTransitionPublishResult::Published);
        ASSERT_TRUE(writer->load_lineage_head_sync(kOwner, lineage_id, second.run_lineage->id()).has_value());
    }
    {
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db_path.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                  nullptr),
                  SQLITE_OK);
        struct CloseGuard {
            sqlite3* db;
            ~CloseGuard() { sqlite3_close(db); }
        } close_guard{db};
        const SqliteLayoutSource source(db, 1);
        const auto               owner_ord = source.find_owner(kOwner);
        ASSERT_TRUE(owner_ord.has_value());
        const auto lineage_ord = source.find_lineage(*owner_ord, lineage_id);
        ASSERT_TRUE(lineage_ord.has_value());
        delete_segment_row(db, "lineage_segment", "lineage_ordinal", *owner_ord, *lineage_ord, 1);
    }

    const auto store = open_store();
    expect_record_v3_error("load_lineage_sync (point read of the head)", rv3::RecordV3ErrorCode::FrameBroken,
                           [&] { (void)store->load_lineage_sync(kOwner, lineage_id); });
    expect_record_v3_error("load_lineage_head_sync of the second head (backward from the head)",
                           rv3::RecordV3ErrorCode::FrameBroken,
                           [&] { (void)store->load_lineage_head_sync(kOwner, lineage_id, second.run_lineage->id()); });
}

// The same for the batch read of a relation set: the set reads the newest segment of each child, so segment 1 (the first
// version of child A, replaced by segment 3) is only a link in the chain of segments 2 and 3, which it starts the restart
// frame of. Another connection deletes it; the batch read refuses as a point read of segment 2 does.
TEST(SqliteV3KeptOneAnswerPerCorruption, AMissingChainSegmentOfARelationSetGivesTheBatchReadThePointReadsRefusal) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-missing-relation-chain-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         open_store = [&] {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        return std::make_unique<SQLiteProgramTransitionStore>(db_path.string(), uncached_v3_options());
    };
    const std::string parent     = "run-relation-chain-parent";
    RunBudget         rel_budget = mv3::parent_budget();
    rel_budget.max_total_children = 16;
    {
        const auto writer = open_store();
        ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, mv3::first_pub(parent, rel_budget, 10)),
                  ProgramTransitionPublishResult::Published);
        for (const char* child : {"child-a", "child-b"}) {
            ASSERT_EQ(writer
                          ->insert_child_relation_sync(
                              kOwner, parent, 1,
                              mv3::child_record(child, mv3::leaf_grant(), parent, 1, ProgramChildState::Publishing))
                          .status,
                      ProgramChildRelationStatus::Applied);
        }
        auto updated  = mv3::child_record("child-a", mv3::leaf_grant(), parent, 1, ProgramChildState::Publishing);
        updated.state = ProgramChildState::Dispatched;
        ASSERT_EQ(writer->update_child_relation_sync(kOwner, parent, 1, std::nullopt, updated).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(writer->load_child_relations_sync(kOwner, parent, false).size(), 2U);
    }
    {
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db_path.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                  nullptr),
                  SQLITE_OK);
        struct CloseGuard {
            sqlite3* db;
            ~CloseGuard() { sqlite3_close(db); }
        } close_guard{db};
        const SqliteLayoutSource source(db, 1);
        const auto               owner_ord = source.find_owner(kOwner);
        ASSERT_TRUE(owner_ord.has_value());
        const auto parent_ord = source.find_run(*owner_ord, parent);
        ASSERT_TRUE(parent_ord.has_value());
        delete_segment_row(db, "relation_segment", "parent_run_ordinal", *owner_ord, *parent_ord, 1);
    }

    const auto store = open_store();
    expect_record_v3_error("load_child_relations_sync (the batch read of the set)", rv3::RecordV3ErrorCode::FrameBroken,
                           [&] { (void)store->load_child_relations_sync(kOwner, parent, false); });
}

// A malformed `peers` column on a lineage segment that no run segment names and that is only a link in the chain of
// a later one (lineage segment 1; the run's segments 2 and 3 name lineage segments 2 and 3, whose restart frame it
// starts). A point read never looks at the column of a chain segment or of a peer; the reads that walk a stream
// backward decode a peer's frame and gave the column's refusal to `load_effects_sync` alone.
TEST(SqliteV3KeptOneAnswerPerCorruption, AMalformedPeersColumnOfAChainSegmentIsReadByNoRead) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-chain-peers-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         open_store = [&] {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        return std::make_unique<SQLiteProgramTransitionStore>(db_path.string(), uncached_v3_options());
    };
    const std::string run_id = "run-chain-peers";
    auto              first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(first);
    const auto second = build_step_publication(run_id, first, 2, true);
    const auto third  = build_step_publication(run_id, second, 3, true);
    const std::string lineage_id = first.run_lineage->lineage_id();

    struct Answers {
        std::string                 run_id;
        std::string                 journal_id;
        std::size_t                 events_all = 0;
        std::size_t                 events_tail = 0;
        std::size_t                 effects_all = 0;
        std::size_t                 effects_tail = 0;
        std::string                 lineage_head;
        std::vector<std::string>    event_ids;
    };
    const auto read_answers = [&](const SQLiteProgramTransitionStore& store) {
        Answers out;
        out.run_id     = store.load_sync(kOwner, run_id)->id();
        out.journal_id = store.latest_sync(kOwner, run_id)->id;
        for (const auto& event : store.load_events_sync(kOwner, run_id, 0)) out.event_ids.push_back(event.id);
        out.events_all   = out.event_ids.size();
        out.events_tail  = store.load_events_sync(kOwner, run_id, 1).size();
        out.effects_all  = store.load_effects_sync(kOwner, run_id, 0).size();
        out.effects_tail = store.load_effects_sync(kOwner, run_id, 1).size();
        out.lineage_head = store.load_run_lineage_sync(kOwner, run_id)->id();
        return out;
    };
    Answers intact;
    {
        const auto writer = open_store();
        ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer->compare_publish_sync(kOwner, first.journal_record.id, 1, second),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer->compare_publish_sync(kOwner, second.journal_record.id, 1, third),
                  ProgramTransitionPublishResult::Published);
        intact = read_answers(*writer);
        ASSERT_NO_THROW(writer->verify_stored_history_sync(kOwner, run_id));
    }
    {
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db_path.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                  nullptr),
                  SQLITE_OK);
        struct CloseGuard {
            sqlite3* db;
            ~CloseGuard() { sqlite3_close(db); }
        } close_guard{db};
        const SqliteLayoutSource source(db, 1);
        const auto               owner_ord = source.find_owner(kOwner);
        ASSERT_TRUE(owner_ord.has_value());
        const auto lineage_ord = source.find_lineage(*owner_ord, lineage_id);
        ASSERT_TRUE(lineage_ord.has_value());
        exec_sql_text(db, "UPDATE main.lineage_segment SET peers = X'80' WHERE lineage_ordinal = " +
                              std::to_string(*lineage_ord) + " AND sequence = 1;");
        EXPECT_EQ(sqlite3_changes(db), 1);
    }

    const auto store = open_store();
    Answers    after;
    ASSERT_NO_THROW(after = read_answers(*store));
    EXPECT_EQ(after.run_id, intact.run_id);
    EXPECT_EQ(after.journal_id, intact.journal_id);
    EXPECT_EQ(after.event_ids, intact.event_ids);
    EXPECT_EQ(after.events_tail, intact.events_tail);
    EXPECT_EQ(after.effects_all, intact.effects_all);
    EXPECT_EQ(after.effects_tail, intact.effects_tail);
    EXPECT_EQ(after.lineage_head, intact.lineage_head);
    expect_record_v3_error("verify_stored_history_sync", rv3::RecordV3ErrorCode::BadPeers,
                           [&] { store->verify_stored_history_sync(kOwner, run_id); });
}

// The column of a segment a read is about is another matter: a point read of the run's head and the reads that go back from
// it refuse a malformed column of that segment, with the same code.
TEST(SqliteV3KeptOneAnswerPerCorruption, AMalformedPeersColumnOfTheSegmentReadIsRefusedByEveryRead) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-target-peers-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         open_store = [&] {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        return std::make_unique<SQLiteProgramTransitionStore>(db_path.string(), uncached_v3_options());
    };
    const std::string run_id = "run-target-peers";
    auto              first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(first);
    const auto second = build_step_publication(run_id, first, 2, true);
    const auto third  = build_step_publication(run_id, second, 3, true);
    {
        const auto writer = open_store();
        ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer->compare_publish_sync(kOwner, first.journal_record.id, 1, second),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer->compare_publish_sync(kOwner, second.journal_record.id, 1, third),
                  ProgramTransitionPublishResult::Published);
    }
    {
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db_path.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                                  nullptr),
                  SQLITE_OK);
        struct CloseGuard {
            sqlite3* db;
            ~CloseGuard() { sqlite3_close(db); }
        } close_guard{db};
        exec_sql_text(db, "UPDATE main.run_segment SET peers = X'80' WHERE sequence = 3;");
        EXPECT_EQ(sqlite3_changes(db), 1);
    }

    const auto store = open_store();
    expect_record_v3_error("load_sync (point read of the head)", rv3::RecordV3ErrorCode::BadPeers,
                           [&] { (void)store->load_sync(kOwner, run_id); });
    expect_record_v3_error("load_effects_sync after 0 (backward from the head)", rv3::RecordV3ErrorCode::BadPeers,
                           [&] { (void)store->load_effects_sync(kOwner, run_id, 0); });
    expect_record_v3_error("load_events_sync after 1 (backward to the tail)", rv3::RecordV3ErrorCode::BadPeers,
                           [&] { (void)store->load_events_sync(kOwner, run_id, 1); });
    expect_record_v3_error("load_events_sync after 0 (replay from the first segment)",
                           rv3::RecordV3ErrorCode::BadPeers, [&] { (void)store->load_events_sync(kOwner, run_id, 0); });
}

// ---- The kept table's budget counts what an entry holds ----

// An entry holds more than its frame: the entry itself, the heap behind its head id and its digests. The budget and the
// reported bytes count all of it: a budget that fits the frame alone but not the entry keeps nothing, and one that fits
// the entry keeps it.
TEST(SqliteV3KeptBudgetCountsTheEntry, AnEntryIsCountedWithItsHeadIdAndDigestsAndTheBudgetRefusesWhatDoesNotFit) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-entry-bytes-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              guard(db_path);
    const auto                                         open_store = [&](std::optional<std::int64_t> budget) {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path, [budget](rv3::Configuration& cfg) { cfg = config_with_budget(2, budget); });
        return std::make_unique<SQLiteProgramTransitionStore>(db_path, uncached_v3_options());
    };
    const std::string run_id = "run-entry-bytes";
    {
        const auto writer = open_store(std::nullopt);
        (void)publish_run_segments(*writer, run_id, 5);
    }

    std::size_t frame_bytes   = 0;
    std::size_t entry_bytes   = 0;  // the entry without the head content a read also keeps beside the frame
    std::size_t content_bytes = 0;
    {
        const auto store = open_store(std::nullopt);
        ASSERT_TRUE(store->load_sync(kOwner, run_id).has_value());
        const auto kept = SqliteStoreShadowAccess::kept_streams(*store);
        ASSERT_EQ(kept.size(), 1U);
        const mv3::KeptStream& entry = kept.front();
        ASSERT_NE(entry.frame, nullptr);
        ASSERT_NE(entry.head_content, nullptr);
        frame_bytes   = entry.frame->byte_size();
        content_bytes = entry.content_byte_size();
        entry_bytes   = entry.byte_size() - content_bytes;
        // The heap a string holds beyond the object: nothing while it fits the inline buffer.
        const std::size_t inline_capacity = std::string().capacity();
        const auto        heap_of = [&](const std::string& text) -> std::size_t {
            return text.capacity() > inline_capacity ? text.capacity() + 1 : 0;
        };
        std::size_t digest_heap = 0;
        for (const auto& digest : entry.frame_digests) digest_heap += heap_of(digest.digest);
        EXPECT_EQ(entry_bytes, frame_bytes + sizeof(mv3::KeptStream) + heap_of(entry.head_id) +
                                   entry.frame_digests.capacity() * sizeof(rv3::FrameSegmentDigest) + digest_heap);
        EXPECT_GT(entry_bytes, frame_bytes);
        EXPECT_GT(content_bytes, 0U);
        EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(*store).kept_bytes, entry_bytes + content_bytes)
            << "the reported bytes are the entries' sizes";
    }
    {
        const auto store = open_store(static_cast<std::int64_t>(entry_bytes - 1));
        ASSERT_GE(entry_bytes - 1, frame_bytes) << "the frame alone fits this budget";
        ASSERT_TRUE(store->load_sync(kOwner, run_id).has_value());
        EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(*store).empty());
        EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(*store).kept_bytes, 0U);
    }
    {
        // The entry fits; its content beside it does not, and is not kept.
        const auto store = open_store(static_cast<std::int64_t>(entry_bytes));
        ASSERT_TRUE(store->load_sync(kOwner, run_id).has_value());
        EXPECT_EQ(SqliteStoreShadowAccess::kept_streams(*store).size(), 1U);
        EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(*store).kept_bytes, entry_bytes);
        EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(*store).content_streams, 0U);
    }
    {
        const auto store = open_store(static_cast<std::int64_t>(entry_bytes + content_bytes));
        ASSERT_TRUE(store->load_sync(kOwner, run_id).has_value());
        EXPECT_EQ(SqliteStoreShadowAccess::kept_streams(*store).size(), 1U);
        EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(*store).kept_bytes, entry_bytes + content_bytes);
        EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(*store).content_streams, 1U);
    }
}

// ---- A tail read of the context publications reads the frames the answer lies in ----

// A run whose segments 2 to N each carry the next context epoch (epoch e in segment e + 1). `after` names the epoch the
// answer starts after: the read goes back from the head only as far as the segment of that epoch.
TEST(SqliteV3KeptContextTail, ATailReadFetchesTheFramesTheAnswerLiesIn) {
    for (const std::uint64_t frame_k : {std::uint64_t{2}, std::uint64_t{8}}) {
        SCOPED_TRACE("frame_k=" + std::to_string(frame_k));
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-context-tail-");
        const std::string                                  db_path = dir.file("store.db");
        const ShadowHookGuard                              guard(db_path);
        const auto                                         open_store = [&] {
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path, [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
            return std::make_unique<SQLiteProgramTransitionStore>(db_path, uncached_v3_options());
        };
        constexpr std::uint64_t segments = 64;
        const std::string       run_id   = "run-context-tail";
        std::vector<std::string> epoch_ids;
        {
            const auto writer = open_store();
            SqliteStoreShadowAccess::reset_segment_fetch_stats(*writer);
            auto head = mv3::first_pub(run_id, mv3::solo_budget(), 10);
            ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
            std::optional<ProgramContextPublication> last_context;
            for (std::uint64_t seq = 2; seq <= segments; ++seq) {
                auto next = build_step_publication(run_id, head, seq, false);
                last_context = make_context_pub(run_id, seq - 1,
                                                last_context ? std::optional<std::string>(last_context->epoch.id())
                                                             : std::nullopt);
                next.context_publication = last_context;
                epoch_ids.push_back(last_context->epoch.id());
                ASSERT_EQ(writer->compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                head = std::move(next);
            }
        }
        const std::uint64_t epochs = segments - 1;

        const auto store = open_store();
        const auto all   = store->load_context_publications_sync(kOwner, run_id, 0);
        ASSERT_EQ(all.size(), epochs);
        for (const std::uint64_t after : {epochs - 1, epochs - 2, epochs / 2, epochs}) {
            SCOPED_TRACE("after epoch " + std::to_string(after));
            SqliteStoreShadowAccess::reset_segment_fetch_stats(*store);
            const auto tail  = store->load_context_publications_sync(kOwner, run_id, after);
            const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(*store);
            ASSERT_EQ(tail.size(), epochs - after);
            for (std::size_t i = 0; i < tail.size(); ++i) {
                EXPECT_EQ(tail[i].epoch.id(), all[static_cast<std::size_t>(after) + i].epoch.id());
            }
            // The segment of epoch `after` is the oldest one the read needs (as the boundary of the tail); the head is the newest.
            const std::uint64_t lowest = std::max<std::uint64_t>(after + 1, 1);
            EXPECT_LE(fetch.segments, tail_frame_segment_bound(frame_k, lowest, segments));
        }
    }
}

// A tail is checked from the epoch it follows: a head whose epoch does not follow the one before it is refused by a tail
// read that holds both, and by a tail read that holds only the head and finds the epoch it should follow.
TEST(SqliteV3KeptContextTail, ABreakInTheChainAtTheEndOfATailIsRefused) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-context-tail-break-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         open_store = [&] {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        return std::make_unique<SQLiteProgramTransitionStore>(db_path.string(), uncached_v3_options());
    };
    const std::string run_id = "run-tail-break";
    auto              head   = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    std::optional<ProgramContextPublication> last_context;
    {
        const auto writer = open_store();
        ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, head), ProgramTransitionPublishResult::Published);
        for (std::uint64_t seq = 2; seq <= 4; ++seq) {
            auto next = build_step_publication(run_id, head, seq, false);
            last_context = make_context_pub(run_id, seq - 1,
                                            last_context ? std::optional<std::string>(last_context->epoch.id())
                                                         : std::nullopt);
            next.context_publication = last_context;
            ASSERT_EQ(writer->compare_publish_sync(kOwner, head.journal_record.id, 1, next),
                      ProgramTransitionPublishResult::Published);
            head = std::move(next);
        }
    }
    auto broken                = mv3::keep_pub(head, 50, 2);
    broken.context_publication = make_context_pub(run_id, 5, mv3::digest('7'));  // epoch 5 names no stored epoch
    write_without_validation(db_path, head.journal_record.id, 1, broken);

    const auto store = open_store();
    EXPECT_THROW((void)store->load_context_publications_sync(kOwner, run_id, 0), std::invalid_argument);
    EXPECT_THROW((void)store->load_context_publications_sync(kOwner, run_id, 1), std::invalid_argument);
    EXPECT_THROW((void)store->load_context_publications_sync(kOwner, run_id, 3), std::invalid_argument)
        << "the tail holds epoch 5 and the epoch 3 it should follow";
    EXPECT_THROW((void)store->load_context_publications_sync(kOwner, run_id, 4), std::invalid_argument)
        << "epoch 4 is not stored: the epoch the tail follows is 3, and epoch 5 does not follow it";
    EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(*store).empty()) << "reads that fail keep nothing";
}

// ---- Statements of the binary layout are prepared once per connection (the store's one statement cache) ----

// SQLite consults the authorizer when it compiles a statement (a prepare, or the re-prepare after a schema change) and
// never when it runs one that is already compiled: the count is every compile of the connection, whoever asks for it.
class CompileCounter {
public:
    explicit CompileCounter(sqlite3* db, sqlite3* reader_db = nullptr) : db_(db), reader_db_(reader_db) {
        if (db_ != nullptr) sqlite3_set_authorizer(db_, &CompileCounter::on_compile, this);
        if (reader_db_ != nullptr && reader_db_ != db_) {
            sqlite3_set_authorizer(reader_db_, &CompileCounter::on_compile, this);
        }
    }
    ~CompileCounter() {
        if (reader_db_ != nullptr && reader_db_ != db_) {
            sqlite3_set_authorizer(reader_db_, nullptr, nullptr);
        }
        if (db_ != nullptr) sqlite3_set_authorizer(db_, nullptr, nullptr);
    }
    CompileCounter(const CompileCounter&)            = delete;
    CompileCounter& operator=(const CompileCounter&) = delete;

    [[nodiscard]] std::uint64_t calls() const noexcept { return calls_; }
    /// Compiles of ROLLBACK among the calls: the unwind paths of the transaction guards send it as a one-shot statement.
    [[nodiscard]] std::uint64_t rollbacks() const noexcept { return rollbacks_; }

private:
    static int on_compile(void* self, int action, const char* first, const char*, const char*, const char*) {
        auto* counter = static_cast<CompileCounter*>(self);
        ++counter->calls_;
        if (action == SQLITE_TRANSACTION && first != nullptr && std::string_view(first) == "ROLLBACK") {
            ++counter->rollbacks_;
        }
        return SQLITE_OK;
    }

    sqlite3*      db_        = nullptr;
    sqlite3*      reader_db_ = nullptr;
    std::uint64_t calls_     = 0;
    std::uint64_t rollbacks_ = 0;
};

struct StatementFacts {
    std::uint64_t  prepares = 0;
    std::uint64_t  compiles = 0;
    std::ptrdiff_t idle     = 0;
    std::ptrdiff_t texts    = 0;  // statement texts the call added to the cache
};

StatementFacts measure_statements(const SQLiteProgramTransitionStore& store,
                                  const CompileCounter&               compiles,
                                  const std::function<void()>&        operation) {
    const auto before = SqliteStoreShadowAccess::statement_cache_stats(store);
    SqliteStoreShadowAccess::reset_statement_prepare_count(store);
    const std::uint64_t compiles_before = compiles.calls();
    operation();
    const auto after = SqliteStoreShadowAccess::statement_cache_stats(store);
    return StatementFacts{after.prepares, compiles.calls() - compiles_before,
                          static_cast<std::ptrdiff_t>(after.idle) - static_cast<std::ptrdiff_t>(before.idle),
                          static_cast<std::ptrdiff_t>(after.texts) - static_cast<std::ptrdiff_t>(before.texts)};
}

std::unique_ptr<SQLiteProgramTransitionStore> open_store_with_k(const std::string& db_path,
                                                                std::uint64_t      frame_k,
                                                                bool               cached_records) {
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path, [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
    return std::make_unique<SQLiteProgramTransitionStore>(db_path,
                                                          cached_records ? default_v3_options() : uncached_v3_options());
}

// One run's chain of publications, advanced one step at a time.
struct StatementChain {
    std::string                  run_id;
    bool                         with_lineage = false;
    ProgramTransitionPublication last;
    std::uint64_t                event_seq = 2;
    std::uint64_t                cmd_seq   = 1;

    explicit StatementChain(std::string id)
        : run_id(std::move(id)), last(mv3::first_pub(run_id, mv3::solo_budget(), 10)) {}

    ProgramTransitionPublication first(bool lineage) {
        with_lineage = lineage;
        if (with_lineage) mv3::attach_initial_lineage(last);
        return last;
    }

    ProgramTransitionPublication next(bool add_command) {
        auto pub = mv3::with_run_data(mv3::next_pub(last, static_cast<std::int64_t>(10 * event_seq)),
                                      [&](ProgramRunRecordData& data) { data.event_sequence = event_seq; });
        pub.events = {mv3::make_event(run_id, event_seq, ProgramEventKind::Started,
                                      ProgramStartedEvent{mv3::solo_budget()},
                                      static_cast<std::int64_t>(10 * event_seq))};
        if (add_command) {
            pub.commands = {cmd_seq == 1 ? mv3::command_for(run_id, 1) : mv3::await_for(cmd_seq)};
            ++cmd_seq;
        }
        if (with_lineage) mv3::attach_same_generation_lineage(pub, *last.run_lineage);
        ++event_seq;
        return pub;
    }
};

std::string describe_facts(const StatementFacts& facts) {
    return "prepares=" + std::to_string(facts.prepares) + " compiles=" + std::to_string(facts.compiles) +
           " idle_delta=" + std::to_string(facts.idle) + " new_texts=" + std::to_string(facts.texts);
}

// For each public operation, on a store opened for the purpose (its cache empty): the first call prepares each
// statement it needs once and keeps it; the calls after that prepare nothing and compile nothing, for any statement of
// the layout (readers, the segment fetcher, the writer, the routing reads, the data version, BEGIN and COMMIT).
void run_prepare_counts(std::uint64_t frame_k, bool with_lineage) {
    SCOPED_TRACE("frame_k=" + std::to_string(frame_k) + " with_lineage=" + (with_lineage ? "true" : "false"));
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-kept-prepares-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              hook_guard(db_path);

    StatementChain chain("run-prepares");
    const std::string rel_parent = "run-prepares-parent";
    RunBudget         rel_budget = mv3::parent_budget();
    rel_budget.max_total_children = 64;
    {
        const auto writer = open_store_with_k(db_path, frame_k, true);
        ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, chain.first(with_lineage)),
                  ProgramTransitionPublishResult::Published);
        for (std::uint64_t step = 0; step < 2 * frame_k + 3; ++step) {
            auto pub = chain.next(step % 3 == 0);
            ASSERT_EQ(writer->compare_publish_sync(kOwner, chain.last.journal_record.id, 1, pub),
                      ProgramTransitionPublishResult::Published);
            chain.last = std::move(pub);
        }
        auto rel_start = mv3::first_pub(rel_parent, rel_budget, 10);
        ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, rel_start), ProgramTransitionPublishResult::Published);
        for (int child = 0; child < 3; ++child) {
            ASSERT_EQ(writer
                          ->insert_child_relation_sync(kOwner, rel_parent, 1,
                                                       mv3::child_record("child-old-" + std::to_string(child),
                                                                         mv3::leaf_grant(), rel_parent, 1,
                                                                         ProgramChildState::Publishing))
                          .status,
                      ProgramChildRelationStatus::Applied);
        }
    }

    std::uint64_t new_runs     = 0;
    std::uint64_t new_children = 0;
    struct Operation {
        std::string                                           name;
        std::function<void(SQLiteProgramTransitionStore&)> run;
        // Calls after the first that still meet a new shape of the data (a takeover of a takeover): they are made before
        // the steady state is measured.
        int warmup = 0;
    };
    std::vector<Operation> operations = {
        {"latest_sync", [&](auto& s) { ASSERT_TRUE(s.latest_sync(kOwner, chain.run_id).has_value()); }},
        {"load_sync", [&](auto& s) { ASSERT_TRUE(s.load_sync(kOwner, chain.run_id).has_value()); }},
        {"load_run_publication_head_sync",
         [&](auto& s) { ASSERT_TRUE(s.load_run_publication_head_sync(kOwner, chain.run_id).has_value()); }},
        {"load_command_publication_head_sync",
         [&](auto& s) { ASSERT_TRUE(s.load_command_publication_head_sync(kOwner, chain.run_id).has_value()); }},
        {"load_events_sync (replay from the start)",
         [&](auto& s) { ASSERT_FALSE(s.load_events_sync(kOwner, chain.run_id, 0).empty()); }},
        {"load_events_sync (a page at the end)",
         [&](auto& s) { ASSERT_FALSE(s.load_events_sync(kOwner, chain.run_id, chain.event_seq - 3).empty()); }},
        {"load_effects_sync", [&](auto& s) { (void)s.load_effects_sync(kOwner, chain.run_id, 0); }},
        {"verify_stored_history_sync", [&](auto& s) { s.verify_stored_history_sync(kOwner, chain.run_id); }},
        {"load_child_relations_sync",
         [&](auto& s) { ASSERT_EQ(s.load_child_relations_sync(kOwner, rel_parent, false).size(), 3U); }},
        {"load_child_relation_sync",
         [&](auto& s) { ASSERT_TRUE(s.load_child_relation_sync(kOwner, rel_parent, "child-old-1").has_value()); }},
        {"increment", [&](auto& s) {
             auto pub = chain.next(false);
             ASSERT_EQ(s.compare_publish_sync(kOwner, chain.last.journal_record.id, 1, pub),
                       ProgramTransitionPublishResult::Published);
             chain.last = std::move(pub);
         }},
        {"increment with a command", [&](auto& s) {
             auto pub = chain.next(true);
             ASSERT_EQ(s.compare_publish_sync(kOwner, chain.last.journal_record.id, 1, pub),
                       ProgramTransitionPublishResult::Published);
             chain.last = std::move(pub);
         }},
        {"first publication of a new run", [&](auto& s) {
             auto pub = mv3::first_pub("run-prepares-new-" + std::to_string(new_runs++), mv3::solo_budget(), 10);
             if (with_lineage) mv3::attach_initial_lineage(pub);
             ASSERT_EQ(s.compare_publish_sync(kOwner, {}, 1, pub), ProgramTransitionPublishResult::Published);
         }},
        {"load_javascript_commands_sync",
         [&](auto& s) { ASSERT_FALSE(s.load_javascript_commands_sync(kOwner, chain.run_id, 0).empty()); }},
        {"load_context_publications_sync", [&](auto& s) { (void)s.load_context_publications_sync(kOwner, chain.run_id, 0); }},
        {"load_hook_outbox_entries_sync", [&](auto& s) { (void)s.load_hook_outbox_entries_sync(kOwner, chain.run_id); }},
        {"insert_child_relation_sync", [&](auto& s) {
             ASSERT_EQ(s.insert_child_relation_sync(
                            kOwner, rel_parent, 1,
                            mv3::child_record("child-new-" + std::to_string(new_children++), mv3::leaf_grant(),
                                              rel_parent, 1, ProgramChildState::Publishing))
                           .status,
                       ProgramChildRelationStatus::Applied);
         }},
    };
    // A takeover moves the run's fence; the operations after it read the chain with the takeover on its head.
    operations.push_back({"compare_publish_takeover_sync", [&](auto& s) {
                              const auto journal = s.latest_sync(kOwner, chain.run_id);
                              const auto run     = s.load_sync(kOwner, chain.run_id);
                              ASSERT_TRUE(journal.has_value() && run.has_value());
                              ASSERT_EQ(s.compare_publish_takeover_sync(kOwner, chain.run_id, journal->id,
                                                                        run->continuation().fence),
                                        ProgramTransitionPublishResult::Published);
                          },
                          1});
    if (with_lineage) {
        operations.push_back({"load_run_lineage_sync", [&](auto& s) {
                                  ASSERT_TRUE(s.load_run_lineage_sync(kOwner, chain.run_id).has_value());
                              }});
        operations.push_back({"load_lineage_sync", [&](auto& s) {
                                  ASSERT_TRUE(s.load_lineage_sync(kOwner, chain.last.run_lineage->lineage_id())
                                                  .has_value());
                              }});
    }

    for (const auto& operation : operations) {
        SCOPED_TRACE(operation.name);
        const auto           store = open_store_with_k(db_path, frame_k, false);
        const CompileCounter compiles(SqliteStoreShadowAccess::database_handle(*store),
                                      SqliteStoreShadowAccess::reader_database_handle(*store));
        const auto           first  = measure_statements(*store, compiles, [&] { operation.run(*store); });
        for (int warm = 0; warm < operation.warmup; ++warm) operation.run(*store);
        const auto           second = measure_statements(*store, compiles, [&] { operation.run(*store); });
        const auto           third  = measure_statements(*store, compiles, [&] { operation.run(*store); });
        std::cout << "[prepares] k=" << frame_k << " lineage=" << (with_lineage ? 1 : 0) << " " << operation.name
                  << " | first: " << describe_facts(first) << " | steady: " << describe_facts(second) << " | "
                  << describe_facts(third) << std::endl;

        // The first call prepares what it needs, each statement once, and every one of them is kept for the next call.
        EXPECT_GT(first.prepares, 0U);
        EXPECT_EQ(static_cast<std::ptrdiff_t>(first.prepares), first.idle);
        // Each statement text once: no text was prepared a second time for a nested use of it.
        EXPECT_EQ(static_cast<std::ptrdiff_t>(first.prepares), first.texts);
        // The calls after it prepare nothing through the cache and compile nothing at all on the connection.
        for (const auto* steady : {&second, &third}) {
            EXPECT_EQ(steady->prepares, 0U);
            EXPECT_EQ(steady->compiles, 0U);
            EXPECT_EQ(steady->idle, 0);
            EXPECT_EQ(steady->texts, 0);
        }
    }
}

TEST(SqliteV3KeptStatementsPreparedOnce, EveryOperationPreparesItsStatementsOnTheFirstCallAndNothingAfter) {
    for (const std::uint64_t frame_k : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{8}}) {
        for (const bool with_lineage : {false, true}) {
            run_prepare_counts(frame_k, with_lineage);
        }
    }
}


// A plain pair of connections to one WAL file, one of them with a registered statement cache.
struct CachedConnectionPair {
    neograph::graph::test_support::UniqueTempDir dir{"neograph-sqlite-statement-cache-"};
    sqlite3*                                     cached = nullptr;
    sqlite3*                                     other  = nullptr;
    StatementCache                               cache;

    CachedConnectionPair() {
        const std::string path = dir.file("cache.db");
        for (sqlite3** handle : {&cached, &other}) {
            if (sqlite3_open_v2(path.c_str(), handle, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                                nullptr) != SQLITE_OK) {
                throw std::runtime_error("cannot open a connection of the statement cache test");
            }
            sqlite3_busy_timeout(*handle, 30000);
        }
        run(other, "PRAGMA journal_mode = WAL");
        run(other, "CREATE TABLE t(x INTEGER PRIMARY KEY, y INTEGER)");
        run(other, "INSERT INTO t VALUES (1, NULL), (2, 10), (3, 10)");
        register_statement_cache(cached, &cache);
    }

    ~CachedConnectionPair() {
        unregister_statement_cache(cached);
        cache.clear();
        sqlite3_close(cached);
        sqlite3_close(other);
    }
    CachedConnectionPair(const CachedConnectionPair&)            = delete;
    CachedConnectionPair& operator=(const CachedConnectionPair&) = delete;

    static void run(sqlite3* db, const char* sql) {
        char* error = nullptr;
        if (sqlite3_exec(db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
            const std::string message = error != nullptr ? error : "sqlite3_exec failed";
            sqlite3_free(error);
            throw std::runtime_error(std::string(sql) + ": " + message);
        }
    }

    std::int64_t scalar(const char* sql) const {
        const PooledStatement stmt(cached, sql);
        EXPECT_EQ(sqlite3_step(stmt.get()), SQLITE_ROW);
        return sqlite3_column_int64(stmt.get(), 0);
    }
};

// A statement left mid-step by an exception goes back reset: the connection holds no read snapshot, so another
// connection's commit is seen by the next statement of the connection.
TEST(SqliteV3KeptStatementCache, AStatementReturnedAfterAnExceptionIsResetAndHoldsNoReadSnapshot) {
    CachedConnectionPair pair;
    sqlite3_stmt*        used = nullptr;
    try {
        const PooledStatement stmt(pair.cached, "SELECT x FROM t ORDER BY x");
        used = stmt.get();
        ASSERT_EQ(sqlite3_step(stmt.get()), SQLITE_ROW);
        ASSERT_EQ(sqlite3_txn_state(pair.cached, "main"), SQLITE_TXN_READ);
        throw std::runtime_error("the caller fails with the row pending");
    } catch (const std::runtime_error&) {
    }
    EXPECT_EQ(sqlite3_txn_state(pair.cached, "main"), SQLITE_TXN_NONE);
    EXPECT_EQ(pair.cache.stats().idle, 1U);

    CachedConnectionPair::run(pair.other, "INSERT INTO t VALUES (4, 10)");
    EXPECT_EQ(pair.scalar("SELECT count(*) FROM t"), 4);

    const PooledStatement again(pair.cached, "SELECT x FROM t ORDER BY x");
    EXPECT_EQ(again.get(), used) << "the same statement is handed out again";
    EXPECT_EQ(sqlite3_stmt_busy(again.get()), 0);
    ASSERT_EQ(sqlite3_step(again.get()), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int64(again.get(), 0), 1) << "it starts from the first row";
    EXPECT_EQ(pair.cache.stats().prepares, 2U) << "the SELECT x and the count";
}

// The same read through a store: a stored row that cannot be read stops a read with its statement mid-step; after the
// row is put right by another connection the next read of the store sees the commit.
TEST(SqliteV3KeptStatementCache, AReadThatFailsWithARowPendingLeavesTheNextReadTheCommitOfAnotherConnection) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-statement-fail-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              hook_guard(db_path);
    const auto                                         store = open_store_with_k(db_path, 2, false);

    const std::string run_id = "run-failing-read";
    auto              first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    ASSERT_EQ(store->compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
    const auto head = store->latest_sync(kOwner, run_id);
    ASSERT_TRUE(head.has_value());
    ASSERT_TRUE(store->load_sync(kOwner, run_id).has_value());

    sqlite3* other = nullptr;
    ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &other, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr),
              SQLITE_OK);
    sqlite3_busy_timeout(other, 30000);
    struct Close {
        sqlite3* db;
        ~Close() { sqlite3_close(db); }
    } close_other{other};
    CachedConnectionPair::run(other, "UPDATE main.run_ref SET fence = -7");

    // The ref row is read column by column: the statement is on its row when the negative fence is refused.
    EXPECT_ANY_THROW((void)store->latest_sync(kOwner, run_id));
    EXPECT_ANY_THROW((void)store->load_sync(kOwner, run_id));
    EXPECT_EQ(sqlite3_txn_state(SqliteStoreShadowAccess::database_handle(*store), "main"), SQLITE_TXN_NONE);

    CachedConnectionPair::run(other, "UPDATE main.run_ref SET fence = 1");
    const auto after = store->latest_sync(kOwner, run_id);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->id, head->id);
    EXPECT_TRUE(store->load_sync(kOwner, run_id).has_value());
}

// Bindings do not outlive the use: a second use that binds nothing sees NULL, not the first use's value.
TEST(SqliteV3KeptStatementCache, ABindingOfTheLastUseIsNotSeenByTheNextUse) {
    CachedConnectionPair pair;
    const char*          sql = "SELECT count(*) FROM t WHERE y IS ?1";
    {
        const PooledStatement first(pair.cached, sql);
        ASSERT_EQ(sqlite3_bind_int64(first.get(), 1, 10), SQLITE_OK);
        ASSERT_EQ(sqlite3_step(first.get()), SQLITE_ROW);
        EXPECT_EQ(sqlite3_column_int64(first.get(), 0), 2);
    }
    {
        const PooledStatement second(pair.cached, sql);
        ASSERT_EQ(sqlite3_step(second.get()), SQLITE_ROW);
        EXPECT_EQ(sqlite3_column_int64(second.get(), 0), 1) << "nothing bound: y IS NULL";
    }
    {
        const PooledStatement third(pair.cached, sql);
        ASSERT_EQ(sqlite3_bind_null(third.get(), 1), SQLITE_OK);
        ASSERT_EQ(sqlite3_step(third.get()), SQLITE_ROW);
        EXPECT_EQ(sqlite3_column_int64(third.get(), 0), 1);
    }
    EXPECT_EQ(pair.cache.stats().prepares, 1U) << "one text, one statement, used three times";
}

// A second use of a text while the first is still on its rows gets a second statement; both are kept afterwards.
TEST(SqliteV3KeptStatementCache, ANestedUseOfTheSameTextWhileTheOuterOneIsMidStepGetsAStatementOfItsOwn) {
    CachedConnectionPair pair;
    const char*          sql = "SELECT x FROM t WHERE x >= ?1 ORDER BY x";
    {
        const PooledStatement outer(pair.cached, sql);
        ASSERT_EQ(sqlite3_bind_int64(outer.get(), 1, 2), SQLITE_OK);
        ASSERT_EQ(sqlite3_step(outer.get()), SQLITE_ROW);
        EXPECT_EQ(sqlite3_column_int64(outer.get(), 0), 2);
        {
            const PooledStatement inner(pair.cached, sql);
            EXPECT_NE(inner.get(), outer.get());
            ASSERT_EQ(sqlite3_bind_int64(inner.get(), 1, 3), SQLITE_OK);
            ASSERT_EQ(sqlite3_step(inner.get()), SQLITE_ROW);
            EXPECT_EQ(sqlite3_column_int64(inner.get(), 0), 3);
        }
        EXPECT_EQ(sqlite3_column_int64(outer.get(), 0), 2) << "the outer statement still stands on its row";
        ASSERT_EQ(sqlite3_step(outer.get()), SQLITE_ROW);
        EXPECT_EQ(sqlite3_column_int64(outer.get(), 0), 3);
    }
    const auto stats = pair.cache.stats();
    EXPECT_EQ(stats.prepares, 2U);
    EXPECT_EQ(stats.texts, 1U);
    EXPECT_EQ(stats.idle, 2U);
    {
        const PooledStatement a(pair.cached, sql);
        const PooledStatement b(pair.cached, sql);
        EXPECT_EQ(pair.cache.stats().prepares, 2U) << "both come from the pool";
    }
}

// The cache is emptied before the connection closes: a plain close succeeds only when no statement is left.
TEST(SqliteV3KeptStatementCache, AnEmptiedCacheLeavesNoStatementAndTheConnectionClosesAtOnce) {
    CachedConnectionPair pair;
    EXPECT_EQ(pair.scalar("SELECT count(*) FROM t"), 3);
    EXPECT_EQ(find_statement_cache(pair.cached), &pair.cache);
    EXPECT_NE(sqlite3_next_stmt(pair.cached, nullptr), nullptr) << "an idle statement is held";
    pair.cache.clear();
    EXPECT_EQ(sqlite3_next_stmt(pair.cached, nullptr), nullptr);
    EXPECT_EQ(pair.cache.stats().idle, 0U);
    EXPECT_EQ(pair.scalar("SELECT count(*) FROM t"), 3) << "the cache prepares again after it was emptied";
    pair.cache.clear();
    unregister_statement_cache(pair.cached);
    EXPECT_EQ(find_statement_cache(pair.cached), nullptr);
    {
        const PooledStatement unregistered(pair.cached, "SELECT count(*) FROM t");
        ASSERT_EQ(sqlite3_step(unregistered.get()), SQLITE_ROW);
    }
    EXPECT_EQ(sqlite3_next_stmt(pair.cached, nullptr), nullptr) << "with no cache a statement lasts one scope";
    register_statement_cache(pair.cached, &pair.cache);
}

#if defined(__linux__)
// The store closes its connection when it goes: no handle to its file stays open (a connection with a statement left
// is only half closed and keeps the file).
std::size_t open_handles_of_files_under(const fs::path& dir) {
    std::size_t count = 0;
    for (const auto& entry : fs::directory_iterator("/proc/self/fd")) {
        std::error_code error;
        const fs::path  target = fs::read_symlink(entry.path(), error);
        if (error) continue;
        const std::string text = target.string();
        if (text.rfind(dir.string(), 0) == 0) ++count;
    }
    return count;
}

TEST(SqliteV3KeptStatementCache, AStoreThatWentLeavesNoHandleOfItsFileOpen) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-statement-close-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              hook_guard(db_path);
    {
        const auto store = open_store_with_k(db_path, 2, false);
        StatementChain chain("run-close");
        ASSERT_EQ(store->compare_publish_sync(kOwner, {}, 1, chain.first(false)),
                  ProgramTransitionPublishResult::Published);
        ASSERT_TRUE(store->load_sync(kOwner, chain.run_id).has_value());
        ASSERT_TRUE(store->latest_sync(kOwner, chain.run_id).has_value());
        EXPECT_GT(SqliteStoreShadowAccess::statement_cache_stats(*store).idle, 0U);
        EXPECT_GT(open_handles_of_files_under(dir.path()), 0U);
    }
    EXPECT_EQ(open_handles_of_files_under(dir.path()), 0U);
}
#endif

// A new write codec on the connection starts from an empty cache: the first read after it prepares again, the reads
// after that do not.
TEST(SqliteV3KeptStatementCache, ReconfiguringTheWriteCodecEmptiesTheCache) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-statement-reconfigure-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              hook_guard(db_path);
    const auto                                         store = open_store_with_k(db_path, 2, false);

    StatementChain chain("run-reconfigure");
    ASSERT_EQ(store->compare_publish_sync(kOwner, {}, 1, chain.first(false)), ProgramTransitionPublishResult::Published);
    const auto read = [&] { ASSERT_TRUE(store->load_sync(kOwner, chain.run_id).has_value()); };
    read();
    SqliteStoreShadowAccess::reset_statement_prepare_count(*store);
    read();
    ASSERT_EQ(SqliteStoreShadowAccess::statement_cache_stats(*store).prepares, 0U);
    ASSERT_GT(SqliteStoreShadowAccess::statement_cache_stats(*store).idle, 0U);

    SqliteStoreShadowAccess::reconfigure_write_codec(*store, mv3::config_with_k(2));
    SqliteStoreShadowAccess::reset_statement_prepare_count(*store);
    read();
    EXPECT_GT(SqliteStoreShadowAccess::statement_cache_stats(*store).prepares, 0U);
    SqliteStoreShadowAccess::reset_statement_prepare_count(*store);
    read();
    EXPECT_EQ(SqliteStoreShadowAccess::statement_cache_stats(*store).prepares, 0U);
}

// Statements prepared before another connection changed the schema still work: SQLite compiles them again itself, the
// cache prepares nothing, and the answers are the ones of a store that never had a statement kept.
TEST(SqliteV3KeptStatementCache, StatementsPreparedBeforeASchemaChangeByAnotherConnectionStillWork) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-statement-schema-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              hook_guard(db_path);
    const auto           store = open_store_with_k(db_path, 2, false);
    const CompileCounter compiles(SqliteStoreShadowAccess::database_handle(*store),
                                  SqliteStoreShadowAccess::reader_database_handle(*store));

    StatementChain chain("run-schema-change");
    ASSERT_EQ(store->compare_publish_sync(kOwner, {}, 1, chain.first(true)), ProgramTransitionPublishResult::Published);
    for (int step = 0; step < 5; ++step) {
        auto pub = chain.next(step == 0);
        ASSERT_EQ(store->compare_publish_sync(kOwner, chain.last.journal_record.id, 1, pub),
                  ProgramTransitionPublishResult::Published);
        chain.last = std::move(pub);
    }
    const auto read_all = [&] {
        ASSERT_TRUE(store->load_sync(kOwner, chain.run_id).has_value());
        ASSERT_EQ(store->latest_sync(kOwner, chain.run_id)->id, chain.last.journal_record.id);
        ASSERT_EQ(store->load_events_sync(kOwner, chain.run_id, 0).size(), 6U);
        ASSERT_TRUE(store->load_run_lineage_sync(kOwner, chain.run_id).has_value());
    };
    sqlite3* other = nullptr;
    ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &other, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr),
              SQLITE_OK);
    sqlite3_busy_timeout(other, 30000);
    struct Close {
        sqlite3* db;
        ~Close() { sqlite3_close(db); }
    } close_other{other};
    // Warm the cold read statements (including lineage segment reads that write-kept LineageHeadContent would
    // otherwise bypass under an unchanged data_version) before measuring warm and schema-change behavior.
    CachedConnectionPair::run(other, "CREATE TABLE warm_baseline(x INTEGER)");
    read_all();
    const auto warm = measure_statements(*store, compiles, read_all);
    ASSERT_EQ(warm.compiles, 0U);

    CachedConnectionPair::run(other, "CREATE TABLE unrelated_after_open(x INTEGER)");

    const auto changed = measure_statements(*store, compiles, read_all);
    EXPECT_EQ(changed.prepares, 0U) << "the cache did not prepare: SQLite compiled the statements again itself";
    EXPECT_GT(changed.compiles, 0U);
    const auto settled = measure_statements(*store, compiles, read_all);
    EXPECT_EQ(settled.prepares, 0U);
    EXPECT_EQ(settled.compiles, 0U);

    auto pub = chain.next(false);
    ASSERT_EQ(store->compare_publish_sync(kOwner, chain.last.journal_record.id, 1, pub),
              ProgramTransitionPublishResult::Published);
}

// ---- A write or a read that asks for no digest does not read the digest indexes ----

// The three digest indexes (effect id, capsule, synthesis head) are looked up only when a call asks whether a digest is
// held. A segment fetch that carried their digests along read rows nobody asked for: a damaged index row was visited
// and accepted by a call that has no use for it. The connection's authorizer sees every column a statement reads when
// it is compiled; statements are compiled again after it is set.
class IndexReadRecorder {
public:
    explicit IndexReadRecorder(sqlite3* db, sqlite3* reader_db = nullptr) : db_(db), reader_db_(reader_db) {
        if (db_ != nullptr) sqlite3_set_authorizer(db_, &IndexReadRecorder::on_compile, this);
        if (reader_db_ != nullptr && reader_db_ != db_) {
            sqlite3_set_authorizer(reader_db_, &IndexReadRecorder::on_compile, this);
        }
    }
    ~IndexReadRecorder() {
        if (reader_db_ != nullptr && reader_db_ != db_) {
            sqlite3_set_authorizer(reader_db_, nullptr, nullptr);
        }
        if (db_ != nullptr) sqlite3_set_authorizer(db_, nullptr, nullptr);
    }
    IndexReadRecorder(const IndexReadRecorder&)            = delete;
    IndexReadRecorder& operator=(const IndexReadRecorder&) = delete;

    [[nodiscard]] const std::set<std::string>& tables() const noexcept { return tables_; }
    void                                       clear() { tables_.clear(); }

private:
    static int on_compile(void* self, int action, const char* table, const char*, const char*, const char*) {
        if (action == SQLITE_READ && table != nullptr) {
            const std::string_view name(table);
            if (name == "effect_id_index" || name == "capsule_index" || name == "synthesis_head_index") {
                static_cast<IndexReadRecorder*>(self)->tables_.emplace(name);
            }
        }
        return SQLITE_OK;
    }

    sqlite3*              db_        = nullptr;
    sqlite3*              reader_db_ = nullptr;
    std::set<std::string> tables_;
};

TEST(SqliteV3KeptIndexesNotRead, AWriteAndTheReadsOfARunAskNoDigestSoReadNoDigestIndex) {
    for (const std::uint64_t frame_k : {std::uint64_t{2}, std::uint64_t{8}}) {
        SCOPED_TRACE("frame_k=" + std::to_string(frame_k));
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-index-not-read-");
        const std::string                                  db_path = dir.file("store.db");
        const ShadowHookGuard                              guard(db_path);
        StatementChain                                     chain("run-index-not-read");
        {
            const auto writer = open_store_with_k(db_path, frame_k, true);
            ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, chain.first(true)),
                      ProgramTransitionPublishResult::Published);
            for (std::uint64_t step = 0; step < 2 * frame_k + 2; ++step) {
                auto pub = chain.next(step % 3 == 0);
                ASSERT_EQ(writer->compare_publish_sync(kOwner, chain.last.journal_record.id, 1, pub),
                          ProgramTransitionPublishResult::Published);
                chain.last = std::move(pub);
            }
        }
        const auto store = open_store_with_k(db_path, frame_k, false);
        // Every statement compiles for its use, so the recorder sees each one of every call.
        SqliteStoreShadowAccess::set_statement_cache_enabled(*store, false);
        IndexReadRecorder recorder(SqliteStoreShadowAccess::database_handle(*store),
                                   SqliteStoreShadowAccess::reader_database_handle(*store));
        const auto            expect_no_index_read = [&](const char* label, const std::function<void()>& call) {
            recorder.clear();
            call();
            EXPECT_TRUE(recorder.tables().empty()) << label << " read " << recorder.tables().size() << " digest index table(s)";
        };
        expect_no_index_read("load_sync", [&] { ASSERT_TRUE(store->load_sync(kOwner, chain.run_id).has_value()); });
        expect_no_index_read("latest_sync", [&] { ASSERT_TRUE(store->latest_sync(kOwner, chain.run_id).has_value()); });
        expect_no_index_read("load_events_sync from the start",
                             [&] { ASSERT_FALSE(store->load_events_sync(kOwner, chain.run_id, 0).empty()); });
        expect_no_index_read("load_events_sync tail",
                             [&] { ASSERT_FALSE(store->load_events_sync(kOwner, chain.run_id, chain.event_seq - 3).empty()); });
        expect_no_index_read("load_effects_sync", [&] { (void)store->load_effects_sync(kOwner, chain.run_id, 0); });
        expect_no_index_read("compare_publish_sync (an increment)", [&] {
            auto pub = chain.next(false);
            ASSERT_EQ(store->compare_publish_sync(kOwner, chain.last.journal_record.id, 1, pub),
                      ProgramTransitionPublishResult::Published);
            chain.last = std::move(pub);
        });
        expect_no_index_read("compare_publish_sync (an increment with a command)", [&] {
            auto pub = chain.next(true);
            ASSERT_EQ(store->compare_publish_sync(kOwner, chain.last.journal_record.id, 1, pub),
                      ProgramTransitionPublishResult::Published);
            chain.last = std::move(pub);
        });
    }
}

// ---- R17: the trade of the context tail read, pinned; a failing call; null handles; the capacity of an entry ----

// A stream whose segments carry the given context publications (segment 1 carries none), written without validation.
// Epoch ids are chosen by the caller, so a stream can hold an epoch that follows nothing stored.
struct ContextStreamFile {
    neograph::graph::test_support::UniqueTempDir dir{"neograph-sqlite-context-stream-"};
    std::string                                  db_path = dir.file("store.db");
    ShadowHookGuard                              guard{db_path};
    std::string                                  run_id;

    ContextStreamFile(std::string id, const std::vector<ProgramContextPublication>& per_segment) : run_id(std::move(id)) {
        auto head = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        {
            const auto writer = open();
            if (writer->compare_publish_sync(kOwner, {}, 1, head) != ProgramTransitionPublishResult::Published) {
                throw std::runtime_error("the first publication was refused");
            }
        }
        std::int64_t time = 20;
        for (const auto& context : per_segment) {
            auto next                = mv3::next_pub(head, time);
            time += 10;
            next.context_publication = context;
            write_without_validation(fs::path(db_path), head.journal_record.id, 1, next);
            head = std::move(next);
        }
    }

    [[nodiscard]] std::unique_ptr<SQLiteProgramTransitionStore> open() const {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path, [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        return std::make_unique<SQLiteProgramTransitionStore>(db_path, uncached_v3_options());
    }
};

// The trade of the context tail read: it verifies the segments it walks and the link from the epoch it follows to the
// first epoch it returns, and nothing below. A head epoch that names no stored parent is seen by a read that returns it
// or that follows an epoch below it; a read that starts at that epoch itself ("after" is its sequence) returns nothing,
// and only the stored-history verification refuses the stream.
TEST(SqliteV3KeptContextTailTrade, AReadThatFollowsTheHeadEpochReturnsNothingAndOnlyTheVerificationRefusesTheStream) {
    const std::string                       run_id = "run-trade-head";
    std::vector<ProgramContextPublication>  contexts;
    contexts.push_back(make_context_pub(run_id, 1));
    contexts.push_back(make_context_pub(run_id, 2, contexts.back().epoch.id()));
    contexts.push_back(make_context_pub(run_id, 3, contexts.back().epoch.id()));
    contexts.push_back(make_context_pub(run_id, 5, mv3::digest('7')));  // epoch 5 follows no stored epoch
    ContextStreamFile file(run_id, contexts);
    const auto        store = file.open();
    EXPECT_THROW((void)store->load_context_publications_sync(kOwner, run_id, 3), std::invalid_argument)
        << "the tail holds epoch 5 and the epoch 3 it should follow";
    EXPECT_TRUE(store->load_context_publications_sync(kOwner, run_id, 5).empty())
        << "after the head epoch itself nothing is returned, and nothing about the head is checked";
    EXPECT_THROW(store->verify_stored_history_sync(kOwner, run_id), std::invalid_argument);
    EXPECT_THROW((void)store->load_context_publications_sync(kOwner, run_id, 0), std::invalid_argument);
}

// Stored epochs that are not monotonic: the walk back stops at the first epoch not after `after`, so the tail it returns
// is cut there; the verification refuses the stream.
TEST(SqliteV3KeptContextTailTrade, ANonMonotonicStreamGivesTheCutTailAndOnlyTheVerificationRefusesIt) {
    const std::string                       run_id = "run-trade-order";
    std::vector<ProgramContextPublication>  contexts;
    contexts.push_back(make_context_pub(run_id, 5, mv3::digest('7')));
    contexts.push_back(make_context_pub(run_id, 2, mv3::digest('8')));
    contexts.push_back(make_context_pub(run_id, 3, contexts.back().epoch.id()));
    ContextStreamFile file(run_id, contexts);
    const auto        store = file.open();
    const auto        tail  = store->load_context_publications_sync(kOwner, run_id, 2);
    ASSERT_EQ(tail.size(), 1U) << "epoch 5 lies below the epoch the walk stopped at";
    EXPECT_EQ(tail.front().epoch.sequence(), 3U);
    EXPECT_THROW(store->verify_stored_history_sync(kOwner, run_id), std::invalid_argument);
    EXPECT_THROW((void)store->load_context_publications_sync(kOwner, run_id, 0), std::invalid_argument);
}

// A stream whose first epoch is 2 (epoch 1 was never stored): the epoch after 1 has no stored epoch to follow and is not
// a root, so it is refused by the read that returns it, whatever `after` is.
TEST(SqliteV3KeptContextTailTrade, AStreamThatStartsAtEpochTwoIsRefusedByAReadThatReturnsItsFirstEpoch) {
    const std::string                       run_id = "run-trade-start";
    std::vector<ProgramContextPublication>  contexts;
    contexts.push_back(make_context_pub(run_id, 2, mv3::digest('7')));  // epoch 1 was never stored
    contexts.push_back(make_context_pub(run_id, 3, contexts.back().epoch.id()));
    ContextStreamFile file(run_id, contexts);
    const auto        store = file.open();
    EXPECT_THROW((void)store->load_context_publications_sync(kOwner, run_id, 1), std::invalid_argument);
    EXPECT_THROW((void)store->load_context_publications_sync(kOwner, run_id, 0), std::invalid_argument);
    EXPECT_THROW(store->verify_stored_history_sync(kOwner, run_id), std::invalid_argument);
}

// A call that fails prepares nothing through the cache and compiles nothing but the ROLLBACK of its unwind path, which
// the transaction guards send as a one-shot statement.
TEST(SqliteV3KeptStatementCache, AFailingCallPreparesNothingAndCompilesOnlyItsRollback) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-statement-failing-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              hook_guard(db_path);
    const auto                                         store = open_store_with_k(db_path, 2, false);
    StatementChain                                     chain("run-failing-prepares");
    ASSERT_EQ(store->compare_publish_sync(kOwner, {}, 1, chain.first(false)), ProgramTransitionPublishResult::Published);
    sqlite3* other = nullptr;
    ASSERT_EQ(sqlite3_open_v2(db_path.c_str(), &other, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr), SQLITE_OK);
    sqlite3_busy_timeout(other, 30000);
    struct Close {
        sqlite3* db;
        ~Close() { sqlite3_close(db); }
    } close_other{other};
    CachedConnectionPair::run(other, "UPDATE main.run_ref SET fence = -7");

    const CompileCounter compiles(SqliteStoreShadowAccess::database_handle(*store),
                                  SqliteStoreShadowAccess::reader_database_handle(*store));
    const auto           fail = [&] { EXPECT_ANY_THROW((void)store->load_sync(kOwner, chain.run_id)); };
    fail();  // the first failing call prepares what the read needs
    SqliteStoreShadowAccess::reset_statement_prepare_count(*store);
    const std::uint64_t compiles_before   = compiles.calls();
    const std::uint64_t rollbacks_before  = compiles.rollbacks();
    fail();
    EXPECT_EQ(SqliteStoreShadowAccess::statement_cache_stats(*store).prepares, 0U);
    EXPECT_EQ(compiles.calls() - compiles_before, compiles.rollbacks() - rollbacks_before)
        << "every compile of the failing call is a ROLLBACK";
}

// Null handles: the cache refuses them before any SQLite call, as it refuses a text that does not prepare.
TEST(SqliteV3KeptStatementCache, ANullConnectionIsRefusedWithTheErrorOfAStatementThatDoesNotPrepare) {
    StatementCache cache;
    EXPECT_THROW((void)cache.acquire(nullptr, "SELECT 1"), std::runtime_error);
    EXPECT_THROW((PooledStatement{nullptr, "SELECT 1"}), std::runtime_error);
}

// The test seams that take the store's lock check for a moved-from store, as their neighbours do.
TEST(SqliteV3KeptStatementCache, TheSeamsThatTakeTheStoreLockAreNoOpsOnAMovedFromStore) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-statement-moved-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              hook_guard(db_path);
    auto                                               store = open_store_with_k(db_path, 2, false);
    SQLiteProgramTransitionStore                       moved(std::move(*store));
    EXPECT_NO_THROW(SqliteStoreShadowAccess::set_statement_cache_enabled(*store, false));
    EXPECT_NO_THROW(SqliteStoreShadowAccess::reconfigure_write_codec(*store, mv3::config_with_k(2)));
    EXPECT_EQ(SqliteStoreShadowAccess::statement_cache_stats(*store).idle, 0U);
}

// A cached PRAGMA data_version statement is evaluated when it is stepped, not when it was prepared: after another
// connection's commit the same statement answers a different value.
TEST(SqliteV3KeptStatementCache, ACachedDataVersionStatementIsEvaluatedAtStepTime) {
    CachedConnectionPair pair;
    const auto           version = [&] { return pair.scalar("PRAGMA data_version"); };
    const std::int64_t   before  = version();
    EXPECT_EQ(version(), before) << "no commit by another connection: the same value";
    CachedConnectionPair::run(pair.other, "INSERT INTO t VALUES (9, 9)");
    const std::int64_t after = version();
    EXPECT_NE(after, before);
    EXPECT_EQ(pair.cache.stats().prepares, 1U) << "one statement, stepped three times";
}

// An entry's size counts the capacity of its digest vector and of its heap strings: that is what the entry holds.
TEST(SqliteV3KeptBudgetCountsTheEntry, TheSizeOfAnEntryCountsTheCapacityOfWhatItHolds) {
    mv3::KeptStream tight;
    mv3::KeptStream roomy;
    const std::string digest(32, 'd');
    for (int i = 0; i < 9; ++i) {
        tight.frame_digests.push_back(rv3::FrameSegmentDigest{static_cast<std::uint64_t>(i + 1), digest});
    }
    tight.head_id = std::string(71, 'h');
    roomy         = tight;
    roomy.frame_digests.reserve(16);
    roomy.head_id.reserve(200);
    for (auto& entry : roomy.frame_digests) entry.digest.reserve(100);
    ASSERT_GE(roomy.frame_digests.capacity(), 16U);
    EXPECT_GT(roomy.byte_size(), tight.byte_size()) << "the room an entry holds is part of its size";
    std::size_t expected = sizeof(mv3::KeptStream) + roomy.frame_digests.capacity() * sizeof(rv3::FrameSegmentDigest);
    const std::size_t inline_capacity = std::string().capacity();
    const auto        heap_of         = [&](const std::string& text) -> std::size_t {
        return text.capacity() > inline_capacity ? text.capacity() + 1 : 0;
    };
    expected += heap_of(roomy.head_id);
    for (const auto& entry : roomy.frame_digests) expected += heap_of(entry.digest);
    EXPECT_EQ(roomy.byte_size(), expected);
}

// What the table reports is what its entries are worth when they are listed: the writes that grow the digest vector
// one element at a time do not leave capacity counted in the table that a listed copy does not show.
TEST(SqliteV3KeptBudgetCountsTheEntry, TheTableCountsTheSameSizeAsTheEntriesItListsAfterIncrementalWrites) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-entry-capacity-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              guard(db_path);
    const auto                                         store = open_store_with_k(db_path, 16, true);
    StatementChain                                     chain("run-entry-capacity");
    ASSERT_EQ(store->compare_publish_sync(kOwner, {}, 1, chain.first(false)), ProgramTransitionPublishResult::Published);
    for (int step = 0; step < 8; ++step) {
        auto pub = chain.next(false);
        ASSERT_EQ(store->compare_publish_sync(kOwner, chain.last.journal_record.id, 1, pub),
                  ProgramTransitionPublishResult::Published);
        chain.last = std::move(pub);
    }
    const auto  listed = SqliteStoreShadowAccess::kept_streams(*store);
    ASSERT_FALSE(listed.empty());
    std::size_t sum = 0;
    for (const auto& entry : listed) {
        EXPECT_EQ(entry.frame_digests.capacity(), entry.frame_digests.size());
        sum += entry.byte_size();
    }
    EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(*store).kept_bytes, sum);
}

// Admission and eviction at the boundary of an entry's size, on the write side and with several streams: a budget one
// byte short of an entry keeps nothing of it, and a budget of two entries keeps two and evicts the least recently used
// when a third arrives.
TEST(SqliteV3KeptBudgetCountsTheEntry, WritesAndSeveralStreamsAreAdmittedAndEvictedByTheSizeOfTheEntry) {
    // Write side. Every attempt runs on a file of its own with the same run, so the entries have the same size.
    const auto kept_after_a_write = [&](std::optional<std::int64_t> budget) {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-entry-boundary-w-");
        const std::string                                  db_path = dir.file("store.db");
        const ShadowHookGuard                              guard(db_path);
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path, [budget](rv3::Configuration& cfg) { cfg = config_with_budget(4, budget); });
        SQLiteProgramTransitionStore store(db_path, uncached_v3_options());
        StatementChain               chain("run-boundary-write");
        EXPECT_EQ(store.compare_publish_sync(kOwner, {}, 1, chain.first(false)), ProgramTransitionPublishResult::Published);
        auto pub = chain.next(false);
        EXPECT_EQ(store.compare_publish_sync(kOwner, chain.last.journal_record.id, 1, pub),
                  ProgramTransitionPublishResult::Published);
        return SqliteStoreShadowAccess::kept_streams(store);
    };
    const auto unlimited = kept_after_a_write(std::nullopt);
    ASSERT_EQ(unlimited.size(), 1U);
    // The write keeps the head content beside the frame when both fit, and the frame alone when only it fits.
    ASSERT_NE(unlimited.front().head_content, nullptr);
    const std::size_t content_bytes = unlimited.front().content_byte_size();
    const std::size_t entry_bytes   = unlimited.front().byte_size() - content_bytes;
    ASSERT_GT(entry_bytes, unlimited.front().frame->byte_size());
    EXPECT_TRUE(kept_after_a_write(static_cast<std::int64_t>(entry_bytes - 1U)).empty())
        << "one byte short of the entry: the frame fits, the entry does not";
    {
        const auto frame_only = kept_after_a_write(static_cast<std::int64_t>(entry_bytes));
        ASSERT_EQ(frame_only.size(), 1U);
        EXPECT_EQ(frame_only.front().head_content, nullptr) << "the entry fits, its content beside it does not";
    }
    {
        const auto with_content = kept_after_a_write(static_cast<std::int64_t>(entry_bytes + content_bytes));
        ASSERT_EQ(with_content.size(), 1U);
        EXPECT_NE(with_content.front().head_content, nullptr);
    }

    // Several streams, read cold on one file: the budget is a count of the entries' sizes, whichever streams they are.
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-entry-boundary-");
    const std::string                                  db_path = dir.file("store.db");
    const ShadowHookGuard                              guard(db_path);
    const auto                                         open_with_budget = [&](std::optional<std::int64_t> budget) {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path, [budget](rv3::Configuration& cfg) { cfg = config_with_budget(4, budget); });
        return std::make_unique<SQLiteProgramTransitionStore>(db_path, uncached_v3_options());
    };
    const std::vector<std::string> runs = {"run-boundary-a", "run-boundary-b", "run-boundary-c"};
    {
        const auto writer = open_with_budget(std::nullopt);
        for (const auto& run : runs) (void)publish_run_segments(*writer, run, 2);
    }
    // The three runs have the same shape, so their entries have the same size. The budget leaves, after two entries, room
    // for the frame of a third but not for its entry: the table must evict by the size of the entry.
    std::size_t entry_size = 0;
    std::size_t frame_size = 0;
    {
        const auto store = open_with_budget(std::nullopt);
        for (const auto& run : runs) ASSERT_TRUE(store->load_sync(kOwner, run).has_value());
        const auto listed = SqliteStoreShadowAccess::kept_streams(*store);
        ASSERT_EQ(listed.size(), 3U);
        entry_size = listed.front().byte_size();
        frame_size = listed.front().frame->byte_size();
        for (const auto& entry : listed) ASSERT_EQ(entry.byte_size(), entry_size);
        ASSERT_LT(frame_size, entry_size);
    }
    const std::size_t budget = 2U * entry_size + frame_size;
    const auto        store  = open_with_budget(static_cast<std::int64_t>(budget));
    for (const auto& run : runs) ASSERT_TRUE(store->load_sync(kOwner, run).has_value());
    const auto  kept  = SqliteStoreShadowAccess::kept_streams(*store);
    std::size_t total = 0;
    for (const auto& entry : kept) total += entry.byte_size();
    EXPECT_EQ(kept.size(), 2U) << "the third stream evicted the least recently used one";
    EXPECT_LE(total, budget);
    EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(*store).kept_bytes, total);
    EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(*store).evicted, 1U);
}

// A malformed `peers` column on a chain segment of the PRIMARY stream (segment 1 of a run and of a relation set, which the
// restart frame of the later segments starts at) is read by no tail walk: the walk reads the later segments as targets and
// segment 1 only as a link of their frame.
TEST(SqliteV3KeptOneAnswerPerCorruption, AMalformedPeersColumnOfAPrimaryChainSegmentIsReadByNoTailWalk) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-primary-chain-peers-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         open_store = [&] {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path.string(), [](rv3::Configuration& cfg) { cfg = mv3::config_with_k(4); });
        return std::make_unique<SQLiteProgramTransitionStore>(db_path.string(), uncached_v3_options());
    };
    const std::string run_id = "run-primary-chain-peers";
    const std::string parent = "run-primary-chain-parent";
    RunBudget         rel_budget = mv3::parent_budget();
    rel_budget.max_total_children = 16;
    auto              first = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(first);
    const auto second = build_step_publication(run_id, first, 2, true);
    const auto third  = build_step_publication(run_id, second, 3, true);
    {
        const auto writer = open_store();
        ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer->compare_publish_sync(kOwner, first.journal_record.id, 1, second),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer->compare_publish_sync(kOwner, second.journal_record.id, 1, third),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, mv3::first_pub(parent, rel_budget, 10)),
                  ProgramTransitionPublishResult::Published);
        for (const char* child : {"child-a", "child-b"}) {
            ASSERT_EQ(writer->insert_child_relation_sync(kOwner, parent, 1,
                                                         mv3::child_record(child, mv3::leaf_grant(), parent, 1,
                                                                           ProgramChildState::Publishing))
                          .status,
                      ProgramChildRelationStatus::Applied);
        }
        auto updated  = mv3::child_record("child-a", mv3::leaf_grant(), parent, 1, ProgramChildState::Publishing);
        updated.state = ProgramChildState::Dispatched;
        ASSERT_EQ(writer->update_child_relation_sync(kOwner, parent, 1, std::nullopt, updated).status,
                  ProgramChildRelationStatus::Applied);
    }
    std::size_t events_tail = 0;
    std::size_t effects_tail = 0;
    std::size_t children     = 0;
    {
        const auto store = open_store();
        events_tail      = store->load_events_sync(kOwner, run_id, 2).size();
        effects_tail     = store->load_effects_sync(kOwner, run_id, 0).size();
        children         = store->load_child_relations_sync(kOwner, parent, false).size();
        ASSERT_EQ(events_tail, 1U);
        ASSERT_EQ(children, 2U);
    }
    {
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db_path.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr),
                  SQLITE_OK);
        struct CloseGuard {
            sqlite3* db;
            ~CloseGuard() { sqlite3_close(db); }
        } close_guard{db};
        exec_sql_text(db, "UPDATE main.run_segment SET peers = X'80' WHERE sequence = 1 AND run_ordinal IN "
                          "(SELECT ordinal FROM main.run WHERE run_id = '" + run_id + "');");
        EXPECT_EQ(sqlite3_changes(db), 1);
        exec_sql_text(db, "UPDATE main.relation_segment SET peers = X'80' WHERE sequence = 1;");
        EXPECT_EQ(sqlite3_changes(db), 1);
    }
    const auto store = open_store();
    // After 2 the walk reads segments 3 and 2 as targets and segment 1 only as a link of their frame.
    EXPECT_NO_THROW(EXPECT_EQ(store->load_events_sync(kOwner, run_id, 2).size(), events_tail));
    EXPECT_NO_THROW(EXPECT_EQ(store->load_effects_sync(kOwner, run_id, 0).size(), effects_tail));
    EXPECT_NO_THROW(EXPECT_EQ(store->load_child_relations_sync(kOwner, parent, false).size(), children));
}

// ---- The verified head content of a run is kept beside its frame ----

struct ContentDelta {
    std::uint64_t checks        = 0;
    std::uint64_t kept          = 0;
    std::uint64_t cold          = 0;
    std::uint64_t hits          = 0;
    std::uint64_t decoded       = 0;
    std::uint64_t digest_kept   = 0;
    std::size_t   content_streams = 0;
};

ContentDelta content_delta(const mv3::ScopeStats& before, const mv3::ScopeStats& after) noexcept {
    return ContentDelta{after.checks - before.checks,
                        after.kept - before.kept,
                        after.cold - before.cold,
                        after.content_hits - before.content_hits,
                        after.content_decoded - before.content_decoded,
                        after.digest_kept - before.digest_kept,
                        after.content_streams};
}

// The statements of a head read that a kept content answers, by the read's structure: its read transaction (BEGIN and
// COMMIT), the one statement that routes the stream and reads its ref row, and the data version the call compares.
constexpr std::uint64_t kReadTransactionStatements = 2;
constexpr std::uint64_t kRoutingAndRefStatements   = 1;
constexpr std::uint64_t kDataVersionStatements     = 1;
constexpr std::uint64_t kContentHitStatements =
    kReadTransactionStatements + kRoutingAndRefStatements + kDataVersionStatements;

struct RawConnection {
    sqlite3* db = nullptr;
    explicit RawConnection(const fs::path& path) {
        EXPECT_EQ(sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                                                   SQLITE_OPEN_FULLMUTEX,
                                  nullptr),
                  SQLITE_OK);
        sqlite3_busy_timeout(db, 30000);
    }
    ~RawConnection() { sqlite3_close(db); }
    RawConnection(const RawConnection&)            = delete;
    RawConnection& operator=(const RawConnection&) = delete;
};

// What a call gave: its value, or the typed refusal it threw.
template <typename Fn>
std::string outcome_of(Fn&& fn) {
    try {
        return "value:" + fn();
    } catch (const mv3::StoredSegmentCorrupt& err) {
        return "corrupt:" + std::to_string(static_cast<int>(err.reason()));
    } catch (const rv3::RecordV3Error& err) {
        return "record:" + std::to_string(static_cast<int>(err.code()));
    } catch (const std::exception&) {
        return "error";
    }
}

std::string latest_id(const SQLiteProgramTransitionStore& store, const std::string& run_id) {
    const auto journal = store.latest_sync(kOwner, run_id);
    return journal ? journal->id : std::string("none");
}

void open_with_k(const std::string& path, std::uint64_t frame_k, std::optional<std::int64_t> budget = std::nullopt) {
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        path, [frame_k, budget](rv3::Configuration& cfg) { cfg = config_with_budget(frame_k, budget); });
}

std::int64_t single_integer(sqlite3* db, std::string_view sql) {
    sqlite3_stmt*     stmt = nullptr;
    const std::string text(sql);
    EXPECT_EQ(sqlite3_prepare_v2(db, text.c_str(), -1, &stmt, nullptr), SQLITE_OK) << sqlite3_errmsg(db);
    EXPECT_EQ(sqlite3_step(stmt), SQLITE_ROW) << sqlite3_errmsg(db) << " for " << text;
    const std::int64_t value = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return value;
}

// The data version a read compares belongs to the snapshot the read then reads, also when the data-version pragma is
// the first statement of the read transaction (as when the stream's route is known without a statement): the pragma
// opens the read transaction on `main` itself, so a commit by another connection after it is not seen by the reads that
// follow in the same transaction, and the pragma gives the same number again until the transaction ends. In WAL mode
// the other connection's commit goes through; in rollback-journal mode it is refused as busy while the snapshot is held.
TEST(SqliteV3HeadContent, TheDataVersionPragmaAsTheFirstStatementOfAReadTransactionTakesItsSnapshot) {
    for (const bool wal : {true, false}) {
        SCOPED_TRACE(wal ? "wal" : "rollback journal");
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-data-version-snapshot-");
        const fs::path                                     path = dir.path() / "probe.db";
        RawConnection                                      reader(path);
        RawConnection                                      writer(path);
        exec_sql_text(reader.db, wal ? "PRAGMA journal_mode = WAL;" : "PRAGMA journal_mode = DELETE;");
        exec_sql_text(reader.db, "CREATE TABLE main.probe(value INTEGER NOT NULL);");
        exec_sql_text(reader.db, "INSERT INTO main.probe(value) VALUES (1);");
        sqlite3_busy_timeout(writer.db, 0);
        // The reader has read the file once, so that its next data version reflects later commits of the writer.
        ASSERT_EQ(single_integer(reader.db, "SELECT COUNT(*) FROM main.probe;"), 1);

        exec_sql_text(reader.db, std::string(schema::kBeginDeferredSql));
        const std::int64_t version_at_start = single_integer(reader.db, schema::kPragmaDataVersionSql);
        char*              err              = nullptr;
        const int          rc = sqlite3_exec(writer.db, "INSERT INTO main.probe(value) VALUES (2);", nullptr, nullptr, &err);
        const std::string  message = err != nullptr ? err : "";
        sqlite3_free(err);
        if (wal) {
            EXPECT_EQ(rc, SQLITE_OK) << message;
        } else {
            EXPECT_EQ(rc, SQLITE_BUSY) << "the writer committed while the reader's pragma held no snapshot: " << message;
        }
        EXPECT_EQ(single_integer(reader.db, "SELECT COUNT(*) FROM main.probe;"), 1)
            << "the read after the pragma sees a commit made after it";
        EXPECT_EQ(single_integer(reader.db, schema::kPragmaDataVersionSql), version_at_start);
        exec_sql_text(reader.db, std::string(schema::kCommitSql));

        if (wal) {
            EXPECT_EQ(single_integer(reader.db, "SELECT COUNT(*) FROM main.probe;"), 2);
            EXPECT_NE(single_integer(reader.db, schema::kPragmaDataVersionSql), version_at_start);
        }
    }
}

TEST(SqliteV3HeadContent, SteadyHeadReadsAreAnsweredByTheKeptContentWithoutReadingASegment) {
    for (const std::uint64_t frame_k : {std::uint64_t{1}, std::uint64_t{2}}) {
        for (const bool with_lineage : {false, true}) {
            SCOPED_TRACE("frame_k=" + std::to_string(frame_k) + " with_lineage=" + (with_lineage ? "true" : "false"));
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-head-content-steady-");
            const std::string                                  path      = dir.file("store.db");
            const std::string                                  zero_path = dir.file("zero.db");
            const ShadowHookGuard                              guard(path);
            const ShadowHookGuard                              zero_guard(zero_path);
            open_with_k(path, frame_k);
            SQLiteProgramTransitionStore store(path, default_v3_options());
            // The reads go through a second instance on the same file: its first read after each write reads the head.
            open_with_k(path, frame_k);
            SQLiteProgramTransitionStore reader(path, default_v3_options());
            open_with_k(zero_path, frame_k, 0);
            SQLiteProgramTransitionStore zero(zero_path, default_v3_options());
            const std::array<SQLiteProgramTransitionStore*, 2> both{&store, &zero};

            const auto check_hit = [&](const std::string& label, auto&& read) {
                SCOPED_TRACE(label);
                const auto before = SqliteStoreShadowAccess::scope_stats(reader);
                SqliteStoreShadowAccess::reset_segment_fetch_stats(reader);
                SqliteStoreShadowAccess::reset_statement_count(reader);
                const std::string got = read(reader);
                const auto        d   = content_delta(before, SqliteStoreShadowAccess::scope_stats(reader));
                EXPECT_EQ(got, read(zero));
                EXPECT_EQ(d.hits, 1U);
                EXPECT_EQ(d.decoded, 0U);
                EXPECT_EQ(d.checks, 0U);
                EXPECT_EQ(d.cold, 0U);
                EXPECT_EQ(SqliteStoreShadowAccess::segment_fetch_stats(reader).segments, 0U);
                EXPECT_EQ(SqliteStoreShadowAccess::statement_count(reader), kContentHitStatements);
            };
            const auto check_head = [&](const std::string& label, const std::string& run_id, bool command_head,
                                        bool lease_head) {
                SCOPED_TRACE(label);
                {
                    const auto before = SqliteStoreShadowAccess::scope_stats(reader);
                    EXPECT_EQ(latest_id(reader, run_id), latest_id(zero, run_id));
                    const auto d = content_delta(before, SqliteStoreShadowAccess::scope_stats(reader));
                    EXPECT_EQ(d.decoded, 1U) << "the first head read after a write reads the head segment";
                    EXPECT_EQ(d.hits, 0U);
                    EXPECT_GE(d.content_streams, 1U);
                }
                check_hit("latest_sync", [&](const SQLiteProgramTransitionStore& s) { return latest_id(s, run_id); });
                check_hit("load_sync", [&](const SQLiteProgramTransitionStore& s) {
                    const auto run = s.load_sync(kOwner, run_id);
                    return run ? run->id() : std::string("none");
                });
                check_hit("load_run_publication_head_sync", [&](const SQLiteProgramTransitionStore& s) {
                    const auto head = s.load_run_publication_head_sync(kOwner, run_id);
                    return head ? head->run_record.id() + "/" + head->journal_record.id : std::string("none");
                });
                if (command_head) {
                    check_hit("load_command_publication_head_sync", [&](const SQLiteProgramTransitionStore& s) {
                        const auto head = s.load_command_publication_head_sync(kOwner, run_id);
                        if (!head || !head->latest_command) return std::string("none");
                        return head->journal_record.id + "/" + head->latest_command->serialize_canonical();
                    });
                }
                if (lease_head) {
                    check_hit("load_execution_lease_sync", [&](const SQLiteProgramTransitionStore& s) {
                        const auto lease = s.load_execution_lease_sync(kOwner, run_id);
                        return lease ? lease->serialize_canonical() : std::string("none");
                    });
                }
            };

            const std::string run_id = "run-head-content";
            auto              first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
            if (with_lineage) mv3::attach_initial_lineage(first);
            const auto second = build_step_publication(run_id, first, 2, with_lineage);
            const auto third  = build_step_publication(run_id, second, 3, with_lineage);
            for (SQLiteProgramTransitionStore* s : both) {
                ASSERT_EQ(s->compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
            }
            check_head("first", run_id, false, false);
            for (SQLiteProgramTransitionStore* s : both) {
                ASSERT_EQ(s->compare_publish_sync(kOwner, first.journal_record.id, 1, second),
                          ProgramTransitionPublishResult::Published);
            }
            check_head("second (commands)", run_id, true, false);
            for (SQLiteProgramTransitionStore* s : both) {
                ASSERT_EQ(s->compare_publish_sync(kOwner, second.journal_record.id, 1, third),
                          ProgramTransitionPublishResult::Published);
            }
            check_head("third", run_id, false, false);

            const std::string leased_id = "run-head-content-leased";
            const auto        leased    = mv3::first_pub(leased_id, mv3::solo_budget(), 10);
            const auto        lease     = mv3::lease_for(leased, mv3::digest('6'));
            for (SQLiteProgramTransitionStore* s : both) {
                ASSERT_EQ(s->compare_publish_execution_sync(kOwner, {}, 1, leased, std::nullopt, lease),
                          ProgramTransitionPublishResult::Published);
            }
            check_head("a head that took a lease", leased_id, false, true);
        }
    }
}

TEST(SqliteV3HeadContent, ACommitByAnotherConnectionStopsTheUseOfAKeptContent) {
    for (const auto mode : {SQLiteProgramTransitionStore::JournalMode::Wal,
                            SQLiteProgramTransitionStore::JournalMode::Rollback}) {
        SCOPED_TRACE(mode == SQLiteProgramTransitionStore::JournalMode::Wal ? "wal" : "rollback");
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-head-content-other-");
        const std::string                                  path          = dir.file("store.db");
        const std::string                                  snapshot_path = dir.file("snapshot.db");
        const ShadowHookGuard                              guard(path);
        auto options         = default_v3_options();
        options.journal_mode = mode;
        open_with_k(path, 2);
        SQLiteProgramTransitionStore a(path, options);
        open_with_k(path, 2);
        SQLiteProgramTransitionStore b(path, options);

        const std::string run_id = "run-content-a";
        const auto        first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        const auto        second = build_step_publication(run_id, first, 2, false);
        const auto        third  = build_step_publication(run_id, second, 3, false);
        // Every write goes through b: a only reads, so its first read after each write reads the head.
        ASSERT_EQ(b.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(b.compare_publish_sync(kOwner, first.journal_record.id, 1, second),
                  ProgramTransitionPublishResult::Published);

        const auto read_a = [&](const std::string& expected, std::uint64_t hits, const std::string& label) {
            SCOPED_TRACE(label);
            const auto before = SqliteStoreShadowAccess::scope_stats(a);
            EXPECT_EQ(latest_id(a, run_id), expected);
            const auto d = content_delta(before, SqliteStoreShadowAccess::scope_stats(a));
            EXPECT_EQ(d.hits, hits);
            EXPECT_EQ(d.decoded, 1U - hits);
        };
        read_a(second.journal_record.id, 0, "first read keeps the content");
        read_a(second.journal_record.id, 1, "the next read is answered by it");

        ASSERT_EQ(b.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("run-content-other", mv3::solo_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
        read_a(second.journal_record.id, 0, "after another connection wrote an unrelated run");
        read_a(second.journal_record.id, 1, "kept again under the new data version");

        {
            RawConnection live(path);
            RawConnection snapshot(snapshot_path);
            copy_sqlite_database(snapshot.db, live.db);
        }
        ASSERT_EQ(b.compare_publish_sync(kOwner, second.journal_record.id, 1, third),
                  ProgramTransitionPublishResult::Published);
        read_a(third.journal_record.id, 0, "after another connection moved the run");
        read_a(third.journal_record.id, 1, "kept again");

        {
            RawConnection live(path);
            RawConnection snapshot(snapshot_path);
            copy_sqlite_database(live.db, snapshot.db);
        }
        read_a(second.journal_record.id, 0, "after a restore of the older file through the backup interface");
    }
}

// Each case changes one field of the run's ref row through the store's own connection (which leaves the data version
// as it was): the kept content is not used, and the store answers what a store without kept state answers.
TEST(SqliteV3HeadContent, AContentIsNeverUsedUnderARefThatDiffersInAnyField) {
    struct FieldCase {
        std::string name;
        std::string sql;
    };
    const std::vector<FieldCase> cases{
        {"head_id", "UPDATE main.run_ref SET head_id = '" + mv3::digest('f') + "';"},
        {"fence", "UPDATE main.run_ref SET fence = fence + 1;"},
        {"lease columns", "UPDATE main.run_ref SET lease_id = '" + mv3::digest('6') + "', lease_segment_sequence = 1;"},
        {"latest command", "UPDATE main.run_ref SET latest_command_sequence = sequence;"},
        {"from_v2", "UPDATE main.run_ref SET from_v2 = 1;"},
    };
    for (const FieldCase& field : cases) {
        SCOPED_TRACE(field.name);
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-head-content-ref-");
        const std::string                                  path = dir.file("store.db");
        const ShadowHookGuard                              guard(path);
        open_with_k(path, 2);
        SQLiteProgramTransitionStore store(path, default_v3_options());
        const std::string            run_id = "run-content-ref";
        const auto                   first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        const auto                   second = build_step_publication(run_id, first, 2, false);
        const auto                   third  = build_step_publication(run_id, second, 3, false);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(kOwner, first.journal_record.id, 1, second),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(kOwner, second.journal_record.id, 1, third),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(latest_id(store, run_id), third.journal_record.id);
        {
            const auto before = SqliteStoreShadowAccess::scope_stats(store);
            ASSERT_EQ(latest_id(store, run_id), third.journal_record.id);
            ASSERT_EQ(content_delta(before, SqliteStoreShadowAccess::scope_stats(store)).hits, 1U);
        }
        exec_sql_text(SqliteStoreShadowAccess::database_handle(store), field.sql);
        ASSERT_EQ(sqlite3_changes(SqliteStoreShadowAccess::database_handle(store)), 1);

        const auto        before = SqliteStoreShadowAccess::scope_stats(store);
        const std::string kept   = outcome_of([&] { return latest_id(store, run_id); });
        EXPECT_EQ(content_delta(before, SqliteStoreShadowAccess::scope_stats(store)).hits, 0U);
        open_with_k(path, 2);
        const SQLiteProgramTransitionStore fresh(path, default_v3_options());
        EXPECT_EQ(kept, outcome_of([&] { return latest_id(fresh, run_id); }));
    }
}

// The kept content carries its own data version: a read that passes the kept frame by its digests after another
// connection wrote (which touches the entry with the new data version) does not make the content valid again.
TEST(SqliteV3HeadContent, AContentKeepsItsOwnDataVersionWhenItsFrameIsTouchedUnderANewOne) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-head-content-own-dv-");
    const std::string                                  path = dir.file("store.db");
    const ShadowHookGuard                              guard(path);
    open_with_k(path, 2);
    SQLiteProgramTransitionStore a(path, uncached_v3_options());
    open_with_k(path, 2);
    SQLiteProgramTransitionStore b(path, uncached_v3_options());

    const std::string run_id = "run-content-own-dv";
    auto              first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(first);
    ASSERT_EQ(a.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(latest_id(a, run_id), first.journal_record.id);
    {
        const auto before = SqliteStoreShadowAccess::scope_stats(a);
        ASSERT_EQ(latest_id(a, run_id), first.journal_record.id);
        ASSERT_EQ(content_delta(before, SqliteStoreShadowAccess::scope_stats(a)).hits, 1U);
    }
    ASSERT_EQ(b.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("run-content-unrelated", mv3::solo_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    {
        // The generation's initial publication is the run's head segment: its read passes the kept frame by digests.
        const auto before = SqliteStoreShadowAccess::scope_stats(a);
        const auto initial = a.load_generation_initial_publication_sync(kOwner, first.run_lineage->lineage_id(), 1);
        ASSERT_TRUE(initial.has_value());
        EXPECT_GE(content_delta(before, SqliteStoreShadowAccess::scope_stats(a)).digest_kept, 1U);
    }
    const auto before = SqliteStoreShadowAccess::scope_stats(a);
    EXPECT_EQ(latest_id(a, run_id), first.journal_record.id);
    const auto d = content_delta(before, SqliteStoreShadowAccess::scope_stats(a));
    EXPECT_EQ(d.hits, 0U);
    EXPECT_EQ(d.decoded, 1U);
}

// A read that throws after it built the head's content keeps nothing: the content waits in the read's keep batch for
// the call's last check.
TEST(SqliteV3HeadContent, AReadWhoseLaterCheckThrowsKeepsNoContent) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-head-content-late-throw-");
    const fs::path                                     path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(path.string());
    const std::string                                  run_id = "run-content-late-throw";
    const auto                                         first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    const auto                                         second = build_step_publication(run_id, first, 2, false);
    const auto                                         third  = build_step_publication(run_id, second, 3, false);
    {
        open_with_k(path.string(), 2);
        SQLiteProgramTransitionStore writer(path.string(), uncached_v3_options());
        ASSERT_EQ(writer.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, first.journal_record.id, 1, second),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, second.journal_record.id, 1, third),
                  ProgramTransitionPublishResult::Published);
    }
    {
        // Segment 2 holds the latest command; the head (segment 3) starts a frame of its own and does not need it.
        RawConnection     raw(path);
        const SqliteLayoutSource src(raw.db, 1);
        const auto        owner_ord = src.find_owner(kOwner);
        ASSERT_TRUE(owner_ord.has_value());
        const auto run_ord = src.find_run(*owner_ord, run_id);
        ASSERT_TRUE(run_ord.has_value());
        corrupt_segment_body(raw.db, "run_segment", "run_ordinal", *owner_ord, *run_ord, 2);
    }
    open_with_k(path.string(), 2);
    SQLiteProgramTransitionStore reader(path.string(), uncached_v3_options());
    EXPECT_ANY_THROW((void)reader.load_command_publication_head_sync(kOwner, run_id));
    EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(reader).content_streams, 0U);
    const auto before = SqliteStoreShadowAccess::scope_stats(reader);
    EXPECT_EQ(latest_id(reader, run_id), third.journal_record.id);
    const auto d = content_delta(before, SqliteStoreShadowAccess::scope_stats(reader));
    EXPECT_EQ(d.hits, 0U);
    EXPECT_EQ(d.decoded, 1U);
}

// A profile definition changed in place under a held id drops every kept entry with its content: the profile id and
// the frame position are not compared when a content is used, so this drop is what keeps a content from outliving them.
TEST(SqliteV3HeadContent, AProfileRowChangedInPlaceDropsEveryKeptContent) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-head-content-profile-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    open_with_k(db_path.string(), 4);
    SQLiteProgramTransitionStore store(db_path.string(), uncached_v3_options());
    (void)publish_run_segments(store, "run-three", 3);
    (void)publish_run_segments(store, "run-one", 1);
    for (const char* run : {"run-three", "run-one"}) {
        ASSERT_TRUE(store.load_sync(kOwner, run).has_value());
        ASSERT_TRUE(store.load_sync(kOwner, run).has_value());
    }
    ASSERT_EQ(SqliteStoreShadowAccess::scope_stats(store).content_streams, 2U);

    const auto profile = SqliteStoreShadowAccess::codec_profile_state(store).write_profile_id;
    ASSERT_TRUE(profile.has_value());
    const std::array<std::int64_t, 1> key{static_cast<std::int64_t>(*profile)};
    exec_on_own_connection(db_path, "UPDATE main.codec_profile SET restart_frame_k = 2 WHERE profile_id = ?1;", key);

    expect_record_v3_error("store.load_sync(run-three)", rv3::RecordV3ErrorCode::BadFramePosition,
                           [&] { (void)store.load_sync(kOwner, "run-three"); });
    EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(store).content_streams, 0U);
    const auto before = SqliteStoreShadowAccess::scope_stats(store);
    ASSERT_TRUE(store.load_sync(kOwner, "run-one").has_value());
    const auto d = content_delta(before, SqliteStoreShadowAccess::scope_stats(store));
    EXPECT_EQ(d.hits, 0U);
    EXPECT_EQ(d.decoded, 1U);
}

// The budget counts a content as its object, its declared measure (the canonical text lengths of the records it holds)
// and the room behind its ref's strings; a content that does not fit beside its frame is not kept.
TEST(SqliteV3HeadContent, TheBudgetCountsTheContentAndKeepsNoneThatDoesNotFit) {
    const std::string run_id = "run-content-budget";
    const auto        first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    const auto        second = build_step_publication(run_id, first, 2, false);
    const auto publish = [&](SQLiteProgramTransitionStore& store) {
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(kOwner, first.journal_record.id, 1, second),
                  ProgramTransitionPublishResult::Published);
    };

    std::size_t entry_bytes   = 0;
    std::size_t content_bytes = 0;
    {
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-head-content-budget-a-");
        const std::string                                  path = dir.file("store.db");
        const ShadowHookGuard                              guard(path);
        open_with_k(path, 2);
        SQLiteProgramTransitionStore store(path, uncached_v3_options());
        publish(store);
        ASSERT_EQ(latest_id(store, run_id), second.journal_record.id);
        const auto entries = SqliteStoreShadowAccess::kept_streams(store);
        ASSERT_EQ(entries.size(), 1U);
        const mv3::KeptStream& entry = entries.front();
        ASSERT_NE(entry.head_content, nullptr);
        ASSERT_TRUE(entry.content_ref.has_value());
        // The head publication's canonical text holds the records the content keeps; this head took no lease.
        const std::size_t text = second.serialize_canonical().size();
        EXPECT_EQ(entry.head_content->text_bytes, text);
        std::size_t expected = sizeof(mv3::RunHeadContent) + text + mv3::KeptStream::heap_bytes_of(entry.content_ref->head_id);
        if (entry.content_ref->lease_id) expected += mv3::KeptStream::heap_bytes_of(*entry.content_ref->lease_id);
        EXPECT_EQ(entry.content_byte_size(), expected);
        const auto stats = SqliteStoreShadowAccess::scope_stats(store);
        EXPECT_EQ(stats.kept_bytes, entry.byte_size());
        EXPECT_EQ(stats.content_bytes, entry.content_byte_size());
        EXPECT_EQ(stats.content_streams, 1U);
        entry_bytes   = entry.byte_size();
        content_bytes = entry.content_byte_size();
    }
    ASSERT_GT(content_bytes, 0U);
    for (const bool fits : {false, true}) {
        SCOPED_TRACE(fits ? "a budget that fits the frame and its content" : "a budget that fits the frame only");
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-head-content-budget-b-");
        const std::string                                  path = dir.file("store.db");
        const ShadowHookGuard                              guard(path);
        open_with_k(path, 2, static_cast<std::int64_t>(fits ? entry_bytes : entry_bytes - 1));
        SQLiteProgramTransitionStore store(path, uncached_v3_options());
        publish(store);
        ASSERT_EQ(latest_id(store, run_id), second.journal_record.id);
        const auto stats = SqliteStoreShadowAccess::scope_stats(store);
        EXPECT_EQ(stats.kept_streams, 1U);
        EXPECT_EQ(stats.content_streams, fits ? 1U : 0U);
        EXPECT_LE(stats.kept_bytes, fits ? entry_bytes : entry_bytes - 1);
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        EXPECT_EQ(latest_id(store, run_id), second.journal_record.id);
        EXPECT_EQ(content_delta(before, SqliteStoreShadowAccess::scope_stats(store)).hits, fits ? 1U : 0U);
    }
}

// The in-memory store's v3 layout is read only to check the decoder against the store's typed maps: its head reads
// read the head segment every time (no content answers them, and none is counted as one that could) and keep no content.
TEST(SqliteV3HeadContent, TheInMemoryLayoutKeepsNoContentAndDecodesEveryHeadRead) {
    mv3::Both  b(2);
    const auto first  = mv3::first_pub("run-memory-content", mv3::solo_budget(), 10);
    const auto second = build_step_publication("run-memory-content", first, 2, false);
    ASSERT_EQ(mv3::step_publish(b, "first", first), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(mv3::step_publish(b, "second", second), ProgramTransitionPublishResult::Published);
    const mv3::MemoryV3Reader reader(b.v3);
    for (int read = 0; read < 2; ++read) {
        const auto before = b.v3.codec().scope_stats();
        const auto latest = reader.latest(b.owner, "run-memory-content");
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->id, second.journal_record.id);
        const auto d = content_delta(before, b.v3.codec().scope_stats());
        EXPECT_GE(d.kept + d.cold, 1U) << "read " << read << ": the head's frame was looked up for its decode";
        EXPECT_EQ(d.hits, 0U);
        EXPECT_EQ(d.decoded, 0U);
        EXPECT_EQ(d.content_streams, 0U);
    }
}

// The validation reads inside a write use the kept head content as any head read does (a write only peeks): a child's
// spawn reads its parent's head (its run record and its journal record) and a child's end reads its own head, and
// neither decodes a head segment of a run; the bytes written equal a store without kept state.
TEST(SqliteV3HeadContent, TheReadsOfAWritesValidationAreAnsweredByTheKeptHeadContent) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-head-content-validation-");
    const std::string                                  path      = dir.file("store.db");
    const std::string                                  zero_path = dir.file("zero.db");
    const ShadowHookGuard                              guard(path);
    const ShadowHookGuard                              zero_guard(zero_path);
    open_with_k(path, 2);
    SQLiteProgramTransitionStore store(path, default_v3_options());
    open_with_k(zero_path, 2, 0);
    SQLiteProgramTransitionStore zero(zero_path, default_v3_options());

    const auto parent = mv3::first_pub("par-content", mv3::parent_budget(), 10);
    auto       spawn  = mv3::first_pub("child-content", mv3::child_grant(), 20, "par-content", 1);
    const auto row    = mv3::child_record("child-content", mv3::child_grant(), "par-content", 1, ProgramChildState::Dispatched);
    spawn.child_relations        = ProgramChildRelationPart{};
    spawn.child_relations->spawn = ProgramChildRelationSpawn{"par-content", 1, row};
    auto end        = mv3::terminal_pub(spawn, 40);
    auto completed  = row;
    completed.state = ProgramChildState::Completed;
    completed.terminal_result = end.run_record.terminal_result();
    end.child_relations       = ProgramChildRelationPart{};
    end.child_relations->completion = ProgramChildRelationCompletion{"par-content", 1, std::nullopt, completed};

    for (SQLiteProgramTransitionStore* s : {&store, &zero}) {
        ASSERT_EQ(s->compare_publish_sync(kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);
    }
    {
        SCOPED_TRACE("the child's spawn reads its parent's head");
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, spawn), ProgramTransitionPublishResult::Published);
        const auto d = content_delta(before, SqliteStoreShadowAccess::scope_stats(store));
        // V3Reads cross-seeds run_record and journal_record from one head_content lookup.
        EXPECT_EQ(d.hits, 1U);
        EXPECT_EQ(d.decoded, 0U);
        ASSERT_EQ(zero.compare_publish_sync(kOwner, {}, 1, spawn), ProgramTransitionPublishResult::Published);
    }
    {
        SCOPED_TRACE("the child's end reads its own head");
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        ASSERT_EQ(store.compare_publish_sync(kOwner, spawn.journal_record.id, 1, end),
                  ProgramTransitionPublishResult::Published);
        const auto d = content_delta(before, SqliteStoreShadowAccess::scope_stats(store));
        EXPECT_GE(d.hits, 1U);
        EXPECT_EQ(d.decoded, 0U);
        ASSERT_EQ(zero.compare_publish_sync(kOwner, spawn.journal_record.id, 1, end),
                  ProgramTransitionPublishResult::Published);
    }
    EXPECT_EQ(test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(store)),
              test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(zero)));
}

// Two holders, two budgets: the run record cache (its capacity; 0 holds nothing) and the kept table (the kept budget),
// which also holds a run's head records. With a kept budget and the run record cache at 0, two head reads return equal
// records that share their storage with the kept content, counted in the kept table's bytes and under its budget; with
// both at 0, each read returns a record of its own.
TEST(SqliteV3HeadContent, TwoHeadReadsShareTheKeptRunRecordAndNoneWithoutAKeptBudget) {
    const std::int64_t budget = rv3::schema_data().configuration.kept_scopes_budget_bytes;
    ASSERT_GT(budget, 0);
    for (const bool keeps : {true, false}) {
        SCOPED_TRACE(keeps ? "a kept budget, no run record cache" : "neither");
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-head-content-shared-record-");
        const std::string                                  path = dir.file("store.db");
        const ShadowHookGuard                              guard(path);
        open_with_k(path, 2, keeps ? budget : 0);
        SQLiteProgramTransitionStore store(path, uncached_v3_options());
        const std::string            run_id = "run-content-shared-record";
        const auto                   first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);

        const auto one = store.load_sync(kOwner, run_id);
        const auto two = store.load_sync(kOwner, run_id);
        ASSERT_TRUE(one.has_value());
        ASSERT_TRUE(two.has_value());
        EXPECT_EQ(one->id(), first.run_record.id());
        EXPECT_EQ(one->serialize_canonical(), two->serialize_canonical());
        const auto stats   = SqliteStoreShadowAccess::scope_stats(store);
        const auto entries = SqliteStoreShadowAccess::kept_streams(store);
        if (!keeps) {
            EXPECT_NE(&one->id(), &two->id());
            EXPECT_EQ(stats.kept_streams, 0U);
            EXPECT_EQ(stats.content_streams, 0U);
            continue;
        }
        EXPECT_EQ(&one->id(), &two->id());
        ASSERT_EQ(entries.size(), 1U);
        ASSERT_NE(entries.front().head_content, nullptr);
        EXPECT_EQ(&entries.front().head_content->run_record.id(), &one->id());
        EXPECT_EQ(entries.front().head_content->text_bytes, first.serialize_canonical().size());
        EXPECT_EQ(stats.content_bytes, entries.front().content_byte_size());
        EXPECT_EQ(stats.kept_bytes, entries.front().byte_size());
        EXPECT_LE(stats.kept_bytes, static_cast<std::size_t>(budget));
    }
}

// An exact retry of the head's publication is compared with the head's publication bytes, which a kept content does not
// hold: the store reads the head in full and answers as a store without kept state does.
TEST(SqliteV3HeadContent, AnExactRetryOfTheHeadIsAnsweredAsWithoutKeptState) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-head-content-retry-");
    const std::string                                  path      = dir.file("store.db");
    const std::string                                  zero_path = dir.file("zero.db");
    const ShadowHookGuard                              guard(path);
    const ShadowHookGuard                              zero_guard(zero_path);
    open_with_k(path, 2);
    SQLiteProgramTransitionStore store(path, default_v3_options());
    open_with_k(zero_path, 2, 0);
    SQLiteProgramTransitionStore zero(zero_path, default_v3_options());
    const std::string run_id = "run-content-retry";
    const auto        first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    const auto        second = build_step_publication(run_id, first, 2, false);
    for (SQLiteProgramTransitionStore* s : {&store, &zero}) {
        ASSERT_EQ(s->compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(s->compare_publish_sync(kOwner, first.journal_record.id, 1, second),
                  ProgramTransitionPublishResult::Published);
    }
    ASSERT_EQ(latest_id(store, run_id), second.journal_record.id);
    ASSERT_EQ(latest_id(store, run_id), second.journal_record.id);
    ASSERT_EQ(SqliteStoreShadowAccess::scope_stats(store).content_streams, 1U);
    const auto retried = store.compare_publish_sync(kOwner, first.journal_record.id, 1, second);
    EXPECT_EQ(retried, zero.compare_publish_sync(kOwner, first.journal_record.id, 1, second));
    EXPECT_EQ(retried, ProgramTransitionPublishResult::AlreadyPresent);
}

// A run of increments through one store: the write reads the head it validates against from the content the previous
// write kept at its commit, never from the head segment; the bytes written equal a store without kept state.
TEST(SqliteV3HeadContent, IncrementsThroughOneStoreNeverReadTheirOwnHeadSegment) {
    for (const std::uint64_t frame_k : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{8}}) {
        for (const bool with_lineage : {false, true}) {
            SCOPED_TRACE("frame_k=" + std::to_string(frame_k) + " with_lineage=" + (with_lineage ? "true" : "false"));
            const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-head-content-increments-");
            const std::string                                  path      = dir.file("store.db");
            const std::string                                  zero_path = dir.file("zero.db");
            const ShadowHookGuard                              guard(path);
            const ShadowHookGuard                              zero_guard(zero_path);
            open_with_k(path, frame_k);
            SQLiteProgramTransitionStore store(path, default_v3_options());
            open_with_k(zero_path, frame_k, 0);
            SQLiteProgramTransitionStore zero(zero_path, default_v3_options());

            const std::string run_id = "run-content-increments";
            auto              last   = mv3::first_pub(run_id, mv3::solo_budget(), 10);
            if (with_lineage) mv3::attach_initial_lineage(last);
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, last), ProgramTransitionPublishResult::Published);
            ASSERT_EQ(zero.compare_publish_sync(kOwner, {}, 1, last), ProgramTransitionPublishResult::Published);
            const std::uint64_t data_version_stmts = measure_data_version_statements(path);
            for (std::uint64_t seq = 2; seq <= 3 * frame_k + 2; ++seq) {
                SCOPED_TRACE("sequence " + std::to_string(seq));
                auto next = build_step_publication(run_id, last, seq, with_lineage);
                if (seq % 3 == 0) next.commands = {mv3::await_for(seq / 3 + 1)};
                // The statements: the count derived from the write's plan and lock plan, as for a write before head
                // contents (reading the head from the content moves the head row's fetch to the plan, no more).
                const auto     before   = SqliteStoreShadowAccess::scope_stats(store);
                std::uint64_t  expected = 0;
                ScopeDelta     frames;
                SqliteStoreShadowAccess::SegmentFetchStats fetch;
                const std::uint64_t statements = measure_publish_with_plan_budget(
                    store, path, data_version_stmts, last.journal_record.id, 1, next, expected, frames, fetch);
                EXPECT_EQ(statements, expected);
                const auto d = content_delta(before, SqliteStoreShadowAccess::scope_stats(store));
                EXPECT_EQ(d.hits, 1U) << "the write's head is the content its predecessor kept";
                EXPECT_EQ(d.decoded, 0U);
                ASSERT_EQ(zero.compare_publish_sync(kOwner, last.journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                last = std::move(next);
            }
            EXPECT_EQ(test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(store)),
                      test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(zero)));
            const auto before = SqliteStoreShadowAccess::scope_stats(store);
            EXPECT_EQ(latest_id(store, run_id), latest_id(zero, run_id));
            EXPECT_EQ(content_delta(before, SqliteStoreShadowAccess::scope_stats(store)).hits, 1U)
                << "the first read after the last write is answered by the content the write kept";
        }
    }
}

// The content a write keeps carries the data version the write read before its plan. A write whose transaction was let
// go between its plan and its commit (another connection committed meanwhile) keeps a content that the next read does
// not use; a commit that could not keep anything leaves the next read to read the new head.
TEST(SqliteV3HeadContent, AWriteThatKeptNothingOrKeptUnderAnOlderDataVersionIsReadFromItsBytes) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-head-content-barrier-");
    const std::string                                  path = dir.file("store.db");
    const ShadowHookGuard                              guard(path);
    open_with_k(path, 2);
    SQLiteProgramTransitionStore store(path, default_v3_options());
    open_with_k(path, 2);
    SQLiteProgramTransitionStore other(path, default_v3_options());

    const std::string run_id = "run-content-barrier";
    const auto        first  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    const auto        second = build_step_publication(run_id, first, 2, false);
    SqliteStoreShadowAccess::arm_next_kept_map_bad_alloc(store);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
    EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(store).content_streams, 0U) << "the commit could not keep";
    {
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        EXPECT_EQ(latest_id(store, run_id), first.journal_record.id);
        const auto d = content_delta(before, SqliteStoreShadowAccess::scope_stats(store));
        EXPECT_EQ(d.hits, 0U);
        EXPECT_EQ(d.decoded, 1U);
    }

    SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(store, [&] {
        ASSERT_EQ(other.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("run-content-meanwhile", mv3::solo_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
    });
    ASSERT_EQ(store.compare_publish_sync(kOwner, first.journal_record.id, 1, second),
              ProgramTransitionPublishResult::Published);
    const auto before = SqliteStoreShadowAccess::scope_stats(store);
    EXPECT_EQ(latest_id(store, run_id), second.journal_record.id);
    const auto d = content_delta(before, SqliteStoreShadowAccess::scope_stats(store));
    EXPECT_EQ(d.hits, 0U);
    EXPECT_EQ(d.decoded, 1U);
}

// Every publication of the differential scripts through the store with kept frames, in both encoder settings: the
// content its write keeps equals the one a cold read of the stored bytes builds, keys the stored ref row, and answers the
// next head read; a publication that ends its run or whose record carries what its bytes do not keeps none.
TEST(SqliteV3HeadContent, TheContentAWriteKeepsEqualsWhatAColdReadOfItsBytesBuilds) {
    for (const bool vouched : {true, false}) {
        SCOPED_TRACE(vouched ? "vouched encoder input" : "canonical text encoder input");
        const bool saved = mv3::MemoryV3Codec::default_vouched_planning_for_testing();
        mv3::MemoryV3Codec::set_default_vouched_planning_for_testing(vouched);
        run_differential_scripts(false, false, true);
        mv3::MemoryV3Codec::set_default_vouched_planning_for_testing(saved);
    }
}

// A content that does not fit the kept budget beside its frame is kept neither by the write that would seed it nor by
// the read that builds it: the frame is kept without it, and the next head reads read the head segment and agree with a
// store that keeps nothing. The budget is derived from what a store with room for both keeps.
TEST(SqliteV3HeadContent, AContentTooLargeForTheBudgetLeavesTheFrameKeptWithoutIt) {
    constexpr std::uint64_t frame_k = 2;
    const std::string       run_id  = "run-head-content-too-large";
    const auto              first   = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    const auto              second  = build_step_publication(run_id, first, 2, false);

    const auto content_entry = [](const SQLiteProgramTransitionStore& s) -> std::optional<mv3::KeptStream> {
        for (const mv3::KeptStream& entry : SqliteStoreShadowAccess::kept_streams(s)) {
            if (entry.head_content != nullptr) return entry;
        }
        return std::nullopt;
    };
    const auto entry_like = [](const SQLiteProgramTransitionStore& s,
                               const mv3::KeptStream& like) -> std::optional<mv3::KeptStream> {
        for (const mv3::KeptStream& entry : SqliteStoreShadowAccess::kept_streams(s)) {
            if (entry.stream == like.stream && entry.head_sequence == like.head_sequence && entry.head_id == like.head_id) {
                return entry;
            }
        }
        return std::nullopt;
    };
    // Room for the frame and for less than the content beside it.
    const auto budget_short_of_its_content = [](const mv3::KeptStream& with_content) {
        const std::size_t content = with_content.content_byte_size();
        const std::size_t bare    = with_content.byte_size() - content;
        EXPECT_GE(content, 2U);
        return static_cast<std::int64_t>(bare + content / 2);
    };

    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-head-content-too-large-");
    const std::string                                  measure_path = dir.file("measure.db");
    const std::string                                  path         = dir.file("store.db");
    const std::string                                  zero_path    = dir.file("zero.db");
    const ShadowHookGuard                              measure_guard(measure_path);
    const ShadowHookGuard                              guard(path);
    const ShadowHookGuard                              zero_guard(zero_path);

    open_with_k(measure_path, frame_k);
    SQLiteProgramTransitionStore measure_writer(measure_path, default_v3_options());
    ASSERT_EQ(measure_writer.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(measure_writer.compare_publish_sync(kOwner, first.journal_record.id, 1, second),
              ProgramTransitionPublishResult::Published);
    const auto seeded = content_entry(measure_writer);
    ASSERT_TRUE(seeded.has_value()) << "the write seeds the content when it fits";
    open_with_k(measure_path, frame_k);
    SQLiteProgramTransitionStore measure_reader(measure_path, default_v3_options());
    (void)latest_id(measure_reader, run_id);
    const auto built = content_entry(measure_reader);
    ASSERT_TRUE(built.has_value()) << "the read keeps the content it builds when it fits";

    open_with_k(path, frame_k, budget_short_of_its_content(*seeded));
    SQLiteProgramTransitionStore writer(path, default_v3_options());
    open_with_k(zero_path, frame_k, 0);
    SQLiteProgramTransitionStore zero(zero_path, default_v3_options());
    for (SQLiteProgramTransitionStore* s : {&writer, &zero}) {
        ASSERT_EQ(s->compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(s->compare_publish_sync(kOwner, first.journal_record.id, 1, second),
                  ProgramTransitionPublishResult::Published);
    }

    const auto expect_kept_without_content = [&](const SQLiteProgramTransitionStore& s, const mv3::KeptStream& like) {
        const auto held = entry_like(s, like);
        ASSERT_TRUE(held.has_value()) << "the frame of the head is kept";
        EXPECT_NE(held->frame, nullptr);
        EXPECT_EQ(held->head_content, nullptr);
        EXPECT_FALSE(held->content_ref.has_value());
        EXPECT_FALSE(held->content_data_version.has_value());
    };
    const auto expect_head_reads_as_without_kept_state = [&](const SQLiteProgramTransitionStore& s) {
        for (int round = 0; round < 2; ++round) {
            SCOPED_TRACE("read round " + std::to_string(round));
            const auto before = SqliteStoreShadowAccess::scope_stats(s);
            EXPECT_EQ(latest_id(s, run_id), latest_id(zero, run_id));
            const auto run      = s.load_sync(kOwner, run_id);
            const auto zero_run = zero.load_sync(kOwner, run_id);
            ASSERT_TRUE(run.has_value());
            ASSERT_TRUE(zero_run.has_value());
            EXPECT_EQ(run->serialize_canonical(), zero_run->serialize_canonical());
            const auto head      = s.load_run_publication_head_sync(kOwner, run_id);
            const auto zero_head = zero.load_run_publication_head_sync(kOwner, run_id);
            ASSERT_TRUE(head.has_value());
            ASSERT_TRUE(zero_head.has_value());
            EXPECT_EQ(head->run_record.serialize_canonical(), zero_head->run_record.serialize_canonical());
            EXPECT_EQ(head->journal_record.serialize_canonical(), zero_head->journal_record.serialize_canonical());
            const auto d = content_delta(before, SqliteStoreShadowAccess::scope_stats(s));
            EXPECT_EQ(d.hits, 0U);
            EXPECT_EQ(d.content_streams, 0U);
        }
    };
    {
        SCOPED_TRACE("the content the write would seed");
        expect_kept_without_content(writer, *seeded);
        expect_head_reads_as_without_kept_state(writer);
        expect_kept_without_content(writer, *seeded);
    }
    {
        SCOPED_TRACE("the content a read builds");
        open_with_k(path, frame_k, budget_short_of_its_content(*built));
        SQLiteProgramTransitionStore reader(path, default_v3_options());
        expect_head_reads_as_without_kept_state(reader);
        expect_kept_without_content(reader, *built);
    }
}

// ---- The kept head record of a parent's relation stream ----

struct RelationDelta {
    std::uint64_t hits        = 0;
    std::uint64_t decoded     = 0;
    std::uint64_t digest_kept = 0;
};

RelationDelta relation_delta(const mv3::ScopeStats& before, const mv3::ScopeStats& after) noexcept {
    return RelationDelta{after.relation_content_hits - before.relation_content_hits,
                         after.relation_content_decoded - before.relation_content_decoded,
                         after.digest_kept - before.digest_kept};
}

// A parent and a wave of children (leaves: they hold no budget for children of their own), each spawned under the parent
// and then ended, one after the other.
struct ChildWave {
    std::string                               parent_id;
    ProgramTransitionPublication              parent;
    std::vector<ProgramTransitionPublication> spawns;
    std::vector<ProgramTransitionPublication> ends;
};

ChildWave child_wave(const std::string& parent_id, std::size_t children) {
    ChildWave wave{parent_id, mv3::first_pub(parent_id, mv3::parent_budget(), 10), {}, {}};
    for (std::size_t i = 0; i < children; ++i) {
        const std::string  child_id = parent_id + "-child-" + std::to_string(i);
        const std::int64_t time     = 20 + 10 * static_cast<std::int64_t>(i);
        auto               spawn    = mv3::first_pub(child_id, mv3::leaf_grant(), time, parent_id, 1);
        const auto row = mv3::child_record(child_id, mv3::leaf_grant(), parent_id, 1, ProgramChildState::Dispatched);
        spawn.child_relations        = ProgramChildRelationPart{};
        spawn.child_relations->spawn = ProgramChildRelationSpawn{parent_id, 1, row};
        auto end                     = mv3::terminal_pub(spawn, time + 5);
        auto completed               = row;
        completed.state              = ProgramChildState::Completed;
        completed.terminal_result    = end.run_record.terminal_result();
        end.child_relations          = ProgramChildRelationPart{};
        end.child_relations->completion = ProgramChildRelationCompletion{parent_id, 1, std::nullopt, completed};
        wave.spawns.push_back(std::move(spawn));
        wave.ends.push_back(std::move(end));
    }
    return wave;
}

std::string relation_head_of(const SQLiteProgramTransitionStore& store, const std::string& parent_id) {
    const auto head = store.load_child_relation_head_sync(kOwner, parent_id);
    return head ? head->serialize_canonical() : std::string("none");
}

// The kept entry of the relation stream of `parent_id`, by the parent's run ordinal in the store's file.
std::optional<mv3::KeptStream> relation_entry_of(const SQLiteProgramTransitionStore& store, const std::string& path,
                                                 const std::string& parent_id) {
    RawConnection            raw{fs::path(path)};
    const SqliteLayoutSource layout(raw.db, 1);
    const auto               owner = layout.find_owner(kOwner);
    if (!owner) return std::nullopt;
    const auto parent = layout.find_run(*owner, parent_id);
    if (!parent) return std::nullopt;
    for (const mv3::KeptStream& entry : SqliteStoreShadowAccess::kept_streams(store)) {
        if (entry.stream.kind == rv3::StreamKind::Relation && entry.stream.subject == *parent) return entry;
    }
    return std::nullopt;
}

// Each child's spawn and end reads the parent's relation head (the spawn's and the end's validation and the head the
// write moves). From the first spawn on, the head the last write kept answers every such read of the same store: none
// reads the head segment, and the stored bytes equal those of a store that keeps nothing.
TEST(SqliteV3RelationHeadContent, AWaveOfSpawnsAndEndsReadsTheParentsRelationHeadFromTheKeptContent) {
    for (const std::uint64_t frame_k : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{8}}) {
        SCOPED_TRACE("frame_k=" + std::to_string(frame_k));
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-relation-content-wave-");
        const std::string                                  path      = dir.file("store.db");
        const std::string                                  zero_path = dir.file("zero.db");
        const ShadowHookGuard                              guard(path);
        const ShadowHookGuard                              zero_guard(zero_path);
        open_with_k(path, frame_k);
        SQLiteProgramTransitionStore store(path, default_v3_options());
        open_with_k(zero_path, frame_k, 0);
        SQLiteProgramTransitionStore zero(zero_path, default_v3_options());
        const ChildWave              wave = child_wave("par-wave", 4);
        for (SQLiteProgramTransitionStore* s : {&store, &zero}) {
            ASSERT_EQ(s->compare_publish_sync(kOwner, {}, 1, wave.parent), ProgramTransitionPublishResult::Published);
        }
        RelationDelta total;
        for (std::size_t i = 0; i < wave.spawns.size(); ++i) {
            SCOPED_TRACE("child " + std::to_string(i));
            {
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, wave.spawns[i]),
                          ProgramTransitionPublishResult::Published);
                const auto d = relation_delta(before, SqliteStoreShadowAccess::scope_stats(store));
                EXPECT_EQ(d.decoded, 0U) << "spawn";
                if (i > 0) {
                    EXPECT_GE(d.hits, 1U) << "spawn";
                }
                total.hits += d.hits;
                total.decoded += d.decoded;
                ASSERT_EQ(zero.compare_publish_sync(kOwner, {}, 1, wave.spawns[i]),
                          ProgramTransitionPublishResult::Published);
            }
            {
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                ASSERT_EQ(store.compare_publish_sync(kOwner, wave.spawns[i].journal_record.id, 1, wave.ends[i]),
                          ProgramTransitionPublishResult::Published);
                const auto d = relation_delta(before, SqliteStoreShadowAccess::scope_stats(store));
                EXPECT_EQ(d.decoded, 0U) << "end";
                EXPECT_GE(d.hits, 1U) << "end";
                total.hits += d.hits;
                total.decoded += d.decoded;
                ASSERT_EQ(zero.compare_publish_sync(kOwner, wave.spawns[i].journal_record.id, 1, wave.ends[i]),
                          ProgramTransitionPublishResult::Published);
            }
        }
        EXPECT_EQ(total.decoded, 0U);
        EXPECT_GE(total.hits, 2 * wave.spawns.size() - 1);
        std::cout << "[relation head content] frame_k=" << frame_k << " wave of " << wave.spawns.size()
                  << " children: relation hits " << total.hits << ", decoded " << total.decoded << "\n";

        const auto entry = relation_entry_of(store, path, wave.parent_id);
        ASSERT_TRUE(entry.has_value());
        ASSERT_NE(entry->relation_content, nullptr);
        EXPECT_GE(entry->content_byte_size(),
                  sizeof(mv3::RelationHeadContent) + entry->relation_content->head.serialize_canonical().size());
        std::size_t counted = 0;
        for (const mv3::KeptStream& kept : SqliteStoreShadowAccess::kept_streams(store)) counted += kept.content_byte_size();
        EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(store).content_bytes, counted);
        EXPECT_EQ(relation_head_of(store, wave.parent_id), relation_head_of(zero, wave.parent_id));
        EXPECT_EQ(test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(store)),
                  test_reads_helper::describe_sqlite_v3_layout(SqliteStoreShadowAccess::database_handle(zero)));
    }
}

// The runtime's loads of a parent's relation head are answered by the kept content: on the instance that wrote the head
// from the first load on, and on another instance from its second load on, with the statements of a hit, no segment
// fetched, and the head a store that keeps nothing reads.
TEST(SqliteV3RelationHeadContent, SteadyRelationHeadLoadsAreAnsweredByTheKeptContentWithoutReadingASegment) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-relation-content-steady-");
    const std::string                                  path      = dir.file("store.db");
    const std::string                                  zero_path = dir.file("zero.db");
    const ShadowHookGuard                              guard(path);
    const ShadowHookGuard                              zero_guard(zero_path);
    open_with_k(path, 2);
    SQLiteProgramTransitionStore store(path, default_v3_options());
    open_with_k(zero_path, 2, 0);
    SQLiteProgramTransitionStore zero(zero_path, default_v3_options());
    const ChildWave              wave = child_wave("par-steady", 2);

    const auto expect_hit = [&](const SQLiteProgramTransitionStore& s, const std::string& label) {
        SCOPED_TRACE(label);
        const auto before = SqliteStoreShadowAccess::scope_stats(s);
        SqliteStoreShadowAccess::reset_segment_fetch_stats(s);
        SqliteStoreShadowAccess::reset_statement_count(s);
        const std::string got = relation_head_of(s, wave.parent_id);
        const auto        d   = relation_delta(before, SqliteStoreShadowAccess::scope_stats(s));
        EXPECT_EQ(SqliteStoreShadowAccess::statement_count(s), kContentHitStatements);
        EXPECT_EQ(SqliteStoreShadowAccess::segment_fetch_stats(s).segments, 0U);
        EXPECT_EQ(got, relation_head_of(zero, wave.parent_id));
        EXPECT_EQ(d.hits, 1U);
        EXPECT_EQ(d.decoded, 0U);
    };
    const auto expect_decode = [&](const SQLiteProgramTransitionStore& s, const std::string& label) {
        SCOPED_TRACE(label);
        const auto        before = SqliteStoreShadowAccess::scope_stats(s);
        const std::string got    = relation_head_of(s, wave.parent_id);
        const auto        d      = relation_delta(before, SqliteStoreShadowAccess::scope_stats(s));
        EXPECT_EQ(got, relation_head_of(zero, wave.parent_id));
        EXPECT_EQ(d.hits, 0U);
        EXPECT_EQ(d.decoded, 1U);
    };

    for (SQLiteProgramTransitionStore* s : {&store, &zero}) {
        ASSERT_EQ(s->compare_publish_sync(kOwner, {}, 1, wave.parent), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(s->compare_publish_sync(kOwner, {}, 1, wave.spawns[0]), ProgramTransitionPublishResult::Published);
    }
    expect_hit(store, "the writer after the spawn");
    expect_hit(store, "the writer again");
    for (SQLiteProgramTransitionStore* s : {&store, &zero}) {
        ASSERT_EQ(s->compare_publish_sync(kOwner, wave.spawns[0].journal_record.id, 1, wave.ends[0]),
                  ProgramTransitionPublishResult::Published);
    }
    expect_hit(store, "the writer after the end");
    open_with_k(path, 2);
    SQLiteProgramTransitionStore reader(path, default_v3_options());
    expect_decode(reader, "another instance's first load");
    expect_hit(reader, "another instance's second load");
    expect_hit(reader, "another instance's third load");
}

// A kept relation head is used only while no other connection committed to the file. Another instance's commit to
// the same parent (which moves the ref) or to an unrelated run makes the next load read the head segment again, equal
// to what a store that keeps nothing reads, and the load after it is answered by the content again. A read that passes
// the relation stream's kept frame by its digests after such a commit does not make the content valid again: the
// content carries its own data version.
TEST(SqliteV3RelationHeadContent, ACommitByAnotherConnectionStopsTheUseOfAKeptRelationHead) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-relation-content-other-");
    const std::string                                  path      = dir.file("store.db");
    const std::string                                  zero_path = dir.file("zero.db");
    const ShadowHookGuard                              guard(path);
    const ShadowHookGuard                              zero_guard(zero_path);
    open_with_k(path, 2);
    SQLiteProgramTransitionStore a(path, default_v3_options());
    open_with_k(path, 2);
    SQLiteProgramTransitionStore b(path, default_v3_options());
    open_with_k(zero_path, 2, 0);
    SQLiteProgramTransitionStore zero(zero_path, default_v3_options());
    const ChildWave              wave = child_wave("par-other", 2);
    const auto both = [&](auto&& write) {
        write(b);
        write(zero);
    };
    const auto load = [&](const std::string& label, std::uint64_t hits, std::uint64_t decoded) {
        SCOPED_TRACE(label);
        const auto before = SqliteStoreShadowAccess::scope_stats(a);
        EXPECT_EQ(relation_head_of(a, wave.parent_id), relation_head_of(zero, wave.parent_id));
        const auto d = relation_delta(before, SqliteStoreShadowAccess::scope_stats(a));
        EXPECT_EQ(d.hits, hits);
        EXPECT_EQ(d.decoded, decoded);
    };
    both([&](SQLiteProgramTransitionStore& s) {
        ASSERT_EQ(s.compare_publish_sync(kOwner, {}, 1, wave.parent), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(s.compare_publish_sync(kOwner, {}, 1, wave.spawns[0]), ProgramTransitionPublishResult::Published);
    });
    load("first load", 0, 1);
    load("second load", 1, 0);

    both([&](SQLiteProgramTransitionStore& s) {
        ASSERT_EQ(s.compare_publish_sync(kOwner, wave.spawns[0].journal_record.id, 1, wave.ends[0]),
                  ProgramTransitionPublishResult::Published);
    });
    load("after another instance moved the head", 0, 1);
    load("the load after it", 1, 0);

    both([&](SQLiteProgramTransitionStore& s) {
        ASSERT_EQ(s.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("run-unrelated-one", mv3::solo_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
    });
    load("after another instance wrote an unrelated run", 0, 1);
    load("the load after that", 1, 0);

    both([&](SQLiteProgramTransitionStore& s) {
        ASSERT_EQ(s.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("run-unrelated-two", mv3::solo_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
    });
    {
        // The child's row is in the head segment: reading the rows passes the relation stream's kept frame by digests.
        const auto before = SqliteStoreShadowAccess::scope_stats(a);
        EXPECT_EQ(a.load_child_relations_sync(kOwner, wave.parent_id, false).size(), 1U);
        EXPECT_GE(relation_delta(before, SqliteStoreShadowAccess::scope_stats(a)).digest_kept, 1U);
    }
    load("after the frame was passed by digests under the new data version", 0, 1);
    load("and the load after it", 1, 0);
}

// A relation head content is never used under a relation ref that differs from the one it was kept under in any
// field (changed here through the store's own connection, which leaves the data version as it was).
TEST(SqliteV3RelationHeadContent, ARelationHeadContentIsNeverUsedUnderARefThatDiffersInAnyField) {
    struct FieldCase {
        std::string name;
        std::string sql;
    };
    const std::vector<FieldCase> cases{
        {"head_id", "UPDATE main.relation_ref SET head_id = '" + mv3::digest('f') + "';"},
        {"from_v2", "UPDATE main.relation_ref SET from_v2 = 1;"},
        {"sequence", "UPDATE main.relation_ref SET sequence = sequence - 1;"},
    };
    for (const FieldCase& field : cases) {
        SCOPED_TRACE(field.name);
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-relation-content-ref-");
        const std::string                                  path = dir.file("store.db");
        const ShadowHookGuard                              guard(path);
        open_with_k(path, 2);
        SQLiteProgramTransitionStore store(path, default_v3_options());
        const ChildWave              wave = child_wave("par-ref", 1);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, wave.parent), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, wave.spawns[0]), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(kOwner, wave.spawns[0].journal_record.id, 1, wave.ends[0]),
                  ProgramTransitionPublishResult::Published);
        {
            const auto before = SqliteStoreShadowAccess::scope_stats(store);
            ASSERT_NE(relation_head_of(store, wave.parent_id), "none");
            ASSERT_EQ(relation_delta(before, SqliteStoreShadowAccess::scope_stats(store)).hits, 1U);
        }
        exec_sql_text(SqliteStoreShadowAccess::database_handle(store), field.sql);
        ASSERT_EQ(sqlite3_changes(SqliteStoreShadowAccess::database_handle(store)), 1);

        const auto        before = SqliteStoreShadowAccess::scope_stats(store);
        const std::string kept   = outcome_of([&] { return relation_head_of(store, wave.parent_id); });
        EXPECT_EQ(relation_delta(before, SqliteStoreShadowAccess::scope_stats(store)).hits, 0U);
        open_with_k(path, 2);
        const SQLiteProgramTransitionStore fresh(path, default_v3_options());
        EXPECT_EQ(kept, outcome_of([&] { return relation_head_of(fresh, wave.parent_id); }));
    }
}

// The head record a write keeps for each relation stream it moves (the parent's on a child's spawn and end and on a
// standalone relation write, and a run's own set that its end closes) equals what a cold read of the stored bytes
// builds, under the same ref, measured alike; the next load of that head is answered by it.
TEST(SqliteV3RelationHeadContent, TheRelationHeadAWriteKeepsEqualsWhatAColdReadOfItsBytesBuilds) {
    for (const bool vouched : {true, false}) {
        SCOPED_TRACE(vouched ? "vouched encoder input" : "canonical text encoder input");
        const bool saved = mv3::MemoryV3Codec::default_vouched_planning_for_testing();
        mv3::MemoryV3Codec::set_default_vouched_planning_for_testing(vouched);
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-relation-content-seeded-");
        const std::string                                  path = dir.file("store.db");
        const ShadowHookGuard                              guard(path);
        open_with_k(path, 2);
        SQLiteProgramTransitionStore store(path, default_v3_options());
        const ChildWave              wave = child_wave("par-seeded", 2);

        // Every relation entry the writer holds with a content against a cold read of the same head by a new instance.
        const auto expect_seeded_is_cold = [&](const std::string& label, const std::vector<std::string>& parents) {
            SCOPED_TRACE(label);
            open_with_k(path, 2);
            const SQLiteProgramTransitionStore fresh(path, default_v3_options());
            for (const std::string& parent_id : parents) {
                SCOPED_TRACE(parent_id);
                const auto seeded = relation_entry_of(store, path, parent_id);
                ASSERT_TRUE(seeded.has_value());
                ASSERT_NE(seeded->relation_content, nullptr);
                ASSERT_TRUE(seeded->relation_content_ref.has_value());
                EXPECT_TRUE(seeded->content_data_version.has_value());
                ASSERT_NE(relation_head_of(fresh, parent_id), "none");
                const auto cold = relation_entry_of(fresh, path, parent_id);
                ASSERT_TRUE(cold.has_value());
                ASSERT_NE(cold->relation_content, nullptr);
                const mv3::RelationHeadContent& a = *seeded->relation_content;
                const mv3::RelationHeadContent& b = *cold->relation_content;
                EXPECT_EQ(a.head.id(), b.head.id());
                EXPECT_EQ(a.head.serialize_canonical(), b.head.serialize_canonical());
                EXPECT_EQ(a.text_bytes, b.text_bytes);
                EXPECT_EQ(seeded->relation_content_ref, cold->relation_content_ref);
                const auto before = SqliteStoreShadowAccess::scope_stats(store);
                EXPECT_EQ(relation_head_of(store, parent_id), relation_head_of(fresh, parent_id));
                EXPECT_EQ(relation_delta(before, SqliteStoreShadowAccess::scope_stats(store)).hits, 1U);
            }
        };
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, wave.parent), ProgramTransitionPublishResult::Published);
        for (std::size_t i = 0; i < wave.spawns.size(); ++i) {
            ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, wave.spawns[i]),
                      ProgramTransitionPublishResult::Published);
            expect_seeded_is_cold("spawn " + std::to_string(i), {wave.parent_id});
            ASSERT_EQ(store.compare_publish_sync(kOwner, wave.spawns[i].journal_record.id, 1, wave.ends[i]),
                      ProgramTransitionPublishResult::Published);
            expect_seeded_is_cold("end " + std::to_string(i), {wave.parent_id});
        }
        // The parent's end closes its own set (a run without a relation head has none to close).
        const auto parent_end = mv3::terminal_pub(wave.parent, 100);
        ASSERT_EQ(store.compare_publish_sync(kOwner, wave.parent.journal_record.id, 1, parent_end),
                  ProgramTransitionPublishResult::Published);
        expect_seeded_is_cold("the parent's end", {wave.parent_id});

        const std::string other_parent = "par-seeded-standalone";
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub(other_parent, mv3::parent_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
        const auto standalone = mv3::child_record("rel-standalone", mv3::leaf_grant(), other_parent, 1,
                                                  ProgramChildState::Publishing);
        ASSERT_EQ(store.insert_child_relation_sync(kOwner, other_parent, 1, standalone).status,
                  ProgramChildRelationStatus::Applied);
        expect_seeded_is_cold("standalone insert", {other_parent});
        auto dispatched  = standalone;
        dispatched.state = ProgramChildState::Dispatched;
        ASSERT_EQ(store.update_child_relation_sync(kOwner, other_parent, 1, std::nullopt, dispatched).status,
                  ProgramChildRelationStatus::Applied);
        expect_seeded_is_cold("standalone update", {other_parent});
        mv3::MemoryV3Codec::set_default_vouched_planning_for_testing(saved);
    }
}

// The relation ref row of `parent_id` as the store's file holds it.
std::optional<mv3::RelationRef> stored_relation_ref(const std::string& path, const std::string& parent_id) {
    RawConnection            raw{fs::path(path)};
    const SqliteLayoutSource layout(raw.db, 1);
    const auto               owner = layout.find_owner(kOwner);
    if (!owner) return std::nullopt;
    const auto parent = layout.find_run(*owner, parent_id);
    if (!parent) return std::nullopt;
    return layout.relation_ref(mv3::RelationSubject{*parent});
}

// One publication that moves two relation streams: a run with a parent and a child of its own, at its end, moves its
// parent's set and closes its own. Each stream keeps the head the write encodes under the ref the write moved that
// stream to: equal to what a cold read by another instance builds, and used by the next load of each.
TEST(SqliteV3RelationHeadContent, AnEndThatMovesTwoRelationStreamsKeepsEachHeadUnderItsOwnRef) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-relation-content-two-sets-");
    const std::string                                  path = dir.file("store.db");
    const ShadowHookGuard                              guard(path);
    open_with_k(path, 2);
    SQLiteProgramTransitionStore store(path, default_v3_options());

    const std::string root_id = "root-two-sets";
    const std::string mid_id  = "mid-two-sets";
    const std::string leaf_id = "leaf-two-sets";
    const auto        root    = mv3::first_pub(root_id, mv3::parent_budget(), 10);
    auto              mid     = mv3::first_pub(mid_id, mv3::child_grant(), 20, root_id, 1);
    const auto mid_row = mv3::child_record(mid_id, mv3::child_grant(), root_id, 1, ProgramChildState::Dispatched);
    mid.child_relations        = ProgramChildRelationPart{};
    mid.child_relations->spawn = ProgramChildRelationSpawn{root_id, 1, mid_row};
    // The leaf is a grandchild of the root: depth 2.
    auto       leaf     = mv3::first_pub(leaf_id, mv3::leaf_grant(), 30, mid_id, 2);
    const auto leaf_row = mv3::child_record(leaf_id, mv3::leaf_grant(), mid_id, 2, ProgramChildState::Dispatched);
    leaf.child_relations        = ProgramChildRelationPart{};
    leaf.child_relations->spawn = ProgramChildRelationSpawn{mid_id, 1, leaf_row};
    auto leaf_end                   = mv3::terminal_pub(leaf, 40);
    auto leaf_done                  = leaf_row;
    leaf_done.state                 = ProgramChildState::Completed;
    leaf_done.terminal_result       = leaf_end.run_record.terminal_result();
    leaf_end.child_relations        = ProgramChildRelationPart{};
    leaf_end.child_relations->completion = ProgramChildRelationCompletion{mid_id, 1, std::nullopt, leaf_done};
    auto mid_end                    = mv3::terminal_pub(mid, 50);
    auto mid_done                   = mid_row;
    mid_done.state                  = ProgramChildState::Completed;
    mid_done.terminal_result        = mid_end.run_record.terminal_result();
    mid_end.child_relations         = ProgramChildRelationPart{};
    mid_end.child_relations->completion = ProgramChildRelationCompletion{root_id, 1, std::nullopt, mid_done};

    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, root), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, mid), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, leaf), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(kOwner, leaf.journal_record.id, 1, leaf_end),
              ProgramTransitionPublishResult::Published);
    const auto root_ref_before = stored_relation_ref(path, root_id);
    const auto mid_ref_before  = stored_relation_ref(path, mid_id);
    ASSERT_TRUE(root_ref_before.has_value());
    ASSERT_TRUE(mid_ref_before.has_value());
    ASSERT_EQ(store.compare_publish_sync(kOwner, mid.journal_record.id, 1, mid_end),
              ProgramTransitionPublishResult::Published);

    open_with_k(path, 2);
    const SQLiteProgramTransitionStore fresh(path, default_v3_options());
    for (const std::string& parent_id : {root_id, mid_id}) {
        SCOPED_TRACE(parent_id);
        const auto moved_to = stored_relation_ref(path, parent_id);
        ASSERT_TRUE(moved_to.has_value());
        EXPECT_NE(moved_to, parent_id == root_id ? root_ref_before : mid_ref_before) << "the end moved this stream";
        const auto seeded = relation_entry_of(store, path, parent_id);
        ASSERT_TRUE(seeded.has_value());
        ASSERT_NE(seeded->relation_content, nullptr);
        EXPECT_EQ(seeded->relation_content_ref, moved_to);
        ASSERT_NE(relation_head_of(fresh, parent_id), "none");
        const auto cold = relation_entry_of(fresh, path, parent_id);
        ASSERT_TRUE(cold.has_value());
        ASSERT_NE(cold->relation_content, nullptr);
        EXPECT_EQ(seeded->relation_content->head.id(), cold->relation_content->head.id());
        EXPECT_EQ(seeded->relation_content->head.serialize_canonical(), cold->relation_content->head.serialize_canonical());
        EXPECT_EQ(seeded->relation_content->text_bytes, cold->relation_content->text_bytes);
        EXPECT_EQ(seeded->relation_content_ref, cold->relation_content_ref);
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        EXPECT_EQ(relation_head_of(store, parent_id), relation_head_of(fresh, parent_id));
        const auto d = relation_delta(before, SqliteStoreShadowAccess::scope_stats(store));
        EXPECT_EQ(d.hits, 1U);
        EXPECT_EQ(d.decoded, 0U);
    }
    const auto closed = store.load_child_relation_head_sync(kOwner, mid_id);
    ASSERT_TRUE(closed.has_value());
    EXPECT_TRUE(closed->closed());
}

// A relation head a write would keep that does not fit the kept budget beside its frame is not kept: the frame is, the
// table's totals count what it holds, and the next load reads the head segment, keeps nothing more and agrees with a
// store that keeps nothing. The budget is derived from what a store with room for both keeps.
TEST(SqliteV3RelationHeadContent, ARelationHeadTooLargeForTheBudgetLeavesTheFrameKeptWithoutIt) {
    const std::string parent_id = "par-too-large";
    const auto        parent    = mv3::first_pub(parent_id, mv3::parent_budget(), 10);
    const auto        row = mv3::child_record("rel-too-large", mv3::leaf_grant(), parent_id, 1, ProgramChildState::Publishing);
    const auto        publish = [&](SQLiteProgramTransitionStore& s) {
        ASSERT_EQ(s.compare_publish_sync(kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(s.insert_child_relation_sync(kOwner, parent_id, 1, row).status, ProgramChildRelationStatus::Applied);
    };
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-relation-content-too-large-");
    const std::string                                  measure_path = dir.file("measure.db");
    const std::string                                  path         = dir.file("store.db");
    const std::string                                  zero_path    = dir.file("zero.db");
    const ShadowHookGuard                              measure_guard(measure_path);
    const ShadowHookGuard                              guard(path);
    const ShadowHookGuard                              zero_guard(zero_path);

    open_with_k(measure_path, 2);
    SQLiteProgramTransitionStore measure(measure_path, default_v3_options());
    publish(measure);
    const auto with_content = relation_entry_of(measure, measure_path, parent_id);
    ASSERT_TRUE(with_content.has_value());
    ASSERT_NE(with_content->relation_content, nullptr);
    const std::size_t content = with_content->content_byte_size();
    const std::size_t bare    = with_content->byte_size() - content;
    ASSERT_GE(content, 2U);

    open_with_k(path, 2, static_cast<std::int64_t>(bare + content / 2));
    SQLiteProgramTransitionStore store(path, default_v3_options());
    open_with_k(zero_path, 2, 0);
    SQLiteProgramTransitionStore zero(zero_path, default_v3_options());
    publish(store);
    publish(zero);

    const auto expect_frame_without_content = [&](const std::string& label) {
        SCOPED_TRACE(label);
        const auto held = relation_entry_of(store, path, parent_id);
        ASSERT_TRUE(held.has_value()) << "the frame of the head is kept";
        EXPECT_NE(held->frame, nullptr);
        EXPECT_EQ(held->relation_content, nullptr);
        EXPECT_FALSE(held->relation_content_ref.has_value());
        EXPECT_FALSE(held->content_data_version.has_value());
        const auto  stats   = SqliteStoreShadowAccess::scope_stats(store);
        std::size_t bytes   = 0;
        std::size_t content_bytes = 0;
        std::size_t streams = 0;
        for (const mv3::KeptStream& entry : SqliteStoreShadowAccess::kept_streams(store)) {
            bytes += entry.byte_size();
            content_bytes += entry.content_byte_size();
            if (entry.has_content()) ++streams;
        }
        EXPECT_EQ(stats.kept_bytes, bytes);
        EXPECT_EQ(stats.content_bytes, content_bytes);
        EXPECT_EQ(stats.content_streams, streams);
        EXPECT_LE(stats.kept_bytes, bare + content / 2);
    };
    expect_frame_without_content("after the write");
    const auto before = SqliteStoreShadowAccess::scope_stats(store);
    EXPECT_EQ(relation_head_of(store, parent_id), relation_head_of(zero, parent_id));
    const auto d = relation_delta(before, SqliteStoreShadowAccess::scope_stats(store));
    EXPECT_EQ(d.hits, 0U);
    EXPECT_EQ(d.decoded, 1U);
    expect_frame_without_content("after the next load");
}

// A load answered by a kept relation head makes its entry the most recently used, as a load that reads the head does:
// the entry is then the last one the budget evicts.
TEST(SqliteV3RelationHeadContent, ARelationHeadHitMakesItsEntryTheMostRecentlyUsed) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-relation-content-recency-");
    const std::string                                  path = dir.file("store.db");
    const ShadowHookGuard                              guard(path);
    open_with_k(path, 2);
    SQLiteProgramTransitionStore store(path, default_v3_options());
    for (const std::string parent_id : {"par-recency-a", "par-recency-b"}) {
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub(parent_id, mv3::parent_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store
                      .insert_child_relation_sync(kOwner, parent_id, 1,
                                                  mv3::child_record(parent_id + "-row", mv3::leaf_grant(), parent_id, 1,
                                                                    ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
    }
    const auto a = relation_entry_of(store, path, "par-recency-a");
    const auto b = relation_entry_of(store, path, "par-recency-b");
    ASSERT_TRUE(a.has_value());
    ASSERT_TRUE(b.has_value());
    const auto most_recent_is = [&](const mv3::KeptStream& want) {
        const auto entries = SqliteStoreShadowAccess::kept_streams(store);
        return !entries.empty() && entries.front().stream.kind == want.stream.kind &&
               entries.front().stream.subject == want.stream.subject;
    };
    ASSERT_TRUE(most_recent_is(*b)) << "the last write's entry is the most recent";
    const auto before = SqliteStoreShadowAccess::scope_stats(store);
    ASSERT_NE(relation_head_of(store, "par-recency-a"), "none");
    ASSERT_EQ(relation_delta(before, SqliteStoreShadowAccess::scope_stats(store)).hits, 1U);
    EXPECT_TRUE(most_recent_is(*a));
}

// The size of a kept entry with and without the members of a relation head content, from this build: the entry's
// members are laid out in their declared order, so a struct of the same members has the same size (checked against the
// entry itself), and the struct without the two relation members is the entry as it was before them. Prints what the
// default budget holds in entries of a frame-only stream either way.
TEST(SqliteV3RelationHeadContent, TheKeptEntryWithAndWithoutTheRelationContentMembers) {
    struct WithRelationMembers {
        decltype(mv3::KeptStream::layout_serial)        layout_serial;
        decltype(mv3::KeptStream::stream)               stream;
        decltype(mv3::KeptStream::head_sequence)        head_sequence;
        decltype(mv3::KeptStream::head_id)              head_id;
        decltype(mv3::KeptStream::profile_id)           profile_id;
        decltype(mv3::KeptStream::index_in_frame)       index_in_frame;
        decltype(mv3::KeptStream::data_version)         data_version;
        decltype(mv3::KeptStream::frame_digests)        frame_digests;
        decltype(mv3::KeptStream::frame)                frame;
        decltype(mv3::KeptStream::head_content)         head_content;
        decltype(mv3::KeptStream::content_ref)          content_ref;
        decltype(mv3::KeptStream::content_data_version) content_data_version;
        decltype(mv3::KeptStream::relation_content)     relation_content;
        decltype(mv3::KeptStream::relation_content_ref) relation_content_ref;
    };
    struct WithoutRelationMembers {
        decltype(mv3::KeptStream::layout_serial)        layout_serial;
        decltype(mv3::KeptStream::stream)               stream;
        decltype(mv3::KeptStream::head_sequence)        head_sequence;
        decltype(mv3::KeptStream::head_id)              head_id;
        decltype(mv3::KeptStream::profile_id)           profile_id;
        decltype(mv3::KeptStream::index_in_frame)       index_in_frame;
        decltype(mv3::KeptStream::data_version)         data_version;
        decltype(mv3::KeptStream::frame_digests)        frame_digests;
        decltype(mv3::KeptStream::frame)                frame;
        decltype(mv3::KeptStream::head_content)         head_content;
        decltype(mv3::KeptStream::content_ref)          content_ref;
        decltype(mv3::KeptStream::content_data_version) content_data_version;
    };
    ASSERT_EQ(sizeof(WithRelationMembers), sizeof(mv3::KeptStream));
    const std::size_t grown = sizeof(WithRelationMembers) - sizeof(WithoutRelationMembers);

    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-relation-content-entry-size-");
    const std::string                                  path = dir.file("store.db");
    const ShadowHookGuard                              guard(path);
    open_with_k(path, 2);
    SQLiteProgramTransitionStore store(path, default_v3_options());
    const std::string            parent_id = "par-entry-size";
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub(parent_id, mv3::parent_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store
                  .insert_child_relation_sync(kOwner, parent_id, 1,
                                              mv3::child_record("rel-entry-size", mv3::leaf_grant(), parent_id, 1,
                                                                ProgramChildState::Publishing))
                  .status,
              ProgramChildRelationStatus::Applied);
    const std::int64_t budget = rv3::schema_data().configuration.kept_scopes_budget_bytes;
    ASSERT_GT(budget, 0);
    std::cout << "[kept entry size] sizeof(KeptStream) " << sizeof(mv3::KeptStream) << " (without the relation members "
              << sizeof(WithoutRelationMembers) << ", +" << grown << "); default budget " << budget << " bytes\n";
    for (const mv3::KeptStream& entry : SqliteStoreShadowAccess::kept_streams(store)) {
        const std::size_t frame_only = entry.byte_size() - entry.content_byte_size();
        ASSERT_GT(frame_only, grown);
        std::cout << "[kept entry size] " << (entry.stream.kind == rv3::StreamKind::Run ? "run" : "relation")
                  << " stream after its first segment, frame only: " << frame_only << " bytes now, "
                  << frame_only - grown << " before; the default budget holds "
                  << static_cast<std::size_t>(budget) / frame_only << " such entries now, "
                  << static_cast<std::size_t>(budget) / (frame_only - grown) << " before\n";
    }
}

// ---- What a write does to the run record cache ----

// What a store answers for a run, through each read that can be answered from the run record cache.
std::string run_answers(const SQLiteProgramTransitionStore& s, const std::string& run_id) {
    const auto run  = s.load_sync(kOwner, run_id);
    const auto head = s.load_run_publication_head_sync(kOwner, run_id);
    return (run ? run->serialize_canonical() : std::string("none")) + "|" + latest_id(s, run_id) + "|" +
           (head ? head->run_record.serialize_canonical() + "/" + head->journal_record.id : std::string("none"));
}

// The runs every scenario of this section starts from: a run with a lineage at its second publication, a parent with
// one dispatched child relation, and runs that only warm the cache.
struct WriteScopeRuns {
    ProgramTransitionPublication lin_s1;
    ProgramTransitionPublication lin_s2;
    ProgramTransitionPublication par_s1;
    ProgramChildRecord           rel_c1;
    ProgramChildRecord           rel_c1_dispatched;

    WriteScopeRuns()
        : lin_s1(mv3::first_pub("run-lin", mv3::solo_budget(), 10)),
          lin_s2(lin_s1),
          par_s1(mv3::first_pub("par-rel", mv3::parent_budget(), 10)),
          rel_c1(mv3::child_record("rel-child-1", mv3::leaf_grant(), "par-rel", 1, ProgramChildState::Publishing)),
          rel_c1_dispatched(rel_c1) {
        mv3::attach_initial_lineage(lin_s1);
        lin_s2 = mv3::with_run_data(mv3::next_pub(lin_s1, 20), [](ProgramRunRecordData& d) { d.event_sequence = 2; });
        lin_s2.events   = {mv3::make_event("run-lin", 2, ProgramEventKind::Started,
                                           ProgramStartedEvent{mv3::solo_budget()}, 20)};
        lin_s2.commands = {mv3::command_for("run-lin", 1)};
        mv3::attach_same_generation_lineage(lin_s2, *lin_s1.run_lineage);
        rel_c1_dispatched.state = ProgramChildState::Dispatched;
    }

    ProgramTransitionPublication candidate() const {
        auto candidate = mv3::interrupted_effect_pub(lin_s2, 30);
        mv3::attach_same_generation_lineage(candidate, *lin_s2.run_lineage);
        return candidate;
    }

    void publish(SQLiteProgramTransitionStore& s, const std::vector<std::string>& warm) const {
        ASSERT_EQ(s.compare_publish_sync(kOwner, {}, 1, lin_s1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(s.compare_publish_sync(kOwner, lin_s1.journal_record.id, 1, lin_s2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(s.compare_publish_sync(kOwner, {}, 1, par_s1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(s.insert_child_relation_sync(kOwner, "par-rel", 1, rel_c1).status, ProgramChildRelationStatus::Applied);
        ASSERT_EQ(s.update_child_relation_sync(kOwner, "par-rel", 1, std::nullopt, rel_c1_dispatched).status,
                  ProgramChildRelationStatus::Applied);
        for (const std::string& id : warm) {
            ASSERT_EQ(s.compare_publish_sync(kOwner, {}, 1, mv3::first_pub(id, mv3::solo_budget(), 10)),
                      ProgramTransitionPublishResult::Published);
        }
    }
};

std::vector<std::string> warm_run_ids(std::size_t count) {
    std::vector<std::string> ids;
    for (std::size_t i = 0; i < count; ++i) ids.push_back("warm-" + std::to_string(i));
    return ids;
}

// The run record cache entries a write copies to be able to leave the cache as it was are those the write itself reads
// or puts: as many for a cache that holds a few runs as for one that holds many, for each kind of write.
TEST(SqliteV3RunRecordWriteScope, AWriteCopiesAsManyCacheEntriesWhateverTheCacheHolds) {
    constexpr std::size_t kFewRuns  = 2;
    constexpr std::size_t kManyRuns = 48;
    const auto copied_per_write = [](std::int64_t write_format, std::size_t warm_count) {
        std::vector<std::pair<std::string, std::uint64_t>> copied;
        const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-write-scope-copies-");
        const std::string                                  path = dir.file("store.db");
        const ShadowHookGuard                              guard(path);
        SQLiteProgramTransitionStore::Options              opts;
        opts.write_format              = write_format;
        opts.run_record_cache_capacity = warm_count + 16;
        SQLiteProgramTransitionStore store(path, opts);
        const WriteScopeRuns         runs;
        const auto                   warm = warm_run_ids(warm_count);
        runs.publish(store, warm);
        for (const std::string& id : warm) EXPECT_TRUE(store.load_sync(kOwner, id).has_value());
        EXPECT_TRUE(store.load_sync(kOwner, "run-lin").has_value());
        EXPECT_TRUE(store.load_sync(kOwner, "par-rel").has_value());
        EXPECT_GE(SqliteStoreShadowAccess::cached_run_records(store).size(), warm_count + 2) << "the cache is warm";

        const auto measure = [&](const std::string& label, auto&& write) {
            const std::uint64_t before = SqliteStoreShadowAccess::run_record_cache_entries_copied_by_writes(store);
            write();
            copied.emplace_back(label,
                                SqliteStoreShadowAccess::run_record_cache_entries_copied_by_writes(store) - before);
        };
        const auto candidate = runs.candidate();
        measure("publish", [&] {
            EXPECT_EQ(store.compare_publish_sync(kOwner, runs.lin_s2.journal_record.id, 1, candidate),
                      ProgramTransitionPublishResult::Published);
        });
        measure("refused publish", [&] {
            // Another successor of the head the publish replaced: refused by the head the store holds.
            auto rival = mv3::next_pub(runs.lin_s2, 35);
            mv3::attach_same_generation_lineage(rival, *runs.lin_s2.run_lineage);
            EXPECT_NE(store.compare_publish_sync(kOwner, runs.lin_s2.journal_record.id, 1, rival),
                      ProgramTransitionPublishResult::Published);
        });
        measure("child relation insert", [&] {
            EXPECT_EQ(store
                          .insert_child_relation_sync(kOwner, "par-rel", 1,
                                                      mv3::child_record("rel-child-2", mv3::leaf_grant(), "par-rel", 1,
                                                                        ProgramChildState::Publishing))
                          .status,
                      ProgramChildRelationStatus::Applied);
        });
        measure("takeover", [&] {
            EXPECT_EQ(store.compare_publish_takeover_sync(kOwner, "run-lin", candidate.journal_record.id, 1),
                      ProgramTransitionPublishResult::Published);
        });
        return copied;
    };
    for (const std::int64_t write_format : {std::int64_t{2}, std::int64_t{3}}) {
        SCOPED_TRACE("write_format=" + std::to_string(write_format));
        const auto few  = copied_per_write(write_format, kFewRuns);
        const auto many = copied_per_write(write_format, kManyRuns);
        EXPECT_EQ(few, many);
        for (const auto& [label, count] : many) {
            EXPECT_LT(count, kManyRuns) << label;
            std::cout << "[run record write scope] write_format=" << write_format << " " << label << ": " << count
                      << " entries copied with " << kManyRuns << " warm runs\n";
        }
    }
}

// A write that does not commit leaves the run record cache as it was, its order included; every write leaves the store
// answering as one without a cache does; and the writes that commit next leave both stores alike. A refusal rolls its
// transaction back in the record layout 3 (and leaves the cache as it was); in the record layout 2, and for a refused
// child relation write in either layout, the refusal commits its read transaction, and what its reads did to the cache is
// kept as for any write that commits.
TEST(SqliteV3RunRecordWriteScope, AWriteThatDoesNotCommitLeavesTheCacheAsItWasAndAnswersAsWithoutACache) {
    for (const std::int64_t write_format : {std::int64_t{2}, std::int64_t{3}}) {
        SCOPED_TRACE("write_format=" + std::to_string(write_format));
        const bool                                         layout_3 = write_format == 3;
        const neograph::graph::test_support::UniqueTempDir victim_dir("neograph-sqlite-write-scope-victim-");
        const neograph::graph::test_support::UniqueTempDir clean_dir("neograph-sqlite-write-scope-clean-");
        const std::string                                  victim_path = victim_dir.file("store.db");
        const std::string                                  clean_path  = clean_dir.file("store.db");
        const ShadowHookGuard                              victim_guard(victim_path);
        const ShadowHookGuard                              clean_guard(clean_path);
        SQLiteProgramTransitionStore::Options              victim_opts;
        victim_opts.write_format              = write_format;
        victim_opts.run_record_cache_capacity = 16;
        SQLiteProgramTransitionStore::Options clean_opts = uncached_v3_options();
        clean_opts.write_format                          = write_format;
        SQLiteProgramTransitionStore victim(victim_path, victim_opts);
        SQLiteProgramTransitionStore clean(clean_path, clean_opts);
        sqlite3* const               victim_db = SqliteStoreShadowAccess::database_handle(victim);

        const WriteScopeRuns runs;
        const auto           warm = warm_run_ids(4);
        runs.publish(victim, warm);
        runs.publish(clean, warm);
        std::vector<std::string> read_order{"run-lin", "par-rel"};
        read_order.insert(read_order.end(), warm.begin(), warm.end());

        std::vector<SqliteStoreShadowAccess::CachedRunRecordObservation> before;
        // Reads every run in one order, so that the cache's order is known: the run read last is the most recent.
        const auto settle = [&] {
            for (const std::string& id : read_order) ASSERT_TRUE(victim.load_sync(kOwner, id).has_value()) << id;
            before = SqliteStoreShadowAccess::cached_run_records(victim);
            ASSERT_GE(before.size(), read_order.size());
            ASSERT_EQ(before.front().run_id, read_order.back());
        };
        const auto expect_as_without_cache = [&](const std::string& label, bool cache_as_it_was) {
            SCOPED_TRACE(label);
            if (cache_as_it_was) EXPECT_EQ(SqliteStoreShadowAccess::cached_run_records(victim), before);
            for (const std::string& id : read_order) EXPECT_EQ(run_answers(victim, id), run_answers(clean, id)) << id;
            settle();
        };
        settle();

        const auto candidate_lin = runs.candidate();
        const auto candidate_rel =
            mv3::child_record("rel-child-2", mv3::leaf_grant(), "par-rel", 1, ProgramChildState::Publishing);
        auto candidate_spawn = mv3::first_pub("child-spawn", mv3::child_grant(), 25, "par-rel", 1);
        candidate_spawn.child_relations        = ProgramChildRelationPart{};
        candidate_spawn.child_relations->spawn = ProgramChildRelationSpawn{
            "par-rel", 1,
            mv3::child_record("child-spawn", mv3::child_grant(), "par-rel", 1, ProgramChildState::Dispatched)};

        // Refusals.
        EXPECT_EQ(victim.compare_publish_sync(kOwner, "wrong-head", 1, candidate_lin),
                  ProgramTransitionPublishResult::Conflict);
        expect_as_without_cache("a publication that does not follow its expected head", true);
        auto stale = mv3::next_pub(runs.lin_s1, 15);
        mv3::attach_same_generation_lineage(stale, *runs.lin_s1.run_lineage);
        EXPECT_NE(victim.compare_publish_sync(kOwner, runs.lin_s1.journal_record.id, 1, stale),
                  ProgramTransitionPublishResult::Published);
        expect_as_without_cache("a successor of an older head", layout_3);
        EXPECT_EQ(victim.compare_publish_sync(kOwner, runs.lin_s2.journal_record.id, 99, candidate_lin),
                  ProgramTransitionPublishResult::Conflict);
        expect_as_without_cache("conflicting fence", layout_3);
        EXPECT_NE(victim.compare_publish_takeover_sync(kOwner, "run-lin", "wrong-head", 1),
                  ProgramTransitionPublishResult::Published);
        expect_as_without_cache("refused takeover", layout_3);
        EXPECT_EQ(victim.update_child_relation_sync(
                          kOwner, "par-rel", 1, std::nullopt,
                          mv3::child_record("absent", mv3::leaf_grant(), "par-rel", 1, ProgramChildState::Dispatched))
                      .status,
                  ProgramChildRelationStatus::Refused);
        expect_as_without_cache("refused child relation update", false);

        // A failed COMMIT statement.
        const auto with_failed_commit = [&](const std::string& label, auto&& write) {
            bool armed_abort = true;
            sqlite3_commit_hook(victim_db, &abort_commit_once_hook, &armed_abort);
            EXPECT_ANY_THROW(write()) << label;
            sqlite3_commit_hook(victim_db, nullptr, nullptr);
            EXPECT_FALSE(armed_abort) << label;
            expect_as_without_cache(label, true);
        };
        with_failed_commit("failed COMMIT of a publish", [&] {
            (void)victim.compare_publish_sync(kOwner, runs.lin_s2.journal_record.id, 1, candidate_lin);
        });
        with_failed_commit("failed COMMIT of a takeover", [&] {
            (void)victim.compare_publish_takeover_sync(kOwner, "run-lin", runs.lin_s2.journal_record.id, 1);
        });
        with_failed_commit("failed COMMIT of a child relation insert",
                           [&] { (void)victim.insert_child_relation_sync(kOwner, "par-rel", 1, candidate_rel); });

        if (layout_3) {
            // A refused stage, a compare-and-swap that changes no row, and a fault at every step of a write.
            SqliteStoreShadowAccess::set_next_write_plan_hook(victim, [](mv3::WritePlan& plan) {
                ASSERT_FALSE(plan.segments.empty());
                ASSERT_FALSE(plan.run_moves.empty());
                plan.segments[0].key.sequence   += 2;
                plan.run_moves[0].next.sequence += 2;
            });
            EXPECT_THROW((void)victim.compare_publish_sync(kOwner, runs.lin_s2.journal_record.id, 1, candidate_lin),
                         SqliteStageRefused);
            expect_as_without_cache("refused stage", true);

            SqliteStoreShadowAccess::force_next_cas_zero_rows(victim, true);
            EXPECT_THROW((void)victim.compare_publish_sync(kOwner, runs.lin_s2.journal_record.id, 1, candidate_lin),
                         SqliteStageRefused);
            SqliteStoreShadowAccess::force_next_cas_zero_rows(victim, false);
            expect_as_without_cache("zero-row compare-and-swap", true);

            const auto with_fault = [&](ProgramTransitionFaultPoint point, const std::string& label, auto&& write) {
                SqliteStoreShadowAccess::arm_v3_fault(victim, point);
                EXPECT_THROW(write(), ProgramTransitionInjectedFault) << label;
                EXPECT_FALSE(SqliteStoreShadowAccess::has_armed_v3_fault(victim)) << label;
                SqliteStoreShadowAccess::clear_v3_faults(victim);
                expect_as_without_cache(label + " " + std::to_string(static_cast<unsigned>(point)), true);
            };
            for (const ProgramTransitionFaultPoint point : {
                     ProgramTransitionFaultPoint::AfterValidate,
                     ProgramTransitionFaultPoint::AfterEncode,
                     ProgramTransitionFaultPoint::AfterRunSegment,
                     ProgramTransitionFaultPoint::AfterLineageSegment,
                     ProgramTransitionFaultPoint::AfterIndexRows,
                     ProgramTransitionFaultPoint::AfterRunRefMove,
                     ProgramTransitionFaultPoint::AfterLineageRefMove,
                     ProgramTransitionFaultPoint::BeforeCommit,
                 }) {
                with_fault(point, "fault in a publish at point", [&] {
                    (void)victim.compare_publish_sync(kOwner, runs.lin_s2.journal_record.id, 1, candidate_lin);
                });
            }
            for (const ProgramTransitionFaultPoint point : {
                     ProgramTransitionFaultPoint::AfterValidate,
                     ProgramTransitionFaultPoint::AfterEncode,
                     ProgramTransitionFaultPoint::AfterRunSegment,
                     ProgramTransitionFaultPoint::AfterRunRefMove,
                     ProgramTransitionFaultPoint::BeforeCommit,
                 }) {
                with_fault(point, "fault in a takeover at point", [&] {
                    (void)victim.compare_publish_takeover_sync(kOwner, "run-lin", runs.lin_s2.journal_record.id, 1);
                });
            }
            for (const ProgramTransitionFaultPoint point : {
                     ProgramTransitionFaultPoint::AfterRelationSegment,
                     ProgramTransitionFaultPoint::AfterRelationRefMove,
                 }) {
                with_fault(point, "fault in a child spawn at point",
                           [&] { (void)victim.compare_publish_sync(kOwner, {}, 1, candidate_spawn); });
            }
            for (const ProgramTransitionFaultPoint point : {
                     ProgramTransitionFaultPoint::AfterValidate,
                     ProgramTransitionFaultPoint::AfterEncode,
                     ProgramTransitionFaultPoint::AfterRelationSegment,
                     ProgramTransitionFaultPoint::AfterIndexRows,
                     ProgramTransitionFaultPoint::AfterRelationRefMove,
                     ProgramTransitionFaultPoint::BeforeCommit,
                 }) {
                with_fault(point, "fault in a child relation insert at point",
                           [&] { (void)victim.insert_child_relation_sync(kOwner, "par-rel", 1, candidate_rel); });
            }
        }

        // The writes that commit next leave both stores alike.
        for (SQLiteProgramTransitionStore* s : {&victim, &clean}) {
            ASSERT_EQ(s->compare_publish_sync(kOwner, runs.lin_s2.journal_record.id, 1, candidate_lin),
                      ProgramTransitionPublishResult::Published);
        }
        expect_as_without_cache("after a publish", false);
        for (SQLiteProgramTransitionStore* s : {&victim, &clean}) {
            ASSERT_EQ(s->compare_publish_takeover_sync(kOwner, "run-lin", candidate_lin.journal_record.id, 1),
                      ProgramTransitionPublishResult::Published);
        }
        expect_as_without_cache("after a takeover", false);
        for (SQLiteProgramTransitionStore* s : {&victim, &clean}) {
            ASSERT_EQ(s->insert_child_relation_sync(kOwner, "par-rel", 1, candidate_rel).status,
                      ProgramChildRelationStatus::Applied);
        }
        expect_as_without_cache("after a child relation insert", false);
        if (layout_3) {
            for (SQLiteProgramTransitionStore* s : {&victim, &clean}) {
                ASSERT_EQ(s->compare_publish_sync(kOwner, {}, 1, candidate_spawn),
                          ProgramTransitionPublishResult::Published);
            }
            read_order.push_back("child-spawn");
            expect_as_without_cache("after a child spawn", false);
        }
    }
}

// A write that commits leaves in the run record cache what its reads did to it, applied at its commit: the run record
// the write read becomes the most recent entry. In the record layout 2, a child relation insert reads its parent's run
// record, and a refused publication (which commits its read transaction) reads the run's.
TEST(SqliteV3RunRecordWriteScope, AWriteThatCommitsLeavesWhatItsReadsDidToTheCache) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-write-scope-commit-");
    const std::string                                  path = dir.file("store.db");
    const ShadowHookGuard                              guard(path);
    SQLiteProgramTransitionStore::Options              opts;
    opts.write_format              = 2;
    opts.run_record_cache_capacity = 16;
    SQLiteProgramTransitionStore store(path, opts);
    const WriteScopeRuns         runs;
    const auto                   warm = warm_run_ids(4);
    runs.publish(store, warm);
    std::vector<std::string> read_order{"run-lin", "par-rel"};
    read_order.insert(read_order.end(), warm.begin(), warm.end());
    const auto settle = [&] {
        for (const std::string& id : read_order) ASSERT_TRUE(store.load_sync(kOwner, id).has_value()) << id;
        ASSERT_EQ(SqliteStoreShadowAccess::cached_run_records(store).front().run_id, read_order.back());
    };
    const auto expect_most_recent = [&](const std::string& label, const std::string& run_id, auto&& write) {
        SCOPED_TRACE(label);
        settle();
        const std::uint64_t copied = SqliteStoreShadowAccess::run_record_cache_entries_copied_by_writes(store);
        write();
        EXPECT_GE(SqliteStoreShadowAccess::run_record_cache_entries_copied_by_writes(store) - copied, 1U);
        const auto after = SqliteStoreShadowAccess::cached_run_records(store);
        ASSERT_FALSE(after.empty());
        EXPECT_EQ(after.front().run_id, run_id);
    };
    expect_most_recent("child relation insert", "par-rel", [&] {
        EXPECT_EQ(store
                      .insert_child_relation_sync(kOwner, "par-rel", 1,
                                                  mv3::child_record("rel-child-2", mv3::leaf_grant(), "par-rel", 1,
                                                                    ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
    });
    expect_most_recent("refused publication", "run-lin", [&] {
        auto stale = mv3::next_pub(runs.lin_s1, 15);
        mv3::attach_same_generation_lineage(stale, *runs.lin_s1.run_lineage);
        EXPECT_NE(store.compare_publish_sync(kOwner, runs.lin_s1.journal_record.id, 1, stale),
                  ProgramTransitionPublishResult::Published);
    });
}

// The writes of the record layout 3 that roll their transaction back hold nothing in the run record cache's write scope:
// a run, lineage or relation stream of the record layout 2 that such a write would read through the cache is refused
// before it is read (the store's stream layout guard), and its reads of the layout 3 go through the kept frames and head
// contents, not through the cache. So whether a rolled-back write applies or drops its scope cannot be told apart through
// the store; this test pins that premise, and that each such write leaves the cache as it was, order included.
TEST(SqliteV3RunRecordWriteScope, ARolledBackWriteHoldsNothingInTheCacheScopeAndLeavesTheCacheAsItWas) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-write-scope-rollback-");
    const std::string                                  path = dir.file("store.db");
    const ShadowHookGuard                              guard(path);
    SQLiteProgramTransitionStore::Options              opts;
    opts.write_format              = 3;
    opts.run_record_cache_capacity = 16;
    SQLiteProgramTransitionStore store(path, opts);
    const WriteScopeRuns         runs;
    const auto                   warm = warm_run_ids(4);
    runs.publish(store, warm);
    std::vector<std::string> read_order{"run-lin", "par-rel"};
    read_order.insert(read_order.end(), warm.begin(), warm.end());

    const auto expect_rolled_back = [&](const std::string& label, auto&& write) {
        SCOPED_TRACE(label);
        for (const std::string& id : read_order) ASSERT_TRUE(store.load_sync(kOwner, id).has_value()) << id;
        const auto before = SqliteStoreShadowAccess::cached_run_records(store);
        ASSERT_EQ(before.front().run_id, read_order.back());
        const std::uint64_t copied = SqliteStoreShadowAccess::run_record_cache_entries_copied_by_writes(store);
        SqliteStoreShadowAccess::reset_statement_count(store);
        write();
        EXPECT_GE(SqliteStoreShadowAccess::statement_count(store), 2U) << "the write ran its transaction";
        EXPECT_EQ(SqliteStoreShadowAccess::run_record_cache_entries_copied_by_writes(store) - copied, 0U);
        EXPECT_EQ(SqliteStoreShadowAccess::cached_run_records(store), before);
    };
    auto stale = mv3::next_pub(runs.lin_s1, 15);
    mv3::attach_same_generation_lineage(stale, *runs.lin_s1.run_lineage);
    expect_rolled_back("a successor of an older head", [&] {
        EXPECT_NE(store.compare_publish_sync(kOwner, runs.lin_s1.journal_record.id, 1, stale),
                  ProgramTransitionPublishResult::Published);
    });
    expect_rolled_back("a retry of the head", [&] {
        EXPECT_NE(store.compare_publish_sync(kOwner, runs.lin_s1.journal_record.id, 1, runs.lin_s2),
                  ProgramTransitionPublishResult::Published);
    });
    expect_rolled_back("a takeover of an older head", [&] {
        EXPECT_NE(store.compare_publish_takeover_sync(kOwner, "run-lin", runs.lin_s1.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
    });

    // A write under format 2 to a run of record layout 3 is refused before it reads the run.
    const neograph::graph::test_support::UniqueTempDir legacy_dir("neograph-sqlite-write-scope-legacy-");
    const std::string                                  legacy_path = legacy_dir.file("store.db");
    const ShadowHookGuard                              legacy_guard(legacy_path);
    const auto first = mv3::first_pub("run-layout-3", mv3::solo_budget(), 10);
    {
        SQLiteProgramTransitionStore writer(legacy_path, opts);
        ASSERT_EQ(writer.compare_publish_sync(kOwner, {}, 1, first), ProgramTransitionPublishResult::Published);
    }
    SQLiteProgramTransitionStore::Options layout_2;
    layout_2.write_format              = 2;
    layout_2.run_record_cache_capacity = 16;
    SQLiteProgramTransitionStore legacy(legacy_path, layout_2);
    ASSERT_TRUE(legacy.load_sync(kOwner, "run-layout-3").has_value());
    const auto          legacy_before = SqliteStoreShadowAccess::cached_run_records(legacy);
    const std::uint64_t legacy_copied = SqliteStoreShadowAccess::run_record_cache_entries_copied_by_writes(legacy);
    EXPECT_THROW((void)legacy.compare_publish_sync(kOwner, first.journal_record.id, 1, mv3::next_pub(first, 15)),
                 SqliteV3Error);
    EXPECT_EQ(SqliteStoreShadowAccess::run_record_cache_entries_copied_by_writes(legacy) - legacy_copied, 0U);
    EXPECT_EQ(SqliteStoreShadowAccess::cached_run_records(legacy), legacy_before);
}

TEST(SqliteV3KeptClosedFrameAndEmptyV2, ClosedRestartFrameScopeCachesAndDetectsClosedFrameTamper) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-closed-frame-scope-");
    const std::string                                  path = dir.file("store.db");
    const ShadowHookGuard                              guard(path);
    open_with_k(path, 2);
    SQLiteProgramTransitionStore store(path, default_v3_options());

    const ChildWave wave = child_wave("par-closed-scope", 6);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, wave.parent), ProgramTransitionPublishResult::Published);
    for (std::size_t i = 0; i < wave.spawns.size(); ++i) {
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, wave.spawns[i]),
                  ProgramTransitionPublishResult::Published);
    }

    const std::size_t active_kept_before = SqliteStoreShadowAccess::scope_stats(store).kept_streams;
    const auto        kept_entries_before = SqliteStoreShadowAccess::kept_streams(store);
    std::size_t       relation_head_entries = 0U;
    for (const auto& entry : kept_entries_before) {
        if (entry.stream.kind == rv3::StreamKind::Relation) ++relation_head_entries;
    }
    EXPECT_EQ(relation_head_entries, 1U);

    // With restart_frame_k = 2 across 6 open spawns:
    // child-1 is at relation sequence 2 (closed frame [1, 2]),
    // child-3 is at relation sequence 4 (closed frame [3, 4]), both behind active head [5, 6].
    for (const std::string& child_id : {wave.parent_id + "-child-1", wave.parent_id + "-child-3"}) {
        const auto before = SqliteStoreShadowAccess::scope_stats(store);
        SqliteStoreShadowAccess::reset_segment_fetch_stats(store);
        const auto rel = store.load_child_relation_sync(kOwner, wave.parent_id, child_id);
        ASSERT_TRUE(rel.has_value()) << child_id;
        EXPECT_EQ(rel->child().state, ProgramChildState::Dispatched) << child_id;
        const auto delta = delta_of(before, SqliteStoreShadowAccess::scope_stats(store));
        const auto fetch = SqliteStoreShadowAccess::segment_fetch_stats(store);
        EXPECT_EQ(delta.checks, 0U) << child_id;
        EXPECT_EQ(delta.cold, 0U) << child_id;
        EXPECT_GE(delta.kept, 1U) << child_id;
        EXPECT_EQ(fetch.frame_segments, 0U) << child_id;
    }
    EXPECT_EQ(SqliteStoreShadowAccess::scope_stats(store).kept_streams, active_kept_before);
    EXPECT_EQ(SqliteStoreShadowAccess::kept_streams(store).size(), kept_entries_before.size());

    // Tamper the first segment (sequence 3) of closed frame [3, 4] via a second connection.
    const SqliteLayoutSource layout(SqliteStoreShadowAccess::database_handle(store), 1);
    const auto               owner_ord = layout.find_owner(kOwner);
    ASSERT_TRUE(owner_ord.has_value());
    const auto parent_ord = layout.find_run(*owner_ord, wave.parent_id);
    ASSERT_TRUE(parent_ord.has_value());

    sqlite3* raw_db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(path.c_str(), &raw_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr),
              SQLITE_OK);
    sqlite3_busy_timeout(raw_db, 30000);
    std::string body_bytes;
    {
        sqlite3_stmt* sel = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(
                      raw_db,
                      "SELECT body FROM main.relation_segment WHERE owner_ordinal = ?1 AND parent_run_ordinal = ?2 AND sequence = 3;",
                      -1, &sel, nullptr),
                  SQLITE_OK);
        sqlite3_bind_int64(sel, 1, static_cast<sqlite3_int64>(*owner_ord));
        sqlite3_bind_int64(sel, 2, static_cast<sqlite3_int64>(*parent_ord));
        ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
        const auto* ptr = static_cast<const char*>(sqlite3_column_blob(sel, 0));
        const int   len = sqlite3_column_bytes(sel, 0);
        ASSERT_GT(len, 0);
        body_bytes.assign(ptr, static_cast<std::size_t>(len));
        sqlite3_finalize(sel);
    }
    body_bytes.back() = static_cast<char>(body_bytes.back() ^ 0x01);
    {
        sqlite3_stmt* upd = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(
                      raw_db,
                      "UPDATE main.relation_segment SET body = ?1 WHERE owner_ordinal = ?2 AND parent_run_ordinal = ?3 AND sequence = 3;",
                      -1, &upd, nullptr),
                  SQLITE_OK);
        sqlite3_bind_blob(upd, 1, body_bytes.data(), static_cast<int>(body_bytes.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(upd, 2, static_cast<sqlite3_int64>(*owner_ord));
        sqlite3_bind_int64(upd, 3, static_cast<sqlite3_int64>(*parent_ord));
        ASSERT_EQ(sqlite3_step(upd), SQLITE_DONE);
        ASSERT_EQ(sqlite3_changes(raw_db), 1);
        sqlite3_finalize(upd);
    }
    sqlite3_close(raw_db);

    EXPECT_ANY_THROW((void)store.load_child_relation_sync(kOwner, wave.parent_id, wave.parent_id + "-child-3"));
}

TEST(SqliteV3KeptClosedFrameAndEmptyV2, EmptyV2CacheSkipsLegacyScansAndInvalidatesAcrossAndWithinConnections) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-empty-v2-cache-");
    const std::string                                  path = dir.file("cross.db");
    const ShadowHookGuard                              guard(path);
    open_with_k(path, 2);
    SQLiteProgramTransitionStore store(path, default_v3_options());

    const ChildWave wave = child_wave("par-ev2", 1);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, wave.parent), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, wave.spawns[0]), ProgramTransitionPublishResult::Published);

    const auto count_list = [&](const std::string& parent_id) -> std::pair<std::size_t, std::uint64_t> {
        SqliteStoreShadowAccess::reset_statement_count(store);
        const auto rows  = store.load_child_relations_sync(kOwner, parent_id, false);
        const auto stmts = SqliteStoreShadowAccess::statement_count(store);
        return {rows.size(), stmts};
    };
    const auto [pure_count, pure_stmts] = count_list(wave.parent_id);
    EXPECT_EQ(pure_count, 1U);

    const auto v2_cross_pub = mv3::first_pub("run-v2-cross", mv3::solo_budget(), 10);
    // Cross-connection legacy v2 write invalidates EmptyV2Cache via PRAGMA main.data_version.
    {
        SQLiteProgramTransitionStore::Options v2_opts;
        v2_opts.write_format = 2;
        SQLiteProgramTransitionStore writer_v2(path, v2_opts);
        const auto                   v2_parent = mv3::first_pub("par-v2-cross", mv3::parent_budget(), 10);
        ASSERT_EQ(writer_v2.compare_publish_sync(kOwner, {}, 1, v2_parent),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer_v2.insert_child_relation_sync(
                      kOwner, "par-v2-cross", 1,
                      mv3::child_record("child-v2-cross", mv3::leaf_grant(), "par-v2-cross", 1,
                                        ProgramChildState::Dispatched))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(writer_v2.compare_publish_sync(kOwner, {}, 1, v2_cross_pub),
                  ProgramTransitionPublishResult::Published);
    }

    const auto cross_rows = store.load_child_relations_sync(kOwner, "par-v2-cross", false);
    ASSERT_EQ(cross_rows.size(), 1U);
    EXPECT_EQ(cross_rows.front().child_run_id(), "child-v2-cross");

    const auto [mixed_count, mixed_stmts] = count_list(wave.parent_id);
    EXPECT_EQ(mixed_count, 1U);
    EXPECT_GT(mixed_stmts, pure_stmts);

    EXPECT_EQ(store.compare_publish_sync(kOwner, {}, 1, v2_cross_pub),
              ProgramTransitionPublishResult::AlreadyPresent);
    EXPECT_EQ(store.compare_publish_sync(kOwner, v2_cross_pub.journal_record.id, 1, mv3::next_pub(v2_cross_pub, 15)),
              ProgramTransitionPublishResult::Published);

    // Same-connection v2 write must invalidate EmptyV2Cache even when data_version does not change.
    const std::string same_path = dir.file("same.db");
    const ShadowHookGuard same_guard(same_path);
    {
        open_with_k(same_path, 2);
        SQLiteProgramTransitionStore v3_seed(same_path, default_v3_options());
        ASSERT_EQ(v3_seed.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("run-v3-keep", mv3::solo_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
    }
    SQLiteProgramTransitionStore::Options v2_same_opts;
    v2_same_opts.write_format = 2;
    SQLiteProgramTransitionStore v2_store(same_path, v2_same_opts);
    ASSERT_TRUE(v2_store.load_sync(kOwner, "run-v3-keep").has_value());
    EXPECT_GE(SqliteStoreShadowAccess::scope_stats(v2_store).kept_streams, 1U);

    ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, mv3::first_pub("par-same", mv3::parent_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(v2_store.insert_child_relation_sync(
                  kOwner, "par-same", 1,
                  mv3::child_record("child-same", mv3::leaf_grant(), "par-same", 1, ProgramChildState::Dispatched))
                  .status,
              ProgramChildRelationStatus::Applied);
    const auto same_rows = v2_store.load_child_relations_sync(kOwner, "par-same", false);
    ASSERT_EQ(same_rows.size(), 1U);
    EXPECT_EQ(same_rows.front().child_run_id(), "child-same");
}

}  // namespace
}  // namespace neograph::program::detail::sqlite_v3

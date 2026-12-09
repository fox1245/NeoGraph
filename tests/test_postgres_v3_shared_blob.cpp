#include "fixtures/memory_v3_reads_fixtures.h"
#include "fixtures/postgres_v3_mirror.h"

#include "canonical_json.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "postgres_v3_error.h"
#include "postgres_v3_gc.h"
#include "postgres_v3_source.h"
#include "postgres_v3_writer.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"

#include <neograph/program/postgres_transition_store.h>
#include <neograph/program/transition_store.h>

#include <gtest/gtest.h>
#include <libpq-fe.h>
#include <postgres_v3_schema_generated.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace neograph::program::detail::postgres_v3 {
namespace {

namespace mv3 = memory_v3;
namespace rv3 = record_v3;

constexpr std::string_view kOwner = "owner-a";

class PostgresV3SharedBlobDbTest : public PostgresV3WriterDbTest {};

PostgreSQLProgramTransitionStore::Options pg_v2_opts() {
    PostgreSQLProgramTransitionStore::Options opts;
    opts.write_format = schema::kV2WriteFormat;
    return opts;
}

PostgreSQLProgramTransitionStore::Options pg_v3_opts(bool use_pipeline = true) {
    PostgreSQLProgramTransitionStore::Options opts;
    opts.write_format = schema::kV3WriteFormat;
    opts.use_pipeline = use_pipeline;
    return opts;
}

std::string append_pg_options(std::string_view base_url, std::string_view pg_options) {
    if (base_url.rfind("postgres://", 0) == 0 || base_url.rfind("postgresql://", 0) == 0) {
        static constexpr char kHex[] = "0123456789ABCDEF";
        std::string           encoded;
        encoded.reserve(pg_options.size() * 2);
        for (const unsigned char ch : pg_options) {
            const bool unreserved =
                (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                ch == '-' || ch == '.' || ch == '_' || ch == '~';
            if (unreserved) {
                encoded.push_back(static_cast<char>(ch));
            } else {
                encoded.push_back('%');
                encoded.push_back(kHex[(ch >> 4U) & 0x0FU]);
                encoded.push_back(kHex[ch & 0x0FU]);
            }
        }
        std::string out(base_url);
        out.append(base_url.find('?') == std::string_view::npos ? "?options=" : "&options=");
        out.append(encoded);
        return out;
    }
    std::string out(base_url);
    out.append(" options='");
    for (const char ch : pg_options) {
        if (ch == '\'' || ch == '\\') out.push_back('\\');
        out.push_back(ch);
    }
    out.push_back('\'');
    return out;
}

PipelineResult exec_pg_params_binary(PGconn* conn, std::string_view sql, std::span<const PgParam> params) {
    auto res = detail::exec_params_formatted(conn, sql, params, detail::PgWireFormat::Binary);
    if (!res) throw std::runtime_error(PQerrorMessage(conn));
    const auto status = PQresultStatus(res.get());
    if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
        throw std::runtime_error(PQresultErrorMessage(res.get()));
    }
    return res;
}

std::int64_t query_i64(PGconn* conn, std::string_view sql, std::span<const PgParam> params = {}) {
    const auto res = params.empty() ? exec_pg(conn, sql) : exec_pg_params(conn, sql, params);
    if (PQntuples(res.get()) != 1) {
        throw std::runtime_error("Expected scalar row from PostgreSQL query");
    }
    return std::stoll(std::string(PQgetvalue(res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(res.get(), 0, 0))));
}

std::uint64_t query_owner_ord(PGconn* conn, std::string_view owner_scope) {
    const std::string scope(owner_scope);
    return static_cast<std::uint64_t>(
        query_i64(conn, "SELECT ordinal FROM " + pg_table("owner") + " WHERE owner_scope = $1::text",
                  std::array{PgParam::text(scope)}));
}

std::uint64_t query_run_ord(PGconn* conn, std::uint64_t owner_ord, std::string_view run_id) {
    const std::string owner_s = std::to_string(owner_ord);
    const std::string run_s(run_id);
    return static_cast<std::uint64_t>(query_i64(
        conn, "SELECT ordinal FROM " + pg_table("run") + " WHERE owner_ordinal = $1::int8 AND run_id = $2::text",
        std::array{PgParam::text(owner_s), PgParam::text(run_s)}));
}

std::vector<std::string> query_blobs_by_owner(PGconn* conn, std::uint64_t owner_ordinal) {
    const std::string owner_s = std::to_string(owner_ordinal);
    const auto        res     = exec_pg_params_binary(
        conn,
        "SELECT body FROM " + pg_table("shared_blob") + " WHERE owner_ordinal = $1::int8 ORDER BY digest ASC",
        std::array{PgParam::text(owner_s)});
    std::vector<std::string> bodies;
    bodies.reserve(static_cast<std::size_t>(PQntuples(res.get())));
    for (int i = 0; i < PQntuples(res.get()); ++i) {
        bodies.emplace_back(PQgetvalue(res.get(), i, 0), static_cast<std::size_t>(PQgetlength(res.get(), i, 0)));
    }
    return bodies;
}

json make_large_object(std::string_view tag, std::size_t payload_bytes = 6000, char fill = 'x') {
    json nested         = json::object();
    nested["tag"]       = std::string(tag);
    nested["blob_text"] = std::string(payload_bytes, fill);
    json root           = json::object();
    root["kind"]        = "shared_context";
    root["inner"]       = std::move(nested);
    return root;
}

ProgramTransitionPublication make_run_first_pub(std::string_view   owner_scope,
                                                const std::string& run_id,
                                                const RunBudget&   budget,
                                                const json&        input_json,
                                                std::int64_t       time_ms = 10) {
    auto pub                    = mv3::first_pub(run_id, budget, time_ms);
    auto data                   = mv3::copy_run_record_data(pub.run_record);
    data.owner_scope            = std::string(owner_scope);
    data.invocation.owner_scope = std::string(owner_scope);
    data.invocation.input       = input_json;
    pub.run_record              = ProgramRunRecord::create(std::move(data));
    return pub;
}

ProgramTransitionPublication make_run_terminal_pub(const ProgramTransitionPublication& prev,
                                                   std::string_view                    owner_scope,
                                                   const json&                         input_json,
                                                   std::int64_t                        time_ms = 20) {
    auto end                    = mv3::terminal_pub(prev, time_ms);
    auto data                   = mv3::copy_run_record_data(end.run_record);
    data.owner_scope            = std::string(owner_scope);
    data.invocation.owner_scope = std::string(owner_scope);
    data.invocation.input       = input_json;
    end.run_record              = ProgramRunRecord::create(std::move(data));
    return end;
}

TEST_F(PostgresV3SharedBlobDbTest, DedupAndColdReopen) {
    const json        payload            = make_large_object("shared-dedup", 6000, 'd');
    const std::string expected_canonical = detail::canonical_json_bytes(payload);

    {
        PostgreSQLProgramTransitionStore store(url_, pg_v3_opts());
        for (const std::string& run_id : {"run-1", "run-2", "run-3"}) {
            const auto pub = make_run_first_pub(kOwner, run_id, mv3::solo_budget(), payload);
            ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, pub), ProgramTransitionPublishResult::Published);
        }
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob")), 1);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("segment_blob_edge")), 3);
    }

    PostgreSQLProgramTransitionStore reopened(url_, pg_v3_opts());
    for (const std::string& run_id : {"run-1", "run-2", "run-3"}) {
        const auto loaded = reopened.load_sync(kOwner, run_id);
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(detail::canonical_json_bytes(loaded->invocation().input), expected_canonical);
        EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, run_id));
    }
}

TEST_F(PostgresV3SharedBlobDbTest, CrossOwnerIsolation) {
    const json shared_payload = make_large_object("cross-owner", 6000, 'o');
    const json keep_payload   = make_large_object("owner-a-keep", 6000, 'k');

    {
        PostgreSQLProgramTransitionStore store(url_, pg_v3_opts());
        const auto a_drop1 = make_run_first_pub("owner-a", "run-drop", mv3::solo_budget(), shared_payload);
        ASSERT_EQ(store.compare_publish_sync("owner-a", "", 1, a_drop1), ProgramTransitionPublishResult::Published);
        const auto a_drop2 = make_run_terminal_pub(a_drop1, "owner-a", shared_payload);
        ASSERT_EQ(store.compare_publish_sync("owner-a", a_drop1.journal_record.id, 1, a_drop2),
                  ProgramTransitionPublishResult::Published);

        const auto a_keep = make_run_first_pub("owner-a", "run-keep", mv3::solo_budget(), keep_payload);
        ASSERT_EQ(store.compare_publish_sync("owner-a", "", 1, a_keep), ProgramTransitionPublishResult::Published);

        const auto b_run = make_run_first_pub("owner-b", "run-b", mv3::solo_budget(), shared_payload);
        ASSERT_EQ(store.compare_publish_sync("owner-b", "", 1, b_run), ProgramTransitionPublishResult::Published);

        const std::uint64_t ord_a   = query_owner_ord(conn(), "owner-a");
        const std::uint64_t ord_b   = query_owner_ord(conn(), "owner-b");
        const std::string   ord_a_s = std::to_string(ord_a);
        const std::string   ord_b_s = std::to_string(ord_b);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob")), 3);

        const auto gc_res =
            store.collect_garbage_sync("owner-a", {.retire_run_ids = {"run-drop"}, .backfill_missing_edges = true});
        EXPECT_EQ(gc_res.status, ProgramTransitionGcStatus::Collected);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob") + " WHERE owner_ordinal = $1::int8",
                            std::array{PgParam::text(ord_a_s)}),
                  1);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob") + " WHERE owner_ordinal = $1::int8",
                            std::array{PgParam::text(ord_b_s)}),
                  1);
        EXPECT_EQ(
            query_i64(conn(),
                      "SELECT COUNT(*) FROM " + pg_table("segment_blob_edge") + " WHERE owner_ordinal = $1::int8",
                      std::array{PgParam::text(ord_b_s)}),
            1);

        // Corrupt owner-a's remaining shared_blob row; owner-b must stay valid and readable.
        const auto bodies_a = query_blobs_by_owner(conn(), ord_a);
        ASSERT_EQ(bodies_a.size(), 1U);
        std::string flipped = bodies_a[0];
        flipped.back() ^= 0x55;
        (void)exec_pg_params(
            conn(),
            "UPDATE " + pg_table("shared_blob") + " SET body = $1::bytea WHERE owner_ordinal = $2::int8",
            std::array{PgParam::binary(flipped), PgParam::text(ord_a_s)});
    }

    PostgreSQLProgramTransitionStore reopened(url_, pg_v3_opts());
    const auto                       b_loaded = reopened.load_sync("owner-b", "run-b");
    ASSERT_TRUE(b_loaded.has_value());
    EXPECT_EQ(detail::canonical_json_bytes(b_loaded->invocation().input), detail::canonical_json_bytes(shared_payload));
    EXPECT_NO_THROW(reopened.verify_stored_history_sync("owner-b", "run-b"));
    EXPECT_THROW(reopened.verify_stored_history_sync("owner-a", "run-keep"), rv3::RecordV3Error);
}

TEST_F(PostgresV3SharedBlobDbTest, GcReclamationRestrictFkAndOrphanSweep) {
    const json unique_payload = make_large_object("gc-unique", 6000, 'u');
    const json shared_payload = make_large_object("gc-shared", 6000, 's');

    PostgreSQLProgramTransitionStore store(url_, pg_v3_opts());
    const auto                       u1 = make_run_first_pub(kOwner, "run-unique", mv3::solo_budget(), unique_payload);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, u1), ProgramTransitionPublishResult::Published);
    const auto u2 = make_run_terminal_pub(u1, kOwner, unique_payload);
    ASSERT_EQ(store.compare_publish_sync(kOwner, u1.journal_record.id, 1, u2), ProgramTransitionPublishResult::Published);

    const auto s1 = make_run_first_pub(kOwner, "run-shared-1", mv3::solo_budget(), shared_payload);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, s1), ProgramTransitionPublishResult::Published);
    const auto s2 = make_run_terminal_pub(s1, kOwner, shared_payload);
    ASSERT_EQ(store.compare_publish_sync(kOwner, s1.journal_record.id, 1, s2), ProgramTransitionPublishResult::Published);

    const auto s_live = make_run_first_pub(kOwner, "run-shared-2", mv3::solo_budget(), shared_payload);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, s_live), ProgramTransitionPublishResult::Published);

    {
        const std::string del_sql = "DELETE FROM " + pg_table("shared_blob");
        std::unique_ptr<PGresult, decltype(&PQclear)> res(PQexec(conn(), del_sql.c_str()), &PQclear);
        ASSERT_TRUE(res != nullptr);
        EXPECT_EQ(PQresultStatus(res.get()), PGRES_FATAL_ERROR);
        const char* sqlstate = PQresultErrorField(res.get(), PG_DIAG_SQLSTATE);
        ASSERT_NE(sqlstate, nullptr);
        EXPECT_STREQ(sqlstate, "23503");
        EXPECT_EQ(PQtransactionStatus(conn()), PQTRANS_IDLE);
    }

    const auto gc1 = store.collect_garbage_sync(
        kOwner, {.retire_run_ids = {"run-unique", "run-shared-1"}, .backfill_missing_edges = true});
    EXPECT_EQ(gc1.status, ProgramTransitionGcStatus::Collected);
    EXPECT_GT(gc1.deleted_run_segments, 0U);

    EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob")), 1);
    EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("segment_blob_edge")), 1);
    const auto live_loaded = store.load_sync(kOwner, "run-shared-2");
    ASSERT_TRUE(live_loaded.has_value());
    EXPECT_EQ(detail::canonical_json_bytes(live_loaded->invocation().input), detail::canonical_json_bytes(shared_payload));

    // Insert an unreferenced orphan shared_blob and confirm GC sweeps it even with cands.empty().
    const std::uint64_t ord_a        = query_owner_ord(conn(), kOwner);
    const std::string   ord_a_s      = std::to_string(ord_a);
    const std::string   zero_digest(32, '\0');
    const std::string   orphan_body  = "\x01\x02\x03\x04";
    const std::string   kZero        = "0";
    const std::string   kFour        = "4";
    (void)exec_pg_params(
        conn(), schema::kUpsertSharedBlobSql,
        std::array{PgParam::text(ord_a_s), PgParam::binary(zero_digest), PgParam::text(kZero), PgParam::text(kFour),
                   PgParam::text(kZero), PgParam::binary(orphan_body)});
    EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob")), 2);

    const auto gc2 = store.collect_garbage_sync(kOwner, {.retire_run_ids = {}, .backfill_missing_edges = true});
    EXPECT_EQ(gc2.status, ProgramTransitionGcStatus::NothingToCollect);
    EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob")), 1);
    EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "run-shared-2"));
}

TEST_F(PostgresV3SharedBlobDbTest, GcConcurrentKeyShareAndSavepoint23503) {
    // Part A: concurrent uncommitted segment_blob_edge insert holds FOR KEY SHARE on shared_blob;
    // GC waits cleanly until commit without 25P02 and preserves the newly referenced blob.
    {
        PostgreSQLProgramTransitionStore store(url_, pg_v3_opts());
        ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1,
                                             make_run_first_pub(kOwner, "run-live", mv3::solo_budget(),
                                                                json{{"k", "live"}})),
                  ProgramTransitionPublishResult::Published);

        const std::uint64_t ord_a    = query_owner_ord(conn(), kOwner);
        const std::uint64_t run_ord  = query_run_ord(conn(), ord_a, "run-live");
        const std::string   ord_s    = std::to_string(ord_a);
        const std::string   run_s    = std::to_string(run_ord);
        const std::string   digest_a(32, '\x41');
        const std::string   body_a(16, 'a');
        const std::string   kZero    = "0";
        const std::string   kOne     = "1";
        const std::string   kSixteen = "16";
        (void)exec_pg_params(
            conn(), schema::kUpsertSharedBlobSql,
            std::array{PgParam::text(ord_s), PgParam::binary(digest_a), PgParam::text(kZero), PgParam::text(kSixteen),
                       PgParam::text(kZero), PgParam::binary(body_a)});

        PgConnPtr tx2 = connect_pg(url_.c_str());
        exec_pg(tx2.get(), "BEGIN");
        (void)exec_pg_params(
            tx2.get(), schema::kInsertSegmentBlobEdgeSql,
            std::array{PgParam::text(ord_s), PgParam::text(kOne), PgParam::text(run_s), PgParam::text(kOne),
                       PgParam::binary(digest_a)});

        std::future<ProgramTransitionGcResult> gc_fut = std::async(std::launch::async, [&] {
            return store.collect_garbage_sync(kOwner, {});
        });

        EXPECT_EQ(gc_fut.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
        exec_pg(tx2.get(), "COMMIT");

        const auto gc_res = gc_fut.get();
        EXPECT_EQ(gc_res.status, ProgramTransitionGcStatus::NothingToCollect);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob")), 1);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("segment_blob_edge")), 1);
    }

    reset_all_program_tables(conn());

    // Part B: SAVEPOINT ng_gc_blob_del isolates SQLSTATE 23503 on an FK-pinned digest (ordered first)
    // so GC does not poison Tx 3 with 25P02 and still deletes the unpinned second orphan digest.
    {
        PostgreSQLProgramTransitionStore store(url_, pg_v3_opts());
        ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1,
                                             make_run_first_pub(kOwner, "run-seed", mv3::solo_budget(),
                                                                json{{"k", "seed"}})),
                  ProgramTransitionPublishResult::Published);

        const std::uint64_t ord_a = query_owner_ord(conn(), kOwner);
        const std::string   ord_s = std::to_string(ord_a);
        const std::string   digest_lo(32, '\x11');
        const std::string   digest_hi(32, '\x22');
        const std::string   body_8 = "12345678";
        const std::string   kZero  = "0";
        const std::string   kEight = "8";

        (void)exec_pg_params(
            conn(), schema::kUpsertSharedBlobSql,
            std::array{PgParam::text(ord_s), PgParam::binary(digest_lo), PgParam::text(kZero), PgParam::text(kEight),
                       PgParam::text(kZero), PgParam::binary(body_8)});
        (void)exec_pg_params(
            conn(), schema::kUpsertSharedBlobSql,
            std::array{PgParam::text(ord_s), PgParam::binary(digest_hi), PgParam::text(kZero), PgParam::text(kEight),
                       PgParam::text(kZero), PgParam::binary(body_8)});

        exec_pg(conn(),
                "CREATE TABLE neograph_test_blob_pin ("
                "  owner_ordinal BIGINT NOT NULL,"
                "  digest BYTEA NOT NULL,"
                "  PRIMARY KEY (owner_ordinal, digest),"
                "  FOREIGN KEY (owner_ordinal, digest) REFERENCES " +
                    pg_table("shared_blob") + " (owner_ordinal, digest) ON DELETE RESTRICT"
                ")");
        (void)exec_pg_params(
            conn(), "INSERT INTO neograph_test_blob_pin(owner_ordinal, digest) VALUES ($1::int8, $2::bytea)",
            std::array{PgParam::text(ord_s), PgParam::binary(digest_lo)});

        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob")), 2);
        const auto gc_res = store.collect_garbage_sync(kOwner, {});
        EXPECT_EQ(gc_res.status, ProgramTransitionGcStatus::NothingToCollect);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob")), 1);
        EXPECT_EQ(query_i64(conn(),
                            "SELECT COUNT(*) FROM " + pg_table("shared_blob") + " WHERE digest = $1::bytea",
                            std::array{PgParam::binary(digest_lo)}),
                  1);
        EXPECT_EQ(query_i64(conn(),
                            "SELECT COUNT(*) FROM " + pg_table("shared_blob") + " WHERE digest = $1::bytea",
                            std::array{PgParam::binary(digest_hi)}),
                  0);

        exec_pg(conn(), "DROP TABLE neograph_test_blob_pin");
    }
}

TEST_F(PostgresV3SharedBlobDbTest, VerifyStoredHistoryBypassesWarmCacheOnBodyTamperAndMissingEdge) {
    const json run_body_json   = make_large_object("run-body", 6000, 'a');
    const json run_edge_json   = make_large_object("run-edge", 6000, 'b');
    const json rel_tamper_json = make_large_object("rel-tamper", 6000, 'c');
    const json rel_edge_json   = make_large_object("rel-edge", 6000, 'd');
    const json small_json      = json::parse(R"({"parent":"small"})");

    PostgreSQLProgramTransitionStore store(url_, pg_v3_opts());
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1,
                                         make_run_first_pub(kOwner, "run-body", mv3::solo_budget(), run_body_json)),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1,
                                         make_run_first_pub(kOwner, "run-edge", mv3::solo_budget(), run_edge_json)),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1,
                                         make_run_first_pub(kOwner, "rel-tamper", mv3::parent_budget(), small_json)),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1,
                                         make_run_first_pub(kOwner, "rel-edge", mv3::parent_budget(), small_json)),
              ProgramTransitionPublishResult::Published);

    auto make_child = [](const std::string& parent_id, const std::string& child_id, const json& input_json) {
        ProgramChildRecord child;
        child.child_run_id = child_id;
        child.link_id      = mv3::digest('7');
        child.link_receipt = "link-" + child_id;
        child.invocation   = ProgramPersistedInvocation{input_json, mv3::leaf_grant(), "trace-" + child_id, parent_id, 1};
        child.state        = ProgramChildState::Publishing;
        return child;
    };

    ASSERT_EQ(
        store.insert_child_relation_sync(kOwner, "rel-tamper", 1, make_child("rel-tamper", "c-tamper", rel_tamper_json))
            .status,
        ProgramChildRelationStatus::Applied);
    ASSERT_EQ(
        store.insert_child_relation_sync(kOwner, "rel-edge", 1, make_child("rel-edge", "c-edge", rel_edge_json)).status,
        ProgramChildRelationStatus::Applied);

    // Warm all caches on the open store.
    ASSERT_TRUE(store.load_sync(kOwner, "run-body").has_value());
    ASSERT_TRUE(store.latest_sync(kOwner, "run-body").has_value());
    ASSERT_TRUE(store.load_sync(kOwner, "run-edge").has_value());
    ASSERT_TRUE(store.latest_sync(kOwner, "run-edge").has_value());
    ASSERT_FALSE(store.load_child_relations_sync(kOwner, "rel-tamper", false).empty());
    ASSERT_TRUE(store.load_child_relation_sync(kOwner, "rel-tamper", "c-tamper").has_value());
    ASSERT_FALSE(store.load_child_relations_sync(kOwner, "rel-edge", false).empty());
    ASSERT_TRUE(store.load_child_relation_sync(kOwner, "rel-edge", "c-edge").has_value());

    for (const std::string& rid : {"run-body", "run-edge", "rel-tamper", "rel-edge"}) {
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, rid));
    }

    auto find_digest_for_run = [&](std::string_view run_id, int stream_kind_code) -> std::string {
        const std::string run_s(run_id);
        const std::string kind_s = std::to_string(stream_kind_code);
        const auto        res    = exec_pg_params_binary(
            conn(),
            "SELECT e.blob_digest FROM " + pg_table("segment_blob_edge") + " e "
            "JOIN " + pg_table("run") + " r ON r.owner_ordinal = e.owner_ordinal AND r.ordinal = e.src_subject_ordinal "
            "WHERE r.run_id = $1::text AND e.src_stream_kind = $2::int8 LIMIT 1",
            std::array{PgParam::text(run_s), PgParam::text(kind_s)});
        if (PQntuples(res.get()) != 1) {
            throw std::runtime_error("missing segment_blob_edge for run " + run_s);
        }
        return std::string(PQgetvalue(res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(res.get(), 0, 0)));
    };

    auto tamper_body = [&](const std::string& digest) {
        const auto sel = exec_pg_params_binary(
            conn(), "SELECT body FROM " + pg_table("shared_blob") + " WHERE digest = $1::bytea",
            std::array{PgParam::binary(digest)});
        ASSERT_EQ(PQntuples(sel.get()), 1);
        std::string body(PQgetvalue(sel.get(), 0, 0), static_cast<std::size_t>(PQgetlength(sel.get(), 0, 0)));
        ASSERT_FALSE(body.empty());
        body.back() ^= 0x55;
        (void)exec_pg_params(
            conn(), "UPDATE " + pg_table("shared_blob") + " SET body = $1::bytea WHERE digest = $2::bytea",
            std::array{PgParam::binary(body), PgParam::binary(digest)});
    };

    auto delete_edge = [&](const std::string& digest) {
        (void)exec_pg_params(
            conn(), "DELETE FROM " + pg_table("segment_blob_edge") + " WHERE blob_digest = $1::bytea",
            std::array{PgParam::binary(digest)});
    };

    tamper_body(find_digest_for_run("run-body", 1));
    EXPECT_THROW(store.verify_stored_history_sync(kOwner, "run-body"), rv3::RecordV3Error);

    delete_edge(find_digest_for_run("run-edge", 1));
    try {
        store.verify_stored_history_sync(kOwner, "run-edge");
        FAIL() << "expected StoredSegmentCorrupt on missing Run segment_blob_edge";
    } catch (const mv3::StoredSegmentCorrupt& err) {
        EXPECT_EQ(err.reason(), mv3::CorruptReason::NoTableRow);
    }

    tamper_body(find_digest_for_run("rel-tamper", 2));
    EXPECT_THROW(store.verify_stored_history_sync(kOwner, "rel-tamper"), rv3::RecordV3Error);

    delete_edge(find_digest_for_run("rel-edge", 2));
    try {
        store.verify_stored_history_sync(kOwner, "rel-edge");
        FAIL() << "expected StoredSegmentCorrupt on missing Relation segment_blob_edge";
    } catch (const mv3::StoredSegmentCorrupt& err) {
        EXPECT_EQ(err.reason(), mv3::CorruptReason::NoTableRow);
    }
}

TEST_F(PostgresV3SharedBlobDbTest, PreSharedBlobReadOnlyDbCompatibilityAndCorruptV2MissingTables) {
    const std::string ro_url = append_pg_options(url_, "-c default_transaction_read_only=on");

    // Case A: pure container_version = 1 DB missing shared_blob/segment_blob_edge opened read-only succeeds
    // cleanly with no 42P01 / 25P02.
    {
        {
            PostgreSQLProgramTransitionStore store(url_, pg_v3_opts());
            rv3::Configuration               cfg = rv3::schema_data().configuration;
            cfg.shared_blob_threshold_bytes      = 0;
            PostgresStoreTestAccess::reconfigure_v3_codec(store, cfg);
            const auto pub = make_run_first_pub(kOwner, "run-v1", mv3::solo_budget(), json{{"k", "v1"}});
            ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, pub), ProgramTransitionPublishResult::Published);
        }
        exec_pg(conn(), "DROP INDEX IF EXISTS " + pg_table("segment_blob_edge_blob_idx"));
        exec_pg(conn(), "DROP TABLE " + pg_table("segment_blob_edge"));
        exec_pg(conn(), "DROP TABLE " + pg_table("shared_blob"));
        exec_pg(conn(), "UPDATE " + pg_table("codec_profile") + " SET container_version = 1");

        PgConnPtr  ro   = connect_pg(ro_url.c_str());
        const auto boot = inspect_v3_schema_if_present(ro.get());
        ASSERT_TRUE(boot.has_value());
        PostgresV3Codec      codec(ro.get(), rv3::schema_data().configuration, *boot);
        PostgresLayoutSource source(ro.get(), codec.layout_serial(), true);
        mv3::V3Reader        reader(codec.read_env(false), source);

        const auto run = reader.run(kOwner, "run-v1");
        ASSERT_TRUE(run.has_value());
        EXPECT_EQ(run->invocation().input.dump(), json({{"k", "v1"}}).dump());
        EXPECT_NO_THROW(mv3::verify_v3_run_shared_blobs(codec.read_env(false), source, kOwner, "run-v1", &*run));
        EXPECT_EQ(PQtransactionStatus(ro.get()), PQTRANS_IDLE);
    }

    reset_all_program_tables(conn());

    // Case B: corrupt DB missing tables whose container_version=2 segment references a shared_blob fails closed.
    {
        {
            PostgreSQLProgramTransitionStore store(url_, pg_v3_opts());
            const auto pub =
                make_run_first_pub(kOwner, "run-v2-blob", mv3::solo_budget(), make_large_object("ro-missing", 6000));
            ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, pub), ProgramTransitionPublishResult::Published);
        }
        exec_pg(conn(), "DROP INDEX IF EXISTS " + pg_table("segment_blob_edge_blob_idx"));
        exec_pg(conn(), "DROP TABLE " + pg_table("segment_blob_edge"));
        exec_pg(conn(), "DROP TABLE " + pg_table("shared_blob"));

        PgConnPtr  ro   = connect_pg(ro_url.c_str());
        const auto boot = inspect_v3_schema_if_present(ro.get());
        ASSERT_TRUE(boot.has_value());
        PostgresV3Codec      codec(ro.get(), rv3::schema_data().configuration, *boot);
        PostgresLayoutSource source(ro.get(), codec.layout_serial(), true);
        mv3::V3Reader        reader(codec.read_env(false), source);

        EXPECT_THROW((void)reader.run(kOwner, "run-v2-blob"), std::exception);
        EXPECT_THROW(mv3::verify_v3_run_shared_blobs(codec.read_env(false), source, kOwner, "run-v2-blob", nullptr),
                     std::exception);
        EXPECT_EQ(PQtransactionStatus(ro.get()), PQTRANS_IDLE);
    }
}

TEST_F(PostgresV3SharedBlobDbTest, Slice15V2ToV3ReencodeDedup) {
    const json        large_payload      = make_large_object("reencode-shared", 6000, 'r');
    const std::string expected_canonical = detail::canonical_json_bytes(large_payload);

    {
        PostgreSQLProgramTransitionStore v2_store(url_, pg_v2_opts());
        for (const std::string& run_id : {"v2-r1", "v2-r2", "v2-r3"}) {
            const auto p1 = make_run_first_pub(kOwner, run_id, mv3::solo_budget(), large_payload, 10);
            ASSERT_EQ(v2_store.compare_publish_sync(kOwner, "", 1, p1), ProgramTransitionPublishResult::Published);
            const auto p2 = make_run_terminal_pub(p1, kOwner, large_payload, 20);
            ASSERT_EQ(v2_store.compare_publish_sync(kOwner, p1.journal_record.id, 1, p2),
                      ProgramTransitionPublishResult::Published);
        }
    }

    {
        PostgreSQLProgramTransitionStore v3_store(url_, pg_v3_opts());
        const auto                       res = v3_store.reencode_finished_legacy_sync(kOwner);
        EXPECT_EQ(res.status, ProgramTransitionLegacyReencodeStatus::Completed) << res.detail;
        EXPECT_EQ(res.reencoded_runs, 3U);

        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob")), 1);
        EXPECT_GE(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("segment_blob_edge")), 3);
    }

    PostgreSQLProgramTransitionStore reopened(url_, pg_v3_opts());
    for (const std::string& run_id : {"v2-r1", "v2-r2", "v2-r3"}) {
        const auto loaded = reopened.load_sync(kOwner, run_id);
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(detail::canonical_json_bytes(loaded->invocation().input), expected_canonical);
        EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, run_id));
    }
}

TEST_F(PostgresV3SharedBlobDbTest, VerifyV3RunSharedBlobsPeersOnlyWithoutHeadRunRecord) {
    {
        PostgreSQLProgramTransitionStore store(url_, pg_v3_opts());
        const auto                       parent = mv3::first_pub("par-1", mv3::parent_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, parent), ProgramTransitionPublishResult::Published);

        // Spawn child-c with a 6000B shared blob exclusively on child-c's Run stream (c_row carries no large payload).
        auto c_first = mv3::first_pub("child-c", mv3::child_grant(), 20, "par-1", 1);
        {
            auto data             = mv3::copy_run_record_data(c_first.run_record);
            data.invocation.input = make_large_object("child-run-only-blob", 6000, 'p');
            c_first.run_record    = ProgramRunRecord::create(std::move(data));
        }
        const auto c_row               = mv3::child_record("child-c", mv3::child_grant(), "par-1", 1, ProgramChildState::Dispatched);
        c_first.child_relations        = ProgramChildRelationPart{};
        c_first.child_relations->spawn = ProgramChildRelationSpawn{"par-1", 1, c_row};
        ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, c_first), ProgramTransitionPublishResult::Published);

        // Atomic child completion lets Relation(par-1) seq 2 reference Run(child-c)'s terminal_result via seg.peers.
        auto c_done                        = mv3::terminal_pub(c_first, 30);
        auto c_completed                   = c_row;
        c_completed.state                  = ProgramChildState::Completed;
        c_completed.terminal_result        = c_done.run_record.terminal_result();
        c_done.child_relations             = ProgramChildRelationPart{};
        c_done.child_relations->completion = ProgramChildRelationCompletion{"par-1", 1, std::nullopt, c_completed};
        ASSERT_EQ(store.compare_publish_sync(kOwner, c_first.journal_record.id, 1, c_done),
                  ProgramTransitionPublishResult::Published);
    }

    const auto boot = inspect_v3_schema_if_present(conn());
    ASSERT_TRUE(boot.has_value());
    PostgresV3Codec      codec(conn(), rv3::schema_data().configuration, *boot);
    PostgresLayoutSource source(conn(), codec.layout_serial(), true);

    const std::uint64_t ord_a     = query_owner_ord(conn(), kOwner);
    const std::uint64_t child_ord = query_run_ord(conn(), ord_a, "child-c");
    const std::string   ord_s     = std::to_string(ord_a);
    const std::string   child_s   = std::to_string(child_ord);

    EXPECT_GE(query_i64(conn(),
                        "SELECT COUNT(*) FROM " + pg_table("relation_segment") +
                            " WHERE owner_ordinal = $1::int8 AND peers IS NOT NULL AND octet_length(peers) > 0",
                        std::array{PgParam::text(ord_s)}),
              1);
    EXPECT_EQ(query_i64(conn(),
                        "SELECT COUNT(*) FROM " + pg_table("segment_blob_edge") + " WHERE owner_ordinal = $1::int8",
                        std::array{PgParam::text(ord_s)}),
              1);
    EXPECT_EQ(
        query_i64(
            conn(),
            "SELECT COUNT(*) FROM " + pg_table("segment_blob_edge") +
                " WHERE owner_ordinal = $1::int8 AND src_stream_kind = 1 AND src_subject_ordinal = $2::int8",
            std::array{PgParam::text(ord_s), PgParam::text(child_s)}),
        1);

    // Passing head_run_record == nullptr for "par-1" reaches Run(child-c) strictly via Relation(par-1)'s seg.peers.
    EXPECT_NO_THROW(mv3::verify_v3_run_shared_blobs(codec.read_env(false), source, kOwner, "par-1", nullptr));

    const auto bodies = query_blobs_by_owner(conn(), ord_a);
    ASSERT_EQ(bodies.size(), 1U);
    const std::string original_body = bodies[0];
    std::string       tampered_body = original_body;
    tampered_body.back() ^= 0x55;

    (void)exec_pg_params(
        conn(), "UPDATE " + pg_table("shared_blob") + " SET body = $1::bytea WHERE owner_ordinal = $2::int8",
        std::array{PgParam::binary(tampered_body), PgParam::text(ord_s)});
    EXPECT_THROW(mv3::verify_v3_run_shared_blobs(codec.read_env(false), source, kOwner, "par-1", nullptr),
                 rv3::RecordV3Error);

    (void)exec_pg_params(
        conn(), "UPDATE " + pg_table("shared_blob") + " SET body = $1::bytea WHERE owner_ordinal = $2::int8",
        std::array{PgParam::binary(original_body), PgParam::text(ord_s)});
    EXPECT_NO_THROW(mv3::verify_v3_run_shared_blobs(codec.read_env(false), source, kOwner, "par-1", nullptr));

    exec_pg(conn(), "DELETE FROM " + pg_table("segment_blob_edge"));
    try {
        mv3::verify_v3_run_shared_blobs(codec.read_env(false), source, kOwner, "par-1", nullptr);
        FAIL() << "expected StoredSegmentCorrupt when peer segment_blob_edge is deleted";
    } catch (const mv3::StoredSegmentCorrupt& err) {
        EXPECT_EQ(err.reason(), mv3::CorruptReason::NoTableRow);
    }
}

TEST_F(PostgresV3SharedBlobDbTest, BatchCommitDedupAndStaleMemoRetry) {
    const json        payload            = make_large_object("batch-and-memo", 6000, 'm');
    const std::string expected_canonical = detail::canonical_json_bytes(payload);

    // Part A: runtime batch commit deduplicates shared_blob across members and persists both edges.
    {
        PostgreSQLProgramTransitionStore batch_store(url_, pg_v3_opts());
        std::vector<ProgramPublicationCall> calls;
        calls.push_back(ProgramPublicationCall{
            std::string(kOwner), "", 1, make_run_first_pub(kOwner, "batch-r1", mv3::solo_budget(), payload),
            std::nullopt, std::nullopt});
        calls.push_back(ProgramPublicationCall{
            std::string(kOwner), "", 1, make_run_first_pub(kOwner, "batch-r2", mv3::solo_budget(), payload),
            std::nullopt, std::nullopt});

        const auto results = PostgresStoreTestAccess::try_compare_publish_batch(batch_store, calls);
        ASSERT_TRUE(results.has_value());
        ASSERT_EQ(results->size(), 2U);
        for (const auto& member : *results) {
            if (member.error) std::rethrow_exception(member.error);
            EXPECT_EQ(member.result, ProgramTransitionPublishResult::Published);
        }
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob")), 1);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("segment_blob_edge")), 2);

        for (const std::string& rid : {"batch-r1", "batch-r2"}) {
            const auto loaded = batch_store.load_sync(kOwner, rid);
            ASSERT_TRUE(loaded.has_value());
            EXPECT_EQ(detail::canonical_json_bytes(loaded->invocation().input), expected_canonical);
            EXPECT_NO_THROW(batch_store.verify_stored_history_sync(kOwner, rid));
        }
    }

    reset_all_program_tables(conn());

    // Part B: warm encode-memo re-upsert resilience, direct PostgresStage 23503 -> RetryableConflict,
    // and end-to-end write_v3 RetryableConflict retry.
    {
        PostgreSQLProgramTransitionStore memo_store(url_, pg_v3_opts());
        ASSERT_EQ(
            memo_store.compare_publish_sync(kOwner, "", 1,
                                            make_run_first_pub(kOwner, "memo-r1", mv3::solo_budget(), payload)),
            ProgramTransitionPublishResult::Published);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob")), 1);
        EXPECT_EQ(PostgresStoreTestAccess::v3_write_retries(memo_store), 0U);

        // 1. External deletion removes shared_blob while encode memo is warm; bind_plan_shared_blobs still stages
        // the blob row so memo-r2 re-upserts and publishes cleanly.
        exec_pg(conn(), "DELETE FROM " + pg_table("segment_blob_edge"));
        exec_pg(conn(), "DELETE FROM " + pg_table("shared_blob"));
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob")), 0);

        ASSERT_EQ(
            memo_store.compare_publish_sync(kOwner, "", 1,
                                            make_run_first_pub(kOwner, "memo-r2", mv3::solo_budget(), payload)),
            ProgramTransitionPublishResult::Published);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob")), 1);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("segment_blob_edge")), 1);

        const auto loaded_r2 = memo_store.load_sync(kOwner, "memo-r2");
        ASSERT_TRUE(loaded_r2.has_value());
        EXPECT_EQ(detail::canonical_json_bytes(loaded_r2->invocation().input), expected_canonical);
        EXPECT_NO_THROW(memo_store.verify_stored_history_sync(kOwner, "memo-r2"));

        // 2. Direct PostgresStage staging segment_blob_edge against a missing shared_blob fails with SQLSTATE 23503
        // -> RetryableConflict without leaving the connection in PQTRANS_INERROR.
        {
            const std::uint64_t ord_a   = query_owner_ord(conn(), kOwner);
            const std::uint64_t run_ord = query_run_ord(conn(), ord_a, "memo-r2");
            PgConnPtr           st_conn = connect_pg(url_.c_str());
            const auto          boot    = inspect_v3_schema_if_present(st_conn.get());
            ASSERT_TRUE(boot.has_value());
            PostgresV3Codec st_codec(st_conn.get(), rv3::schema_data().configuration, *boot);
            PostgresStage   stage(st_conn.get(), st_codec);
            stage.know_owner(kOwner, ord_a);
            stage.know_run(ord_a, "memo-r2", run_ord);
            const std::string missing_digest(32, '\xEE');
            stage.add_segment_blob_edge(mv3::SegmentBlobEdge{
                ord_a, rv3::StreamKind::Run, run_ord, 1, missing_digest});
            const auto commit_res = commit_postgres_stage(stage);
            EXPECT_FALSE(commit_res.ok());
            EXPECT_TRUE(commit_res.concurrent);
            EXPECT_EQ(commit_res.verdict.kind, mv3::VerdictKind::RetryableConflict);
            EXPECT_EQ(commit_res.verdict.segment, (rv3::SegmentKey{rv3::StreamKind::Run, run_ord, 1}));
            EXPECT_EQ(PQtransactionStatus(st_conn.get()), PQTRANS_IDLE);
        }

        // 3. End-to-end write_v3 RetryableConflict retry via a one-shot BEFORE INSERT trigger on segment_blob_edge.
        struct TriggerGuard {
            PGconn* c = nullptr;
            ~TriggerGuard() {
                if (!c || PQstatus(c) != CONNECTION_OK) return;
                (void)PQclear(PQexec(
                    c, ("DROP TRIGGER IF EXISTS neograph_test_sb_fail_once_trg ON " + pg_table("segment_blob_edge"))
                           .c_str()));
                (void)PQclear(PQexec(c, "DROP FUNCTION IF EXISTS neograph_test_sb_fail_once()"));
                (void)PQclear(PQexec(c, "DROP SEQUENCE IF EXISTS neograph_test_sb_retry_seq"));
            }
        } guard{conn()};

        exec_pg(conn(), "DROP TRIGGER IF EXISTS neograph_test_sb_fail_once_trg ON " + pg_table("segment_blob_edge"));
        exec_pg(conn(), "DROP FUNCTION IF EXISTS neograph_test_sb_fail_once()");
        exec_pg(conn(), "DROP SEQUENCE IF EXISTS neograph_test_sb_retry_seq");
        exec_pg(conn(), "CREATE SEQUENCE neograph_test_sb_retry_seq");
        exec_pg(conn(),
                "CREATE FUNCTION neograph_test_sb_fail_once() RETURNS trigger "
                "LANGUAGE plpgsql AS $$ "
                "BEGIN "
                "  IF nextval('neograph_test_sb_retry_seq') = 1 THEN "
                "    RAISE EXCEPTION 'simulated shared_blob FK conflict' "
                "      USING ERRCODE = '23503', "
                "            CONSTRAINT = '" +
                    std::string(schema::kSegmentBlobEdgeBlobFkName) +
                    "'; "
                    "  END IF; "
                    "  RETURN NEW; "
                    "END; "
                    "$$");
        exec_pg(conn(),
                "CREATE TRIGGER neograph_test_sb_fail_once_trg "
                "BEFORE INSERT ON " +
                    pg_table("segment_blob_edge") +
                    " FOR EACH ROW EXECUTE FUNCTION neograph_test_sb_fail_once()");

        const json retry_payload = make_large_object("retry-once", 6000, 't');
        ASSERT_EQ(
            memo_store.compare_publish_sync(kOwner, "", 1,
                                            make_run_first_pub(kOwner, "memo-r3", mv3::solo_budget(), retry_payload)),
            ProgramTransitionPublishResult::Published);
        EXPECT_GE(PostgresStoreTestAccess::v3_write_retries(memo_store), 1U);
        EXPECT_NE(PostgresStoreTestAccess::v3_last_retry_cause(memo_store).find("shared blob write conflict"),
                  std::string::npos)
            << PostgresStoreTestAccess::v3_last_retry_cause(memo_store);
        const auto loaded_r3 = memo_store.load_sync(kOwner, "memo-r3");
        ASSERT_TRUE(loaded_r3.has_value());
        EXPECT_EQ(detail::canonical_json_bytes(loaded_r3->invocation().input),
                  detail::canonical_json_bytes(retry_payload));
        EXPECT_NO_THROW(memo_store.verify_stored_history_sync(kOwner, "memo-r3"));
    }
}

TEST_F(PostgresV3SharedBlobDbTest, MultiBlobBatchUpsertColdReadAndEmbeddedNul) {
    // Choose 4096 (0x1000) and 4352 (0x1100) byte strings so each leaf exceeds shared_blob_threshold_bytes (4096) and
    // its CBOR text header contains an embedded 0x00 byte inside BYTEA body while the outer object stays inline.
    json payload      = json::object();
    payload["part_a"] = std::string(4096, 'a');
    payload["part_b"] = std::string(4352, 'b');
    const std::string expected_canonical = detail::canonical_json_bytes(payload);

    {
        PostgreSQLProgramTransitionStore store(url_, pg_v3_opts());
        ASSERT_EQ(
            store.compare_publish_sync(kOwner, "", 1,
                                       make_run_first_pub(kOwner, "multi-blob-1", mv3::solo_budget(), payload)),
            ProgramTransitionPublishResult::Published);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob")), 2);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("segment_blob_edge")), 2);
        EXPECT_EQ(query_i64(conn(), "SELECT COUNT(*) FROM " + pg_table("shared_blob") +
                                        " WHERE position(decode('00', 'hex') IN body) > 0"),
                  2);
    }

    PostgreSQLProgramTransitionStore reopened(url_, pg_v3_opts());
    const auto                       loaded = reopened.load_sync(kOwner, "multi-blob-1");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(detail::canonical_json_bytes(loaded->invocation().input), expected_canonical);
    EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, "multi-blob-1"));
}

}  // namespace
}  // namespace neograph::program::detail::postgres_v3

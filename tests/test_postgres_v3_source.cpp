#include <neograph/json.h>
#include <neograph/program/child_relation.h>
#include <neograph/program/event.h>
#include <neograph/program/journal.h>
#include <neograph/program/lineage.h>
#include <neograph/program/run_record.h>
#include <neograph/program/postgres_transition_store.h>
#include <neograph/program/transition_store.h>

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "postgres_pipeline.h"
#include "postgres_v3_error.h"
#include "postgres_v3_source.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "record_v3_stream.h"
#include "transition_validator.h"

#include <gtest/gtest.h>
#include <libpq-fe.h>
#include <postgres_v3_schema_generated.h>
#include <postgres_v3_schema_test_generated.h>

#ifndef _WIN32
#include <sys/mman.h>
#include <sys/socket.h>
#endif

#include <atomic>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::detail {
/// Reaches the bind-length check of a parameter without building a gigabyte of bytes.
struct PgParamTestAccess {
    static PgParam binary_of(const char* data, std::size_t size) {
        PgParam::require_bind_length(size, "binary");
        return PgParam(data, static_cast<int>(size), PgWireFormat::Binary, false);
    }
};
}  // namespace neograph::program::detail

namespace neograph::program::detail::postgres_v3 {
namespace {

namespace mv3 = neograph::program::detail::memory_v3;
namespace rv3 = neograph::program::detail::record_v3;

struct PgConnCloser {
    void operator()(PGconn* conn) const noexcept {
        if (conn) PQfinish(conn);
    }
};
using PgConnPtr = std::unique_ptr<PGconn, PgConnCloser>;

struct PgResultCloser {
    void operator()(PGresult* res) const noexcept {
        if (res) PQclear(res);
    }
};
using PgResultPtr = std::unique_ptr<PGresult, PgResultCloser>;

PgConnPtr connect_pg(const char* url) {
    PgConnPtr conn(PQconnectdb(url));
    if (!conn || PQstatus(conn.get()) != CONNECTION_OK) {
        const char* msg = conn ? PQerrorMessage(conn.get()) : "null PGconn";
        throw std::runtime_error(std::string("PostgreSQL connection failed: ") + (msg ? msg : ""));
    }
    return conn;
}

PgResultPtr exec_pg(PGconn* conn, std::string_view sql) {
    const std::string copy(sql);
    PgResultPtr       res(PQexec(conn, copy.c_str()));
    if (!res) throw std::runtime_error(PQerrorMessage(conn));
    const auto status = PQresultStatus(res.get());
    if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
        throw std::runtime_error(PQresultErrorMessage(res.get()));
    }
    return res;
}

PgResultPtr exec_pg_raw(PGconn* conn, std::string_view sql, const std::vector<const char*>& values,
                        const std::vector<int>& lengths, const std::vector<int>& formats, int result_format = 0) {
    const std::string copy(sql);
    PgResultPtr       res(PQexecParams(
        conn, copy.c_str(), static_cast<int>(values.size()), nullptr, values.empty() ? nullptr : values.data(),
        lengths.empty() ? nullptr : lengths.data(), formats.empty() ? nullptr : formats.data(), result_format));
    if (!res) throw std::runtime_error(PQerrorMessage(conn));
    const auto status = PQresultStatus(res.get());
    if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
        throw std::runtime_error(PQresultErrorMessage(res.get()));
    }
    return res;
}

void require_test_database(PGconn* conn) {
    const auto db_res = exec_pg(conn, "SELECT current_database()");
    ASSERT_EQ(PQntuples(db_res.get()), 1);
    const std::string db_name(PQgetvalue(db_res.get(), 0, 0),
                              static_cast<std::size_t>(PQgetlength(db_res.get(), 0, 0)));
    if (db_name != "neograph_test") {
        throw std::runtime_error("PostgreSQL v3 source tests require neograph_test; got " + db_name);
    }
}

void reset_all_program_tables(PGconn* conn) {
    require_test_database(conn);
    for (const auto drop_sql : schema::kDropTableStatements) {
        exec_pg(conn, drop_sql);
    }
    exec_pg(conn, "DROP TABLE IF EXISTS " + std::string(schema::kCasGuardTableName) + ";");
    for (auto it = schema::kLegacyV2Tables.rbegin(); it != schema::kLegacyV2Tables.rend(); ++it) {
        exec_pg(conn, "DROP TABLE IF EXISTS " + std::string(*it) + ";");
    }
    exec_pg(conn, schema::kDropV2V3StreamGuardFunctionSql);
    exec_pg(conn, schema::kDropV2WriteGuardFunctionSql);
}

std::string cell_bytes(PGresult* res, int row, int col) {
    return std::string(PQgetvalue(res, row, col), static_cast<std::size_t>(PQgetlength(res, row, col)));
}

void insert_owner_row(PGconn* conn, std::int64_t ordinal, std::string_view scope) {
    const std::string        ord_s = std::to_string(ordinal);
    const std::string        scp_s(scope);
    const std::vector<const char*> vals{ord_s.c_str(), scp_s.c_str()};
    (void)exec_pg_raw(conn, schema_test::kInsertOwnerExplicitSql, vals, {}, {});
}

void insert_lineage_row(PGconn* conn, std::int64_t ordinal, std::int64_t owner_ordinal, std::string_view lineage_id) {
    const std::string        ord_s   = std::to_string(ordinal);
    const std::string        owner_s = std::to_string(owner_ordinal);
    const std::string        lin_s(lineage_id);
    const std::vector<const char*> vals{ord_s.c_str(), owner_s.c_str(), lin_s.c_str()};
    (void)exec_pg_raw(conn, schema_test::kInsertLineageExplicitSql, vals, {}, {});
}

void insert_run_row(PGconn* conn, std::int64_t ordinal, std::int64_t owner_ordinal, std::string_view run_id,
                    std::optional<std::int64_t> lineage_ordinal) {
    const std::string        ord_s   = std::to_string(ordinal);
    const std::string        owner_s = std::to_string(owner_ordinal);
    const std::string        run_s(run_id);
    const std::string        lin_s   = lineage_ordinal ? std::to_string(*lineage_ordinal) : std::string{};
    const std::vector<const char*> vals{ord_s.c_str(), owner_s.c_str(), run_s.c_str(),
                                        lineage_ordinal ? lin_s.c_str() : nullptr};
    (void)exec_pg_raw(conn, schema_test::kInsertRunExplicitSql, vals, {}, {});
}

void insert_run_segment_raw(PGconn* conn, std::int64_t owner_ordinal, std::int64_t run_ordinal, std::int64_t sequence,
                            const std::string& header, const std::string& body,
                            const std::optional<std::string>& peers) {
    const std::string owner_s = std::to_string(owner_ordinal);
    const std::string run_s   = std::to_string(run_ordinal);
    const std::string seq_s   = std::to_string(sequence);
    const std::vector<const char*> vals{owner_s.c_str(),
                                        run_s.c_str(),
                                        seq_s.c_str(),
                                        header.empty() ? "" : header.data(),
                                        body.empty() ? "" : body.data(),
                                        peers ? (peers->empty() ? "" : peers->data()) : nullptr};
    const std::vector<int> lens{0,
                                0,
                                0,
                                static_cast<int>(header.size()),
                                static_cast<int>(body.size()),
                                peers ? static_cast<int>(peers->size()) : 0};
    const std::vector<int> fmts{0, 0, 0, 1, 1, 1};
    (void)exec_pg_raw(conn, schema::kInsertRunSegmentSql, vals, lens, fmts, 0);
}

void insert_lineage_segment_raw(PGconn* conn, std::int64_t owner_ordinal, std::int64_t lineage_ordinal,
                                std::int64_t sequence, std::optional<std::int64_t> generation_ordinal,
                                const std::string& header, const std::string& body,
                                const std::optional<std::string>& peers) {
    const std::string owner_s = std::to_string(owner_ordinal);
    const std::string lin_s   = std::to_string(lineage_ordinal);
    const std::string seq_s   = std::to_string(sequence);
    const std::string gen_s   = generation_ordinal ? std::to_string(*generation_ordinal) : std::string{};
    const std::vector<const char*> vals{owner_s.c_str(),
                                        lin_s.c_str(),
                                        seq_s.c_str(),
                                        generation_ordinal ? gen_s.c_str() : nullptr,
                                        header.empty() ? "" : header.data(),
                                        body.empty() ? "" : body.data(),
                                        peers ? (peers->empty() ? "" : peers->data()) : nullptr};
    const std::vector<int> lens{0,
                                0,
                                0,
                                0,
                                static_cast<int>(header.size()),
                                static_cast<int>(body.size()),
                                peers ? static_cast<int>(peers->size()) : 0};
    const std::vector<int> fmts{0, 0, 0, 0, 1, 1, 1};
    (void)exec_pg_raw(conn, schema::kInsertLineageSegmentSql, vals, lens, fmts, 0);
}

void insert_relation_segment_raw(PGconn* conn, std::int64_t owner_ordinal, std::int64_t parent_run_ordinal,
                                 std::int64_t sequence, std::optional<std::int64_t> child_run_ordinal,
                                 const std::string& header, const std::string& body,
                                 const std::optional<std::string>& peers) {
    const std::string owner_s  = std::to_string(owner_ordinal);
    const std::string parent_s = std::to_string(parent_run_ordinal);
    const std::string seq_s    = std::to_string(sequence);
    const std::string child_s  = child_run_ordinal ? std::to_string(*child_run_ordinal) : std::string{};
    const std::vector<const char*> vals{owner_s.c_str(),
                                        parent_s.c_str(),
                                        seq_s.c_str(),
                                        child_run_ordinal ? child_s.c_str() : nullptr,
                                        header.empty() ? "" : header.data(),
                                        body.empty() ? "" : body.data(),
                                        peers ? (peers->empty() ? "" : peers->data()) : nullptr};
    const std::vector<int> lens{0,
                                0,
                                0,
                                0,
                                static_cast<int>(header.size()),
                                static_cast<int>(body.size()),
                                peers ? static_cast<int>(peers->size()) : 0};
    const std::vector<int> fmts{0, 0, 0, 0, 1, 1, 1};
    (void)exec_pg_raw(conn, schema::kInsertRelationSegmentSql, vals, lens, fmts, 0);
}

std::string hex_digest(char fill) {
    return "sha256:" + std::string(64, fill);
}

RunBudget parent_budget() {
    return {100000, 1000, 1000, 4, 100, 100, 4, 3, 8};
}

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

ProgramTransitionPublication make_first_pub(std::string_view owner_scope, const std::string& run_id,
                                            std::int64_t time) {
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

    const auto  lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto        generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms()});
    auto        lineage = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(), run.journal_head(),
        journal.remaining_budget, journal.inflight_reservation, std::nullopt, run.created_at_ms(), run.updated_at_ms()});
    ProgramTransitionPublication pub{std::move(run), std::move(journal),
                                     {make_event(run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{granted}, time)},
                                     {}};
    pub.run_generation = std::move(generation);
    pub.run_lineage    = std::move(lineage);
    return pub;
}

class PostgresV3SourceDbTest : public ::testing::Test {
protected:
    void SetUp() override {
        const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
        if (!url || !*url) {
            GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL is not set";
        }
        conn_ = connect_pg(url);
        reset_all_program_tables(conn_.get());
    }

    void TearDown() override {
        if (conn_ && PQstatus(conn_.get()) == CONNECTION_OK) {
            reset_all_program_tables(conn_.get());
        }
    }

    PGconn* conn() const noexcept { return conn_.get(); }

    PgConnPtr conn_;
};

TEST_F(PostgresV3SourceDbTest, PgPipelinePreservesTextDefaultAndSupportsBinaryParamsBinaryResultsAndSyncCounting) {
    ASSERT_TRUE(detail::pipeline_mode_supported());
    (void)ensure_v3_schema(conn());
    insert_owner_row(conn(), 1, "owner-pipe");
    insert_lineage_row(conn(), 10, 1, "lin-pipe");
    insert_run_row(conn(), 20, 1, "run-pipe", 10);

    const auto wire_start = detail::wire_counters_of(conn());

    // Text-default path remains unchanged and counts one sync per pipeline batch.
    {
        detail::PgPipeline pipeline(conn());
        const std::string  scope_param = "owner-pipe";
        const std::string  run_ordinal_param = "20";
        pipeline.send(schema::kSelectOwnerOrdinalByScopeSql,
                      std::array<detail::PgParam, 1>{detail::PgParam::text(scope_param)});
        pipeline.send(schema::kSelectRunOwnerByOrdinalSql,
                      std::array<detail::PgParam, 1>{detail::PgParam::text(run_ordinal_param)});
        EXPECT_EQ(pipeline.queued(), 2u);
        const auto results = pipeline.finish();
        EXPECT_EQ(pipeline.syncs_sent(), 1u);
        EXPECT_EQ((detail::wire_counters_of(conn()) - wire_start).pipeline_syncs, 1u);
        ASSERT_EQ(results.size(), 2u);
        ASSERT_EQ(PQresultStatus(results[0].get()), PGRES_TUPLES_OK);
        ASSERT_EQ(PQresultStatus(results[1].get()), PGRES_TUPLES_OK);
        EXPECT_EQ(PQfformat(results[0].get(), 0), 0);
        EXPECT_EQ(PQfformat(results[1].get(), 0), 0);
        EXPECT_EQ(cell_bytes(results[0].get(), 0, 0), "1");
        EXPECT_EQ(cell_bytes(results[1].get(), 0, 0), "1");
    }

    // Raw binary bytes with NUL, high-bit, and empty payloads plus NULL peers via PgParam.
    const std::string hdr1("\x01\x00\xff\x80hdr", 7);
    const std::string body1("\x00\xfe\x00""body\xff", 9);
    const std::string hdr2("\x02\x00\x7f", 3);
    const std::string body2;  // empty non-null BYTEA
    const std::string peers2("\x83\x01\x00\xff", 4);
    const std::string p_1 = "1";
    const std::string p_2 = "2";
    const std::string p_3 = "3";
    const std::string p_20 = "20";

    {
        std::atomic<std::uint64_t> explicit_syncs{0};
        detail::PgPipeline         pipeline(conn(), nullptr, &explicit_syncs);
        const std::string          select_sql =
            "SELECT header, body, peers FROM " + std::string(schema::kTablePrefix) +
            "run_segment WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8 ORDER BY sequence ASC";

        pipeline.send(schema::kInsertRunSegmentSql,
                      std::vector<detail::PgParam>{
                          detail::PgParam::text(p_1),
                          detail::PgParam::text(p_20),
                          detail::PgParam::text(p_1),
                          detail::PgParam::binary(hdr1),
                          detail::PgParam::binary(body1),
                          detail::PgParam::null(detail::PgWireFormat::Binary),
                      });
        pipeline.send(schema::kInsertRunSegmentSql,
                      std::vector<detail::PgParam>{
                          detail::PgParam::text(p_1),
                          detail::PgParam::text(p_20),
                          detail::PgParam::text(p_2),
                          detail::PgParam::binary(hdr2),
                          detail::PgParam::binary(body2),
                          detail::PgParam::binary(peers2),
                      });
        pipeline.send(select_sql,
                      std::vector<detail::PgParam>{detail::PgParam::text(p_1), detail::PgParam::text(p_20)},
                      detail::PgWireFormat::Binary);

        EXPECT_EQ(pipeline.queued(), 3u);
        const auto results = pipeline.finish();
        EXPECT_EQ(pipeline.syncs_sent(), 1u);
        EXPECT_EQ(explicit_syncs.load(), 1u);
        // The connection has counted both flushes: the first block's and this one.
        EXPECT_EQ((detail::wire_counters_of(conn()) - wire_start).pipeline_syncs, 2u);

        ASSERT_EQ(results.size(), 3u);
        EXPECT_EQ(PQresultStatus(results[0].get()), PGRES_COMMAND_OK);
        EXPECT_EQ(PQresultStatus(results[1].get()), PGRES_COMMAND_OK);
        ASSERT_EQ(PQresultStatus(results[2].get()), PGRES_TUPLES_OK);
        ASSERT_EQ(PQntuples(results[2].get()), 2);
        EXPECT_EQ(PQfformat(results[2].get(), 0), 1);
        EXPECT_EQ(PQfformat(results[2].get(), 1), 1);
        EXPECT_EQ(PQfformat(results[2].get(), 2), 1);

        EXPECT_EQ(cell_bytes(results[2].get(), 0, 0), hdr1);
        EXPECT_EQ(cell_bytes(results[2].get(), 0, 1), body1);
        EXPECT_NE(PQgetisnull(results[2].get(), 0, 2), 0);

        EXPECT_EQ(cell_bytes(results[2].get(), 1, 0), hdr2);
        EXPECT_EQ(PQgetisnull(results[2].get(), 1, 1), 0);
        EXPECT_EQ(cell_bytes(results[2].get(), 1, 1), body2);
        EXPECT_EQ(PQgetisnull(results[2].get(), 1, 2), 0);
        EXPECT_EQ(cell_bytes(results[2].get(), 1, 2), peers2);
    }

    // Binary parameters that carry high-bit and zero bytes, and a NULL peers column, with a Binary result format.
    {
        std::atomic<std::uint64_t> explicit_syncs{0};
        detail::PgPipeline         pipeline(conn(), nullptr, &explicit_syncs);
        const std::string          hdr3("\x03\x00\xaa\xbb", 4);
        const std::string          body3("\xff\x00\xee", 3);
        const std::string          select_sql =
            "SELECT header, body FROM " + std::string(schema::kTablePrefix) +
            "run_segment WHERE owner_ordinal = $1::int8 AND run_ordinal = $2::int8 AND sequence = $3::int8";
        pipeline.send(schema::kInsertRunSegmentSql,
                      std::array<detail::PgParam, 6>{detail::PgParam::text(p_1), detail::PgParam::text(p_20),
                                                     detail::PgParam::text(p_3), detail::PgParam::binary(hdr3),
                                                     detail::PgParam::binary(body3),
                                                     detail::PgParam::null(detail::PgWireFormat::Binary)});
        pipeline.send(select_sql,
                      std::array<detail::PgParam, 3>{detail::PgParam::text(p_1), detail::PgParam::text(p_20),
                                                     detail::PgParam::text(p_3)},
                      detail::PgWireFormat::Binary);

        const auto results = pipeline.finish();
        EXPECT_EQ(pipeline.syncs_sent(), 1u);
        EXPECT_EQ(explicit_syncs.load(), 1u);
        ASSERT_EQ(results.size(), 2u);
        EXPECT_EQ(PQresultStatus(results[0].get()), PGRES_COMMAND_OK);
        ASSERT_EQ(PQresultStatus(results[1].get()), PGRES_TUPLES_OK);
        ASSERT_EQ(PQntuples(results[1].get()), 1);
        EXPECT_EQ(PQfformat(results[1].get(), 0), 1);
        EXPECT_EQ(PQfformat(results[1].get(), 1), 1);
        EXPECT_EQ(cell_bytes(results[1].get(), 0, 0), hdr3);
        EXPECT_EQ(cell_bytes(results[1].get(), 0, 1), body3);
    }

}

TEST_F(PostgresV3SourceDbTest, BatchedFetchReturnsAskedOrderAndNulloptAcrossStreamsInOneStatementAndOneSync) {
    (void)ensure_v3_schema(conn());
    insert_owner_row(conn(), 1, "owner-a");
    insert_owner_row(conn(), 2, "owner-b");
    insert_lineage_row(conn(), 10, 1, "lin-a");
    insert_lineage_row(conn(), 11, 2, "lin-b");
    insert_run_row(conn(), 20, 1, "run-parent", 10);
    insert_run_row(conn(), 21, 1, "run-child", 10);
    insert_run_row(conn(), 22, 2, "run-other", 11);

    const std::string h_r1("hdr-run-1\0x\xff", 12);
    const std::string b_r1("body-run-1\0z", 12);
    const std::string h_r2("hdr-run-2", 9);
    const std::string b_r2("body\0run\0""2", 10);
    const std::string peers2("peers\0r2\x80", 9);
    const std::string h_l1("hdr-lin-1\xff", 10);
    const std::string b_l1("body-lin-1", 10);
    const std::string peers_l("lineage\0peers", 13);
    const std::string h_rel1("hdr-rel-1", 9);
    const std::string b_rel1("body-rel-1", 10);
    const std::string h_rel2("hdr-rel-2\x00", 10);
    const std::string b_rel2;  // empty body
    const std::string p_rel2("peers-rel-2\xff", 12);

    insert_run_segment_raw(conn(), 1, 20, 1, h_r1, b_r1, std::nullopt);
    insert_run_segment_raw(conn(), 1, 20, 2, h_r2, b_r2, peers2);
    insert_run_segment_raw(conn(), 2, 22, 1, "other-hdr", "other-body", std::nullopt);
    insert_lineage_segment_raw(conn(), 1, 10, 1, 1, h_l1, b_l1, peers_l);
    insert_relation_segment_raw(conn(), 1, 20, 1, 21, h_rel1, b_rel1, std::nullopt);
    insert_relation_segment_raw(conn(), 1, 20, 2, 21, h_rel2, b_rel2, p_rel2);

    PostgresSegmentSource source(conn(), 1, /*use_pipeline=*/true);

    EXPECT_TRUE(source.fetch({}).empty());
    EXPECT_EQ(source.statements_sent(), 0u);
    EXPECT_EQ(source.pipeline_syncs_sent(), 0u);

    const std::vector<rv3::SegmentKey> batch1 = {
        {rv3::StreamKind::Run, 20, 99},
        {rv3::StreamKind::Lineage, 10, 1},
        {rv3::StreamKind::Relation, 20, 2},
        {rv3::StreamKind::Run, 20, 2},
        {rv3::StreamKind::Relation, 20, 99},
        {rv3::StreamKind::Run, 20, 1},
        {rv3::StreamKind::Run, 20, 1},
        {rv3::StreamKind::Run, 22, 1},
        {rv3::StreamKind::Run, std::numeric_limits<std::uint64_t>::max(), 1},
        {rv3::StreamKind::Lineage, 10, std::numeric_limits<std::uint64_t>::max()},
    };
    const auto ans1 = source.fetch(batch1);
    EXPECT_EQ(source.statements_sent(), 1u);
    EXPECT_EQ(source.pipeline_syncs_sent(), 1u);
    ASSERT_EQ(ans1.size(), batch1.size());

    EXPECT_FALSE(ans1[0].has_value());

    ASSERT_TRUE(ans1[1].has_value());
    EXPECT_EQ(ans1[1]->key, batch1[1]);
    EXPECT_EQ(ans1[1]->segment.header, h_l1);
    EXPECT_EQ(ans1[1]->segment.body, b_l1);
    EXPECT_EQ(ans1[1]->peers, peers_l);

    ASSERT_TRUE(ans1[2].has_value());
    EXPECT_EQ(ans1[2]->key, batch1[2]);
    EXPECT_EQ(ans1[2]->segment.header, h_rel2);
    EXPECT_EQ(ans1[2]->segment.body, b_rel2);
    EXPECT_EQ(ans1[2]->peers, p_rel2);

    ASSERT_TRUE(ans1[3].has_value());
    EXPECT_EQ(ans1[3]->key, batch1[3]);
    EXPECT_EQ(ans1[3]->segment.header, h_r2);
    EXPECT_EQ(ans1[3]->segment.body, b_r2);
    EXPECT_EQ(ans1[3]->peers, peers2);

    EXPECT_FALSE(ans1[4].has_value());

    ASSERT_TRUE(ans1[5].has_value());
    EXPECT_EQ(ans1[5]->key, batch1[5]);
    EXPECT_EQ(ans1[5]->segment.header, h_r1);
    EXPECT_EQ(ans1[5]->segment.body, b_r1);
    EXPECT_FALSE(ans1[5]->peers.has_value());

    ASSERT_TRUE(ans1[6].has_value());
    EXPECT_EQ(ans1[6]->key, batch1[6]);
    EXPECT_EQ(ans1[6]->segment.header, h_r1);
    EXPECT_EQ(ans1[6]->segment.body, b_r1);
    EXPECT_FALSE(ans1[6]->peers.has_value());

    EXPECT_FALSE(ans1[7].has_value());
    EXPECT_FALSE(ans1[8].has_value());
    EXPECT_FALSE(ans1[9].has_value());

    const std::vector<rv3::SegmentKey> batch2 = {
        {rv3::StreamKind::Relation, 20, 1},
        {rv3::StreamKind::Lineage, 999, 1},
    };
    const auto ans2 = source.fetch(batch2);
    EXPECT_EQ(source.statements_sent(), 2u);
    EXPECT_EQ(source.pipeline_syncs_sent(), 2u);
    ASSERT_EQ(ans2.size(), batch2.size());
    ASSERT_TRUE(ans2[0].has_value());
    EXPECT_EQ(ans2[0]->key, batch2[0]);
    EXPECT_EQ(ans2[0]->segment.header, h_rel1);
    EXPECT_EQ(ans2[0]->segment.body, b_rel1);
    EXPECT_FALSE(ans2[0]->peers.has_value());
    EXPECT_FALSE(ans2[1].has_value());
}

TEST_F(PostgresV3SourceDbTest, NonPipelinedFetchReturnsIdenticalBytesWithZeroPipelineSyncs) {
    (void)ensure_v3_schema(conn());
    insert_owner_row(conn(), 1, "owner-np");
    insert_lineage_row(conn(), 10, 1, "lin-np");
    insert_run_row(conn(), 20, 1, "run-np", 10);

    const std::string h_r("\x00\x01\xffrun", 6);
    const std::string b_r("\xff\x00\x7f\x80", 4);
    const std::string p_r("\x02\x00peers", 7);
    const std::string h_l("\x05lin\x00", 5);
    const std::string b_l("body-lin", 8);

    insert_run_segment_raw(conn(), 1, 20, 1, h_r, b_r, p_r);
    insert_lineage_segment_raw(conn(), 1, 10, 1, 1, h_l, b_l, std::nullopt);

    const std::vector<rv3::SegmentKey> keys = {
        {rv3::StreamKind::Lineage, 10, 1},
        {rv3::StreamKind::Run, 20, 1},
        {rv3::StreamKind::Relation, 20, 1},
    };

    PostgresSegmentSource pipelined(conn(), 1, /*use_pipeline=*/true);
    PostgresSegmentSource sequential(conn(), 1, /*use_pipeline=*/false);

    EXPECT_TRUE(sequential.fetch({}).empty());
    EXPECT_EQ(sequential.statements_sent(), 0u);
    EXPECT_EQ(sequential.pipeline_syncs_sent(), 0u);

    const auto p_res = pipelined.fetch(keys);
    const auto s_res = sequential.fetch(keys);
    EXPECT_EQ(pipelined.statements_sent(), 1u);
    EXPECT_EQ(pipelined.pipeline_syncs_sent(), 1u);
    EXPECT_EQ(sequential.statements_sent(), 1u);
    EXPECT_EQ(sequential.pipeline_syncs_sent(), 0u);

    ASSERT_EQ(s_res.size(), p_res.size());
    for (std::size_t i = 0; i < p_res.size(); ++i) {
        ASSERT_EQ(s_res[i].has_value(), p_res[i].has_value());
        if (p_res[i]) {
            EXPECT_EQ(s_res[i]->key, p_res[i]->key);
            EXPECT_EQ(s_res[i]->segment, p_res[i]->segment);
            EXPECT_EQ(s_res[i]->peers, p_res[i]->peers);
        }
    }
}

TEST_F(PostgresV3SourceDbTest, RefusesNullConnectionCoreThreadAndInvalidStreamKindsWithoutSendingQueries) {
    (void)ensure_v3_schema(conn());
    EXPECT_THROW((void)PostgresSegmentSource(nullptr, 1), std::invalid_argument);

    PostgresSegmentSource source(conn(), 1, /*use_pipeline=*/true);

    const std::vector<rv3::SegmentKey> core_keys = {
        {rv3::StreamKind::Run, 20, 1},
        {rv3::StreamKind::CoreThread, 1, 1},
    };
    EXPECT_THROW((void)source.fetch(core_keys), std::invalid_argument);
    EXPECT_EQ(source.statements_sent(), 0u);
    EXPECT_EQ(source.pipeline_syncs_sent(), 0u);

    const std::vector<rv3::SegmentKey> bad_keys = {
        {static_cast<rv3::StreamKind>(250), 1, 1},
    };
    EXPECT_THROW((void)source.fetch(bad_keys), std::invalid_argument);
    EXPECT_EQ(source.statements_sent(), 0u);
    EXPECT_EQ(source.pipeline_syncs_sent(), 0u);

    // Non-positive owner ordinal cleanly returns misses without failing SQL constraints.
    PostgresSegmentSource non_positive_owner(conn(), 0, /*use_pipeline=*/false);
    const auto            misses = non_positive_owner.fetch(
        std::vector<rv3::SegmentKey>{{rv3::StreamKind::Run, 20, 1}});
    ASSERT_EQ(misses.size(), 1u);
    EXPECT_FALSE(misses[0].has_value());
}

TEST_F(PostgresV3SourceDbTest, RealEncodedSegmentsAndTransactionPeersRoundTripThroughAssemblePointRead) {
    (void)ensure_v3_schema(conn());

    const mv3::MemoryV3Codec codec(rv3::schema_data().configuration, mv3::KeptScopeOptions{0});
    mv3::MemoryV3Layout      layout(mv3::LayoutOptions{4});

    const auto pub1 = make_first_pub("owner-rt", "run-rt", 100);
    const auto req_bytes =
        transition::prepare_transition("owner-rt", {}, 1, pub1, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(req_bytes.has_value());
    const transition::TransitionRequest req1{"owner-rt", {}, 1, pub1, *req_bytes, nullptr, nullptr, nullptr, nullptr,
                                             true};
    transition::TransitionPlan          tx1;
    tx1.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
    const mv3::PublicationWrite write1{req1, tx1, std::nullopt, std::nullopt};
    {
        auto stage = layout.begin_stage();
        auto plan  = codec.plan_publication(stage, layout, write1);
        mv3::MemoryV3Codec::apply_write_plan(stage, plan);
        ASSERT_TRUE(stage.check().ok());
        ASSERT_TRUE(stage.commit());
    }

    const auto owner_ord   = layout.find_owner("owner-rt");
    const auto lineage_ord = owner_ord ? layout.find_lineage(*owner_ord, pub1.run_lineage->lineage_id()) : std::nullopt;
    const auto run_ord     = owner_ord ? layout.find_run(*owner_ord, pub1.run_record.run_id()) : std::nullopt;
    ASSERT_TRUE(owner_ord.has_value());
    ASSERT_TRUE(lineage_ord.has_value());
    ASSERT_TRUE(run_ord.has_value());

    const auto snapshot = layout.capture({
        mv3::StreamId{rv3::StreamKind::Lineage, *lineage_ord},
        mv3::StreamId{rv3::StreamKind::Run, *run_ord},
    });
    mv3::StreamSnapshotSource snap_source = snapshot;
    const rv3::SegmentKey lin_key{rv3::StreamKind::Lineage, *lineage_ord, 1};
    const rv3::SegmentKey run_key{rv3::StreamKind::Run, *run_ord, 1};
    const auto            mem_segments = snap_source.fetch(std::vector<rv3::SegmentKey>{lin_key, run_key});
    ASSERT_EQ(mem_segments.size(), 2u);
    ASSERT_TRUE(mem_segments[0].has_value());
    ASSERT_TRUE(mem_segments[1].has_value());
    ASSERT_TRUE(mem_segments[1]->peers.has_value());

    insert_owner_row(conn(), static_cast<std::int64_t>(*owner_ord), "owner-rt");
    insert_lineage_row(conn(), static_cast<std::int64_t>(*lineage_ord), static_cast<std::int64_t>(*owner_ord),
                       pub1.run_lineage->lineage_id());
    insert_run_row(conn(), static_cast<std::int64_t>(*run_ord), static_cast<std::int64_t>(*owner_ord),
                   pub1.run_record.run_id(), static_cast<std::int64_t>(*lineage_ord));

    insert_lineage_segment_raw(conn(), static_cast<std::int64_t>(*owner_ord),
                               static_cast<std::int64_t>(*lineage_ord), 1, 1, mem_segments[0]->segment.header,
                               mem_segments[0]->segment.body, mem_segments[0]->peers);
    insert_run_segment_raw(conn(), static_cast<std::int64_t>(*owner_ord), static_cast<std::int64_t>(*run_ord), 1,
                           mem_segments[1]->segment.header, mem_segments[1]->segment.body, mem_segments[1]->peers);

    PostgresSegmentSource pg_source(conn(), static_cast<std::int64_t>(*owner_ord), /*use_pipeline=*/true);
    const rv3::StreamReadEnv env(codec.profiles(), codec.rules());
    const rv3::PointRead     point_read = rv3::assemble_point_read(env, pg_source, run_key);

    EXPECT_EQ(point_read.peers,
              (std::vector<rv3::TransactionPeer>{rv3::TransactionPeer{rv3::StreamKind::Lineage, *lineage_ord, 1}}));
    rv3::TransactionDecoder copy_dec = point_read.decoder;
    const auto              rebuilt  = copy_dec.rebuild_segment(point_read.target);
    EXPECT_FALSE(rebuilt.empty());
    EXPECT_GE(pg_source.statements_sent(), 2u);
    EXPECT_EQ(pg_source.pipeline_syncs_sent(), pg_source.statements_sent());
}

TEST_F(PostgresV3SourceDbTest, NamedPgParamFactoriesBindNonNullValuesAndRefuseEmbeddedZeroBytesInText) {
    const std::string with_nul("run-1\0x", 7);
    try {
        (void)detail::PgParam::text(with_nul);
        FAIL() << "Expected PgParamError(EmbeddedZeroByte)";
    } catch (const detail::PgParamError& err) {
        EXPECT_EQ(err.reason(), detail::PgParamErrorReason::EmbeddedZeroByte);
    }

    const std::string bin_with_nul("a\0b", 3);
    const auto        bin_nul_len = detail::exec_params_formatted(
        conn(), "SELECT octet_length($1::bytea)",
        std::array<detail::PgParam, 1>{detail::PgParam::binary(bin_with_nul)});
    ASSERT_NE(bin_nul_len, nullptr);
    ASSERT_EQ(PQresultStatus(bin_nul_len.get()), PGRES_TUPLES_OK);
    EXPECT_EQ(cell_bytes(bin_nul_len.get(), 0, 0), "3");

    const auto bin_nul_bytes = detail::exec_params_formatted(
        conn(), "SELECT $1::bytea",
        std::array<detail::PgParam, 1>{detail::PgParam::binary(bin_with_nul)},
        detail::PgWireFormat::Binary);
    ASSERT_NE(bin_nul_bytes, nullptr);
    ASSERT_EQ(PQresultStatus(bin_nul_bytes.get()), PGRES_TUPLES_OK);
    EXPECT_EQ(cell_bytes(bin_nul_bytes.get(), 0, 0), bin_with_nul);

    const std::string one_byte("a");
    const std::string no_bytes;
    const auto bin_non_empty = detail::exec_params_formatted(
        conn(), "SELECT $1::bytea IS NULL, octet_length($1::bytea)",
        std::array<detail::PgParam, 1>{detail::PgParam::binary(one_byte)});
    ASSERT_NE(bin_non_empty, nullptr);
    ASSERT_EQ(PQresultStatus(bin_non_empty.get()), PGRES_TUPLES_OK);
    EXPECT_EQ(cell_bytes(bin_non_empty.get(), 0, 0), "f");
    EXPECT_EQ(cell_bytes(bin_non_empty.get(), 0, 1), "1");

    const auto bin_empty = detail::exec_params_formatted(
        conn(), "SELECT $1::bytea IS NULL, octet_length($1::bytea)",
        std::array<detail::PgParam, 1>{detail::PgParam::binary(no_bytes)});
    ASSERT_NE(bin_empty, nullptr);
    ASSERT_EQ(PQresultStatus(bin_empty.get()), PGRES_TUPLES_OK);
    EXPECT_EQ(cell_bytes(bin_empty.get(), 0, 0), "f");
    EXPECT_EQ(cell_bytes(bin_empty.get(), 0, 1), "0");

    const std::string text_val = "owner-a";
    const auto        txt_res  = detail::exec_params_formatted(
        conn(), "SELECT $1::text IS NULL, char_length($1::text)",
        std::array<detail::PgParam, 1>{detail::PgParam::text(text_val)});
    ASSERT_NE(txt_res, nullptr);
    ASSERT_EQ(PQresultStatus(txt_res.get()), PGRES_TUPLES_OK);
    EXPECT_EQ(cell_bytes(txt_res.get(), 0, 0), "f");
    EXPECT_EQ(cell_bytes(txt_res.get(), 0, 1), "7");

    const auto null_res = detail::exec_params_formatted(
        conn(), "SELECT $1::bytea IS NULL",
        std::array<detail::PgParam, 1>{detail::PgParam::null(detail::PgWireFormat::Binary)});
    ASSERT_NE(null_res, nullptr);
    ASSERT_EQ(PQresultStatus(null_res.get()), PGRES_TUPLES_OK);
    EXPECT_EQ(cell_bytes(null_res.get(), 0, 0), "t");
}

#ifdef LIBPQ_HAS_PIPELINING
void expect_clean_idle_blocking_connection(PGconn* connection) {
    ASSERT_NE(connection, nullptr);
    EXPECT_EQ(PQstatus(connection), CONNECTION_OK);
    EXPECT_EQ(PQtransactionStatus(connection), PQTRANS_IDLE);
    EXPECT_EQ(PQpipelineStatus(connection), PQ_PIPELINE_OFF);
    EXPECT_EQ(PQisnonblocking(connection), 0);
}
#endif

TEST_F(PostgresV3SourceDbTest, PgPipelineLeavesConnectionUsableAfterScopeExitOrThrowBeforeQueueing) {
#ifndef LIBPQ_HAS_PIPELINING
    GTEST_SKIP() << "libpq built without pipeline mode";
#else
    ASSERT_TRUE(detail::pipeline_mode_supported());
    (void)ensure_v3_schema(conn());
    insert_owner_row(conn(), 1, "owner-usable");

    // Throw on a refused parameter immediately after entering pipeline mode.
    {
        const std::string  refused("a\0b", 3);
        detail::PgPipeline p(conn());
        EXPECT_THROW(p.send("SELECT $1", std::array<detail::PgParam, 1>{detail::PgParam::text(refused)}),
                     detail::PgParamError);
    }
    expect_clean_idle_blocking_connection(conn());
    EXPECT_EQ(PostgresLayoutSource(conn()).find_owner("owner-usable"), std::optional<std::uint64_t>{1u});
    EXPECT_FALSE(PostgresLayoutSource(conn()).find_owner("absent").has_value());
    const auto scalar = exec_pg(conn(), "SELECT 42");
    ASSERT_EQ(PQntuples(scalar.get()), 1);
    EXPECT_EQ(cell_bytes(scalar.get(), 0, 0), "42");

    // Throw while constructing PgParam arguments before PgPipeline::send is entered.
    {
        const std::string  with_nul("bad\0id", 6);
        detail::PgPipeline p(conn());
        EXPECT_THROW(p.send(schema::kSelectOwnerOrdinalByScopeSql,
                            std::array<detail::PgParam, 1>{detail::PgParam::text(with_nul)}),
                     detail::PgParamError);
    }
    expect_clean_idle_blocking_connection(conn());
    EXPECT_EQ(PostgresLayoutSource(conn()).find_owner("owner-usable"), std::optional<std::uint64_t>{1u});

    // Empty pipeline scope exit leaves the connection clean without resetting valid idle state.
    {
        detail::PgPipeline p(conn());
    }
    expect_clean_idle_blocking_connection(conn());
    EXPECT_EQ(PostgresLayoutSource(conn()).find_owner("owner-usable"), std::optional<std::uint64_t>{1u});

    // Entering a pipeline inside an open transaction and throwing leaves the caller's transaction active and out of pipeline mode.
    const int tx_pid = PQbackendPID(conn());
    (void)exec_pg(conn(), "BEGIN");
    ASSERT_EQ(PQtransactionStatus(conn()), PQTRANS_INTRANS);
    {
        const std::string  refused("a\0b", 3);
        detail::PgPipeline p(conn());
        EXPECT_THROW(p.send("SELECT $1", std::array<detail::PgParam, 1>{detail::PgParam::text(refused)}),
                     detail::PgParamError);
    }
    EXPECT_EQ(PQbackendPID(conn()), tx_pid);
    EXPECT_EQ(PQstatus(conn()), CONNECTION_OK);
    EXPECT_EQ(PQtransactionStatus(conn()), PQTRANS_INTRANS);
    EXPECT_EQ(PQpipelineStatus(conn()), PQ_PIPELINE_OFF);
    EXPECT_EQ(PQisnonblocking(conn()), 0);
    (void)exec_pg(conn(), "ROLLBACK");
    expect_clean_idle_blocking_connection(conn());
    EXPECT_EQ(PostgresLayoutSource(conn()).find_owner("owner-usable"), std::optional<std::uint64_t>{1u});
#endif
}

TEST_F(PostgresV3SourceDbTest, PgPipelineResetsConnectionAndDiscardsQueuedWorkAfterThrowBeforeSync) {
#ifndef LIBPQ_HAS_PIPELINING
    GTEST_SKIP() << "libpq built without pipeline mode";
#else
    ASSERT_TRUE(detail::pipeline_mode_supported());
    (void)ensure_v3_schema(conn());
    insert_owner_row(conn(), 1, "owner-kept");
    insert_lineage_row(conn(), 10, 1, "lin-kept");
    insert_run_row(conn(), 20, 1, "run-kept", 10);
    insert_run_segment_raw(conn(), 1, 20, 1, "hdr", "body", std::nullopt);

    // Queue an insert and then throw on a second send before finish(): the connection resets and discards the insert.
    {
        detail::PgPipeline p(conn());
        const std::string ordinal_text = "2";
        const std::string scope_text   = "owner-aborted";
        const std::string refused("a\0b", 3);
        p.send(schema_test::kInsertOwnerExplicitSql,
               std::vector<detail::PgParam>{detail::PgParam::text(ordinal_text), detail::PgParam::text(scope_text)});
        EXPECT_EQ(p.queued(), 1u);
        EXPECT_THROW(p.send("SELECT $1", std::array<detail::PgParam, 1>{detail::PgParam::text(refused)}),
                     detail::PgParamError);
    }
    expect_clean_idle_blocking_connection(conn());
    EXPECT_EQ(PostgresLayoutSource(conn()).find_owner("owner-kept"), std::optional<std::uint64_t>{1u});
    EXPECT_FALSE(PostgresLayoutSource(conn()).find_owner("owner-aborted").has_value());

    // Queue a statement and leave scope without calling finish().
    {
        detail::PgPipeline p(conn());
        p.send("SELECT 1", std::span<const detail::PgParam>{});
        EXPECT_EQ(p.queued(), 1u);
    }
    expect_clean_idle_blocking_connection(conn());
    EXPECT_EQ(PostgresLayoutSource(conn()).find_owner("owner-kept"), std::optional<std::uint64_t>{1u});

    // Queue a statement and fail finish() after sync/flush via fail_send.
    {
        detail::PgPipeline p(conn());
        p.send("SELECT 1", std::span<const detail::PgParam>{});
        EXPECT_THROW((void)p.finish(nullptr, /*fail_send=*/true), std::runtime_error);
    }
    expect_clean_idle_blocking_connection(conn());
    EXPECT_EQ(PostgresLayoutSource(conn()).find_owner("owner-kept"), std::optional<std::uint64_t>{1u});

    // Shut down the socket after sync/flush so finish() fails reading results.
    const std::function<void(int)> drop_socket = [](int sock) {
#ifdef _WIN32
        (void)::shutdown(static_cast<SOCKET>(sock), SD_BOTH);
#else
        (void)::shutdown(sock, SHUT_RDWR);
#endif
    };
    {
        detail::PgPipeline p(conn());
        p.send("SELECT 1", std::span<const detail::PgParam>{});
        EXPECT_THROW((void)p.finish(&drop_socket), std::runtime_error);
    }
    expect_clean_idle_blocking_connection(conn());
    EXPECT_EQ(PostgresLayoutSource(conn()).find_owner("owner-kept"), std::optional<std::uint64_t>{1u});

    // Terminating the backend before a pipelined fetch throws on failure and leaves conn() usable afterwards.
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    ASSERT_NE(url, nullptr);
    const int backend_pid = PQbackendPID(conn());
    ASSERT_GT(backend_pid, 0);
    {
        PgConnPtr terminator = connect_pg(url);
        (void)exec_pg(terminator.get(), "SELECT pg_terminate_backend(" + std::to_string(backend_pid) + ")");
    }
    PostgresSegmentSource seg_source(conn(), 1, /*use_pipeline=*/true);
    EXPECT_THROW((void)seg_source.fetch(std::vector<rv3::SegmentKey>{{rv3::StreamKind::Run, 20, 1}}),
                 std::runtime_error);
    expect_clean_idle_blocking_connection(conn());
    EXPECT_EQ(PostgresLayoutSource(conn()).find_owner("owner-kept"), std::optional<std::uint64_t>{1u});

    const auto fetched = seg_source.fetch(std::vector<rv3::SegmentKey>{{rv3::StreamKind::Run, 20, 1}});
    ASSERT_EQ(fetched.size(), 1u);
    ASSERT_TRUE(fetched[0].has_value());
    EXPECT_EQ(fetched[0]->segment.header, "hdr");
    EXPECT_EQ(fetched[0]->segment.body, "body");
#endif
}

TEST_F(PostgresV3SourceDbTest, PgParamAndLayoutSourceRefuseOverMaxAllocSizeWithBindLengthExceededAndFetchChunksLargeSpans) {
#ifndef _WIN32
    constexpr std::size_t kOneGiB = std::size_t{1} << 30U;
    void*                   mapped  = ::mmap(nullptr, kOneGiB, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ASSERT_NE(mapped, MAP_FAILED);
    struct MmapGuard {
        void*       ptr;
        std::size_t len;
        ~MmapGuard() { ::munmap(ptr, len); }
    } guard{mapped, kOneGiB};

    // A string that long would need a gigabyte of memory, so the length check is reached through the test access.
    try {
        (void)detail::PgParamTestAccess::binary_of(static_cast<const char*>(mapped), kOneGiB);
        FAIL() << "Expected PgParamError(BindLengthExceeded)";
    } catch (const detail::PgParamError& err) {
        EXPECT_EQ(err.reason(), detail::PgParamErrorReason::BindLengthExceeded);
    }

    const std::string_view     oversized(static_cast<const char*>(mapped), kOneGiB);
    const PostgresLayoutSource layout(conn());
    const auto                 expect_bind_exceeded = [&](auto&& fn) {
        try {
            (void)fn();
            ADD_FAILURE() << "Expected PostgresV3Error(BindLengthExceeded)";
        } catch (const PostgresV3Error& err) {
            EXPECT_EQ(err.reason(), PostgresV3ErrorReason::BindLengthExceeded);
        }
    };
    expect_bind_exceeded([&] { return layout.find_owner(oversized); });
    expect_bind_exceeded([&] { return layout.find_run(1, oversized); });
    expect_bind_exceeded([&] { return layout.find_lineage(1, oversized); });
    expect_bind_exceeded([&] { return layout.read_run_by_id("o", oversized); });
    expect_bind_exceeded([&] { return layout.read_lineage_by_id("o", oversized); });
    expect_bind_exceeded([&] { return layout.read_relation_by_id("o", oversized); });
    expect_bind_exceeded([&] { return layout.read_child_segment_by_ids("o", "p", oversized); });
#endif

    (void)ensure_v3_schema(conn());
    insert_owner_row(conn(), 1, "owner-chunk");
    insert_lineage_row(conn(), 10, 1, "lin-chunk");
    insert_run_row(conn(), 20, 1, "run-chunk", 10);
    insert_run_segment_raw(conn(), 1, 20, 1, "h1", "b1", std::nullopt);
    insert_run_segment_raw(conn(), 1, 20, 2, "h2", "b2", std::nullopt);

    constexpr std::size_t            kTotalKeys = 9000u;
    std::vector<rv3::SegmentKey>       large_keys(kTotalKeys, rv3::SegmentKey{rv3::StreamKind::Run, 20, 99});
    const std::array<std::size_t, 5>   key1_indices{0u, 4095u, 4096u, 8191u, 8999u};
    constexpr std::size_t            kKey2Index = 5000u;
    for (const std::size_t idx : key1_indices) large_keys[idx] = rv3::SegmentKey{rv3::StreamKind::Run, 20, 1};
    large_keys[kKey2Index] = rv3::SegmentKey{rv3::StreamKind::Run, 20, 2};

    PostgresSegmentSource pipelined(conn(), 1, /*use_pipeline=*/true);
    const auto            ans = pipelined.fetch(large_keys);
    ASSERT_EQ(ans.size(), kTotalKeys);
    for (const std::size_t idx : key1_indices) {
        ASSERT_TRUE(ans[idx].has_value()) << idx;
        EXPECT_EQ(ans[idx]->segment.header, "h1");
        EXPECT_EQ(ans[idx]->segment.body, "b1");
    }
    ASSERT_TRUE(ans[kKey2Index].has_value());
    EXPECT_EQ(ans[kKey2Index]->segment.header, "h2");
    EXPECT_EQ(ans[kKey2Index]->segment.body, "b2");
    EXPECT_FALSE(ans[1].has_value());
    EXPECT_GT(pipelined.statements_sent(), 1u);
    EXPECT_EQ(pipelined.pipeline_syncs_sent(), 1u);

    PostgresSegmentSource sequential(conn(), 1, /*use_pipeline=*/false);
    const auto            seq_ans = sequential.fetch(large_keys);
    ASSERT_EQ(seq_ans.size(), kTotalKeys);
    EXPECT_EQ(seq_ans[8999]->segment.body, "b1");
    EXPECT_EQ(sequential.statements_sent(), pipelined.statements_sent());
    EXPECT_EQ(sequential.pipeline_syncs_sent(), 0u);
}

TEST_F(PostgresV3SourceDbTest, PgPipelineSyncCountersRemainZeroWhenFlushFailsAndCountEachFlushOnItsConnection) {
#ifndef LIBPQ_HAS_PIPELINING
    GTEST_SKIP() << "libpq built without pipeline mode";
#else
    ASSERT_TRUE(detail::pipeline_mode_supported());
    const auto wire_start = detail::wire_counters_of(conn());

    std::atomic<std::uint64_t> explicit_syncs{0};
    {
        detail::PgPipeline p(conn(), nullptr, &explicit_syncs);
        p.send("SELECT 1", std::span<const detail::PgParam>{});
        EXPECT_THROW((void)p.finish(nullptr, /*fail_send=*/true), std::runtime_error);
        EXPECT_EQ(p.syncs_sent(), 0u);
    }
    EXPECT_EQ(explicit_syncs.load(), 0u);
    EXPECT_EQ((detail::wire_counters_of(conn()) - wire_start).pipeline_syncs, 0u);

    {
        detail::PgPipeline p2(conn());
        p2.send("SELECT 1", std::span<const detail::PgParam>{});
        (void)p2.finish();
    }
    EXPECT_EQ((detail::wire_counters_of(conn()) - wire_start).pipeline_syncs, 1u);
#endif
}

TEST_F(PostgresV3SourceDbTest, StoreCountsBelongToTheStoreWhenAnotherStoreRunsInsideItsHookOnTheSameThread) {
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    ASSERT_NE(url, nullptr);
    PostgreSQLProgramTransitionStore::Options v2_opts;
    v2_opts.write_format = schema::kV2WriteFormat;
    PostgreSQLProgramTransitionStore hooked(url, v2_opts);
    PostgreSQLProgramTransitionStore other(url, v2_opts);
    PostgreSQLProgramTransitionStore reference(url, v2_opts);
    ASSERT_EQ(other.compare_publish_sync("owner-count-other", {}, 1,
                                         make_first_pub("owner-count-other", "run-other", 10)),
              ProgramTransitionPublishResult::Published);

    std::uint64_t other_statements_inside = 0;
    std::uint64_t other_syncs_inside      = 0;
    auto          hooks                   = std::make_shared<detail::PublicationTestHooks>();
    hooks->after_reads                    = [&] {
        const auto statements_before = other.statements_sent();
        const auto syncs_before      = other.pipeline_syncs_sent();
        (void)other.load_sync("owner-count-other", "run-other");
        other_statements_inside = other.statements_sent() - statements_before;
        other_syncs_inside      = other.pipeline_syncs_sent() - syncs_before;
    };
    hooked.set_publication_test_hooks(hooks);

    // The same publication on two stores that opened alike costs the same, whatever ran beside it in a hook.
    ASSERT_EQ(hooked.compare_publish_sync("owner-count-a", {}, 1, make_first_pub("owner-count-a", "run-a", 20)),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(reference.compare_publish_sync("owner-count-b", {}, 1, make_first_pub("owner-count-b", "run-b", 20)),
              ProgramTransitionPublishResult::Published);
    EXPECT_GT(other_statements_inside, 0u);
    EXPECT_EQ(hooked.statements_sent(), reference.statements_sent());
    EXPECT_EQ(hooked.pipeline_syncs_sent(), reference.pipeline_syncs_sent());
    EXPECT_GT(hooked.statements_sent(), 0u);
}

TEST_F(PostgresV3SourceDbTest, PgPipelineExceptionInsideCallerTransactionPreservesTransactionWithoutReset) {
#ifndef LIBPQ_HAS_PIPELINING
    GTEST_SKIP() << "libpq built without pipeline mode";
#else
    ASSERT_TRUE(detail::pipeline_mode_supported());
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    ASSERT_NE(url, nullptr);
    (void)ensure_v3_schema(conn());

    PostgreSQLProgramTransitionStore store(url);
    PGconn*                          store_conn = detail::PostgresStoreTestAccess::connection_handle(store);
    ASSERT_NE(store_conn, nullptr);
    const int initial_pid = PQbackendPID(store_conn);
    ASSERT_GT(initial_pid, 0);
    EXPECT_EQ(detail::PostgresStoreTestAccess::recorded_session_pid(store), initial_pid);

    {
        detail::PostgresStoreTestAccess::StoreTransaction tx(store);
        insert_owner_row(store_conn, 1, "owner-tx-kept");
        (void)exec_pg(store_conn, "SELECT pg_advisory_xact_lock(hashtextextended('tx-pipeline-lock', 0))");
        EXPECT_THROW(
            {
                detail::PgPipeline p(store_conn);
                throw std::runtime_error("boom");
            },
            std::runtime_error);
        const std::string refused("a\0b", 3);
        EXPECT_THROW(
            {
                detail::PgPipeline p(store_conn);
                p.send("SELECT $1", std::array<detail::PgParam, 1>{detail::PgParam::text(refused)});
            },
            detail::PgParamError);
        EXPECT_EQ(PQbackendPID(store_conn), initial_pid);
        EXPECT_EQ(PQtransactionStatus(store_conn), PQTRANS_INTRANS);
        EXPECT_EQ(PQpipelineStatus(store_conn), PQ_PIPELINE_OFF);
        EXPECT_EQ(PQisnonblocking(store_conn), 0);
        const auto lock_rows = exec_pg(
            conn(),
            "SELECT COUNT(*) FROM pg_locks WHERE pid = " + std::to_string(initial_pid) + " AND locktype = 'advisory'");
        ASSERT_EQ(PQntuples(lock_rows.get()), 1);
        EXPECT_EQ(cell_bytes(lock_rows.get(), 0, 0), "1");
        EXPECT_NO_THROW(tx.commit());
    }
    EXPECT_EQ(PostgresLayoutSource(conn()).find_owner("owner-tx-kept"), std::optional<std::uint64_t>{1u});
    EXPECT_EQ(PQbackendPID(store_conn), initial_pid);

    {
        detail::PostgresStoreTestAccess::StoreTransaction tx(store);
        insert_owner_row(store_conn, 2, "owner-tx-failed");
        const std::string refused_again("a\0b", 3);
        EXPECT_THROW(
            {
                detail::PgPipeline p(store_conn);
                p.send("SELECT * FROM neograph_nonexistent_pipeline_table", std::span<const detail::PgParam>{});
                p.send("SELECT $1", std::array<detail::PgParam, 1>{detail::PgParam::text(refused_again)});
            },
            detail::PgParamError);
        EXPECT_EQ(PQbackendPID(store_conn), initial_pid);
        EXPECT_EQ(PQpipelineStatus(store_conn), PQ_PIPELINE_OFF);
        EXPECT_EQ(PQisnonblocking(store_conn), 0);
        EXPECT_EQ(PQtransactionStatus(store_conn), PQTRANS_INERROR);
        EXPECT_THROW(tx.commit(), std::runtime_error);
    }
    EXPECT_EQ(PQbackendPID(store_conn), initial_pid);
    expect_clean_idle_blocking_connection(store_conn);
    EXPECT_FALSE(PostgresLayoutSource(conn()).find_owner("owner-tx-failed").has_value());

    {
        detail::PostgresStoreTestAccess::StoreTransaction tx(store);
        insert_owner_row(store_conn, 3, "owner-tx-rb-1");
        const std::string ordinal_text = "4";
        const std::string scope_text   = "owner-tx-rb-2";
        const std::string refused("a\0b", 3);
        EXPECT_THROW(
            {
                detail::PgPipeline p(store_conn);
                p.send(schema_test::kInsertOwnerExplicitSql,
                       std::vector<detail::PgParam>{detail::PgParam::text(ordinal_text),
                                                    detail::PgParam::text(scope_text)});
                p.send("SELECT $1", std::array<detail::PgParam, 1>{detail::PgParam::text(refused)});
            },
            detail::PgParamError);
        EXPECT_EQ(PQbackendPID(store_conn), initial_pid);
        EXPECT_EQ(PQtransactionStatus(store_conn), PQTRANS_INTRANS);
    }
    EXPECT_EQ(PQbackendPID(store_conn), initial_pid);
    expect_clean_idle_blocking_connection(store_conn);
    EXPECT_FALSE(PostgresLayoutSource(conn()).find_owner("owner-tx-rb-1").has_value());
    EXPECT_FALSE(PostgresLayoutSource(conn()).find_owner("owner-tx-rb-2").has_value());
#endif
}

TEST_F(PostgresV3SourceDbTest,
       PgPipelineForcedResetInsideTransactionReportsResetThrowsTypedCommitErrorAndRefreshesSessionIdentity) {
#ifndef LIBPQ_HAS_PIPELINING
    GTEST_SKIP() << "libpq built without pipeline mode";
#else
    ASSERT_TRUE(detail::pipeline_mode_supported());
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    ASSERT_NE(url, nullptr);
    (void)ensure_v3_schema(conn());

    PostgreSQLProgramTransitionStore store(url);
    PGconn*                          store_conn = detail::PostgresStoreTestAccess::connection_handle(store);
    ASSERT_NE(store_conn, nullptr);
    const int         pid_before   = PQbackendPID(store_conn);
    const std::string start_before = detail::PostgresStoreTestAccess::recorded_session_backend_start(store);
    ASSERT_GT(pid_before, 0);
    ASSERT_FALSE(start_before.empty());

    const std::function<void(int)> drop_socket = [](int sock) {
#ifdef _WIN32
        (void)::shutdown(static_cast<SOCKET>(sock), SD_BOTH);
#else
        (void)::shutdown(sock, SHUT_RDWR);
#endif
    };

    {
        detail::PostgresStoreTestAccess::StoreTransaction tx(store);
        insert_owner_row(store_conn, 10, "owner-reset-lost");
        EXPECT_THROW(
            {
                detail::PgPipeline p(store_conn);
                p.send("SELECT 1", std::span<const detail::PgParam>{});
                (void)p.finish(&drop_socket);
            },
            std::runtime_error);
        const int pid_after = PQbackendPID(store_conn);
        EXPECT_NE(pid_after, pid_before);
        EXPECT_EQ(detail::PostgresStoreTestAccess::recorded_session_pid(store), pid_after);
        EXPECT_FALSE(detail::PostgresStoreTestAccess::recorded_session_backend_start(store).empty());
        const auto commit_wire_start = detail::wire_counters_of(store_conn);
        try {
            tx.commit();
            FAIL() << "Expected PgTransactionError(ConnectionReset)";
        } catch (const detail::PgTransactionError& err) {
            EXPECT_EQ(err.reason(), detail::PgTransactionErrorReason::ConnectionReset);
        }
        EXPECT_EQ((detail::wire_counters_of(store_conn) - commit_wire_start).statements, 0u);
    }
    EXPECT_FALSE(PostgresLayoutSource(conn()).find_owner("owner-reset-lost").has_value());

    PostgresLayoutSource src(store_conn);
    auto                 scope = src.open_read_scope();
    ASSERT_NE(scope, nullptr);
    EXPECT_THROW(
        {
            detail::PgPipeline p(store_conn);
            p.send("SELECT 1", std::span<const detail::PgParam>{});
            (void)p.finish(&drop_socket);
        },
        std::runtime_error);
    try {
        scope->finish();
        FAIL() << "Expected PgTransactionError(ConnectionReset) on read scope finish";
    } catch (const detail::PgTransactionError& err) {
        EXPECT_EQ(err.reason(), detail::PgTransactionErrorReason::ConnectionReset);
    }
#endif
}

TEST_F(PostgresV3SourceDbTest, TransitionStoreTextParameterCallsRefuseEmbeddedZeroBytesViaPgParam) {
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    ASSERT_NE(url, nullptr);
    PostgreSQLProgramTransitionStore store(url);

    exec_pg(conn(), "SELECT pg_catalog.set_config('neograph.writer_generation', '1', false)");
    exec_pg(conn(),
            "INSERT INTO neograph_program_transition_run_heads_v2("
            "owner_scope, run_id, run_record_bytes, journal_record_bytes, migration_plan_bytes, last_publication_bytes"
            ") VALUES ('owner-a', 'run-1', 'corrupt-if-fetched', 'corrupt-if-fetched', NULL, 'corrupt-if-fetched')");
    exec_pg(conn(),
            "INSERT INTO neograph_program_transition_event_log_v2(owner_scope, run_id, sequence, canonical_bytes) "
            "VALUES ('owner-a', 'run-1', 1, 'corrupt-if-fetched')");

    const auto        before_stmts = store.statements_sent();
    const std::string run_with_nul("run-1\0x", 7);
    const std::string owner_with_nul("owner-a\0x", 9);

    try {
        (void)store.load_events_sync("owner-a", run_with_nul, 0);
        FAIL() << "Expected PgParamError(EmbeddedZeroByte) on load_events_sync";
    } catch (const detail::PgParamError& err) {
        EXPECT_EQ(err.reason(), detail::PgParamErrorReason::EmbeddedZeroByte);
    }
    try {
        (void)store.load_sync(owner_with_nul, "run-1");
        FAIL() << "Expected PgParamError(EmbeddedZeroByte) on load_sync";
    } catch (const detail::PgParamError& err) {
        EXPECT_EQ(err.reason(), detail::PgParamErrorReason::EmbeddedZeroByte);
    }
    EXPECT_EQ(store.statements_sent(), before_stmts);

    try {
        // A request that passes the store's own shape checks, so that it reaches the first statement.
        const std::string journal_head = "sha256:" + std::string(64, '0');
        (void)store.compare_publish_takeover_sync(owner_with_nul, "run-1", journal_head, 1);
        FAIL() << "Expected PgParamError(EmbeddedZeroByte) on compare_publish_takeover_sync";
    } catch (const detail::PgParamError& err) {
        EXPECT_EQ(err.reason(), detail::PgParamErrorReason::EmbeddedZeroByte);
    }
    EXPECT_TRUE(store.load_events_sync("owner-a", "missing-run", 0).empty());
}

TEST_F(PostgresV3SourceDbTest, PreparedStatementsPrepareOnceAcrossRepeatedReadsAndNonPipelinedQueries) {
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    ASSERT_NE(url, nullptr);

    const std::string copied_sql(schema::kSelectStoreHeaderSql);
    const auto        content_hit = lookup_v3_prepared_statement(copied_sql);
    ASSERT_TRUE(content_hit.has_value());
    EXPECT_NE(content_hit->wire_name, nullptr);
    EXPECT_STREQ(content_hit->sql_cstr, copied_sql.c_str());
    EXPECT_FALSE(lookup_v3_prepared_statement("SELECT 1").has_value());

    PostgreSQLProgramTransitionStore::Options opts;
    opts.write_format              = schema::kV3WriteFormat;
    opts.run_record_cache_capacity = 0;
    PostgreSQLProgramTransitionStore store(url, opts);
    PGconn*                          store_conn = detail::PostgresStoreTestAccess::connection_handle(store);
    ASSERT_NE(store_conn, nullptr);

    ASSERT_EQ(store.compare_publish_sync("owner-prep-once", "", 1,
                                         make_first_pub("owner-prep-once", "run-prep-once", 10)),
              ProgramTransitionPublishResult::Published);

    // Warm one read (so all read-path statements become prepared on this session) and one non-pipelined lookup.
    ASSERT_TRUE(store.load_sync("owner-prep-once", "run-prep-once").has_value());
    const std::string owner_param = "owner-prep-once";
    const auto        warm_sync_res = detail::exec_params_formatted(
        store_conn, schema::kSelectOwnerOrdinalByScopeSql,
        std::array<detail::PgParam, 1>{detail::PgParam::text(owner_param)});
    ASSERT_EQ(PQresultStatus(warm_sync_res.get()), PGRES_TUPLES_OK) << PQresultErrorMessage(warm_sync_res.get());

    const auto prep_before = detail::prepared_counters_of(store_conn);
    const auto wire_before = detail::wire_counters_of(store_conn);

    // Repeated reads and non-pipelined lookup must reuse prepared statements without re-preparing.
    const auto loaded1 = store.load_sync("owner-prep-once", "run-prep-once");
    const auto loaded2 = store.load_sync("owner-prep-once", "run-prep-once");
    ASSERT_TRUE(loaded1.has_value());
    ASSERT_TRUE(loaded2.has_value());
    EXPECT_EQ(loaded1->run_id(), "run-prep-once");
    const auto sync_res = detail::exec_params_formatted(
        store_conn, schema::kSelectOwnerOrdinalByScopeSql,
        std::array<detail::PgParam, 1>{detail::PgParam::text(owner_param)});
    ASSERT_EQ(PQresultStatus(sync_res.get()), PGRES_TUPLES_OK) << PQresultErrorMessage(sync_res.get());

    const auto prep_delta = detail::prepared_counters_of(store_conn) - prep_before;
    const auto wire_delta = detail::wire_counters_of(store_conn) - wire_before;
    EXPECT_EQ(prep_delta.prepares_sent, 0u);
    EXPECT_GT(prep_delta.prepared_executions, 0u);
    EXPECT_GT(wire_delta.statements, 0u);

#ifdef LIBPQ_HAS_PIPELINING
    if (detail::pipeline_mode_supported()) {
        // Explicit PgPipeline of an already-prepared statement reports zero extra statements beyond logical queries.
        const auto p_prep_before = detail::prepared_counters_of(store_conn);
        const auto p_wire_before = detail::wire_counters_of(store_conn);
        detail::PgPipeline pipe(store_conn);
        pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        pipe.send(schema::kSelectCodecProfilesSql, std::span<const detail::PgParam>{});
        const auto p_res = pipe.finish();
        ASSERT_EQ(p_res.size(), 2u);
        EXPECT_EQ(PQresultStatus(p_res[0].get()), PGRES_TUPLES_OK);
        EXPECT_EQ(PQresultStatus(p_res[1].get()), PGRES_TUPLES_OK);
        const auto p_prep_delta = detail::prepared_counters_of(store_conn) - p_prep_before;
        const auto p_wire_delta = detail::wire_counters_of(store_conn) - p_wire_before;
        EXPECT_EQ(p_prep_delta.prepares_sent, 0u);
        EXPECT_EQ(p_prep_delta.prepared_executions, 2u);
        EXPECT_EQ(p_wire_delta.statements, 2u);
        EXPECT_EQ(p_wire_delta.round_trips, 1u);
    }
#endif
}

TEST_F(PostgresV3SourceDbTest, PreparedStatementsClearOnConnectionResetAndAutoReprepare) {
    (void)ensure_v3_schema(conn());
    auto c = connect_pg(std::getenv("NEOGRAPH_TEST_POSTGRES_URL"));
    enable_v3_prepared_statements(c.get());

    const auto res1 = detail::exec_params_formatted(c.get(), schema::kSelectStoreHeaderSql,
                                                    std::span<const detail::PgParam>{});
    ASSERT_EQ(PQresultStatus(res1.get()), PGRES_TUPLES_OK);

    detail::reset_pg_connection(c.get());
    ASSERT_EQ(PQstatus(c.get()), CONNECTION_OK);

    const auto prep_after_reset = detail::prepared_counters_of(c.get());
    const auto res2 = detail::exec_params_formatted(c.get(), schema::kSelectStoreHeaderSql,
                                                    std::span<const detail::PgParam>{});
    ASSERT_EQ(PQresultStatus(res2.get()), PGRES_TUPLES_OK) << PQresultErrorMessage(res2.get());
    EXPECT_EQ((detail::prepared_counters_of(c.get()) - prep_after_reset).prepares_sent, 1u);

#ifdef LIBPQ_HAS_PIPELINING
    if (detail::pipeline_mode_supported()) {
        detail::reset_pg_connection(c.get());
        const auto pipe_prep_before = detail::prepared_counters_of(c.get());
        detail::PgPipeline pipe(c.get());
        pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        pipe.send(schema::kSelectCodecProfilesSql, std::span<const detail::PgParam>{});
        const auto res = pipe.finish();
        ASSERT_EQ(res.size(), 2u);
        EXPECT_EQ(PQresultStatus(res[0].get()), PGRES_TUPLES_OK) << PQresultErrorMessage(res[0].get());
        EXPECT_EQ(PQresultStatus(res[1].get()), PGRES_TUPLES_OK) << PQresultErrorMessage(res[1].get());
        EXPECT_EQ((detail::prepared_counters_of(c.get()) - pipe_prep_before).prepares_sent, 2u);
    }
#endif
}

TEST_F(PostgresV3SourceDbTest, FailedPrepareReturnsExactSqlStateWithoutCachingStatement) {
    drop_v3_tables(conn());
    auto c = connect_pg(std::getenv("NEOGRAPH_TEST_POSTGRES_URL"));
    enable_v3_prepared_statements(c.get());

    const auto fail_sync = detail::exec_params_formatted(c.get(), schema::kSelectStoreHeaderSql,
                                                         std::span<const detail::PgParam>{});
    ASSERT_NE(fail_sync.get(), nullptr);
    EXPECT_EQ(PQresultStatus(fail_sync.get()), PGRES_FATAL_ERROR);
    const char* sync_state = PQresultErrorField(fail_sync.get(), PG_DIAG_SQLSTATE);
    ASSERT_NE(sync_state, nullptr);
    EXPECT_STREQ(sync_state, "42P01");

#ifdef LIBPQ_HAS_PIPELINING
    if (detail::pipeline_mode_supported()) {
        detail::PgPipeline pipe(c.get());
        pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        const auto results = pipe.finish();
        ASSERT_EQ(results.size(), 1u);
        ASSERT_NE(results[0].get(), nullptr);
        EXPECT_EQ(PQresultStatus(results[0].get()), PGRES_FATAL_ERROR);
        const char* pipe_state = PQresultErrorField(results[0].get(), PG_DIAG_SQLSTATE);
        ASSERT_NE(pipe_state, nullptr);
        EXPECT_STREQ(pipe_state, "42P01");
    }
#endif

    // Once schema exists, the failed statement must still prepare cleanly because failure was not cached.
    (void)ensure_v3_schema(conn());
    const auto prep_before = detail::prepared_counters_of(c.get());
    const auto ok_sync = detail::exec_params_formatted(c.get(), schema::kSelectStoreHeaderSql,
                                                       std::span<const detail::PgParam>{});
    ASSERT_EQ(PQresultStatus(ok_sync.get()), PGRES_TUPLES_OK) << PQresultErrorMessage(ok_sync.get());
    EXPECT_EQ((detail::prepared_counters_of(c.get()) - prep_before).prepares_sent, 1u);
}

TEST_F(PostgresV3SourceDbTest, AbortedPipelineBeforeUnpreparedQueryDoesNotCacheAbortedPrepare) {
#ifndef LIBPQ_HAS_PIPELINING
    GTEST_SKIP() << "libpq built without pipeline mode";
#else
    ASSERT_TRUE(detail::pipeline_mode_supported());
    (void)ensure_v3_schema(conn());
    auto c = connect_pg(std::getenv("NEOGRAPH_TEST_POSTGRES_URL"));
    enable_v3_prepared_statements(c.get());

    {
        detail::PgPipeline pipe(c.get());
        pipe.send("SELECT 1 / 0", std::span<const detail::PgParam>{});
        pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        const auto res = pipe.finish();
        ASSERT_EQ(res.size(), 2u);
        EXPECT_EQ(PQresultStatus(res[0].get()), PGRES_FATAL_ERROR);
        const char* sqlstate = PQresultErrorField(res[0].get(), PG_DIAG_SQLSTATE);
        ASSERT_NE(sqlstate, nullptr);
        EXPECT_STREQ(sqlstate, "22012");
        EXPECT_EQ(PQresultStatus(res[1].get()), PGRES_PIPELINE_ABORTED);
    }

    // Next pipeline must still prepare kSelectStoreHeaderSql rather than failing with 26000.
    const auto prep_before = detail::prepared_counters_of(c.get());
    detail::PgPipeline next_pipe(c.get());
    next_pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
    const auto next_res = next_pipe.finish();
    ASSERT_EQ(next_res.size(), 1u);
    EXPECT_EQ(PQresultStatus(next_res[0].get()), PGRES_TUPLES_OK) << PQresultErrorMessage(next_res[0].get());
    EXPECT_EQ((detail::prepared_counters_of(c.get()) - prep_before).prepares_sent, 1u);
#endif
}

TEST_F(PostgresV3SourceDbTest, DropTablesAndRebootstrapDeallocatesOnlyClientStatements) {
    (void)ensure_v3_schema(conn());
    enable_v3_prepared_statements(conn());

    (void)exec_pg(conn(), "PREPARE user_keep_stmt (int) AS SELECT $1::int");
    const auto res1 = detail::exec_params_formatted(conn(), schema::kSelectStoreHeaderSql,
                                                    std::span<const detail::PgParam>{});
    ASSERT_EQ(PQresultStatus(res1.get()), PGRES_TUPLES_OK);
    const std::string                    missing_owner = "missing-owner-drop-test";
    const std::array<detail::PgParam, 1> missing_params{detail::PgParam::text(missing_owner)};
    const auto                           owner_res1 =
        detail::exec_params_formatted(conn(), schema::kSelectOwnerOrdinalByScopeSql, missing_params);
    ASSERT_EQ(PQresultStatus(owner_res1.get()), PGRES_TUPLES_OK) << PQresultErrorMessage(owner_res1.get());
    EXPECT_GT(detail::prepared_counters_of(conn()).prepares_sent, 0u);

    drop_v3_tables(conn());
    const auto ng_stmts_after_drop =
        exec_pg(conn(), "SELECT name FROM pg_prepared_statements WHERE name LIKE 'ng_v3_p_%'");
    EXPECT_EQ(PQntuples(ng_stmts_after_drop.get()), 0);
    const auto user_stmts_after_drop =
        exec_pg(conn(), "SELECT name FROM pg_prepared_statements WHERE name = 'user_keep_stmt'");
    EXPECT_EQ(PQntuples(user_stmts_after_drop.get()), 1);

    const auto prep_after_drop = detail::prepared_counters_of(conn());
    (void)ensure_v3_schema(conn());
    EXPECT_GE((detail::prepared_counters_of(conn()) - prep_after_drop).prepares_sent, 1u);

    const auto prep_before = detail::prepared_counters_of(conn());
    const auto res2        = detail::exec_params_formatted(conn(), schema::kSelectOwnerOrdinalByScopeSql, missing_params);
    ASSERT_EQ(PQresultStatus(res2.get()), PGRES_TUPLES_OK) << PQresultErrorMessage(res2.get());
    EXPECT_EQ((detail::prepared_counters_of(conn()) - prep_before).prepares_sent, 1u);

    const auto kept = exec_pg(conn(), "EXECUTE user_keep_stmt(42)");
    ASSERT_EQ(PQntuples(kept.get()), 1);
    EXPECT_EQ(cell_bytes(kept.get(), 0, 0), "42");
    const auto pg_stmts = exec_pg(conn(), "SELECT name FROM pg_prepared_statements WHERE name = 'user_keep_stmt'");
    EXPECT_EQ(PQntuples(pg_stmts.get()), 1);
}

TEST_F(PostgresV3SourceDbTest, PipelineSyncPointWithSameUnpreparedStatementHandlesSuccessAndGroupAbort) {
#ifndef LIBPQ_HAS_PIPELINING
    GTEST_SKIP() << "libpq built without pipeline mode";
#else
    ASSERT_TRUE(detail::pipeline_mode_supported());
    (void)ensure_v3_schema(conn());
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    ASSERT_NE(url, nullptr);

    {
        auto c = connect_pg(url);
        enable_v3_prepared_statements(c.get());
        const auto prep_before = detail::prepared_counters_of(c.get());
        detail::PgPipeline pipe(c.get());
        pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        pipe.sync_point();
        pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        const auto res = pipe.finish();
        ASSERT_EQ(res.size(), 2u);
        EXPECT_EQ(PQresultStatus(res[0].get()), PGRES_TUPLES_OK) << PQresultErrorMessage(res[0].get());
        EXPECT_EQ(PQresultStatus(res[1].get()), PGRES_TUPLES_OK) << PQresultErrorMessage(res[1].get());
        EXPECT_EQ((detail::prepared_counters_of(c.get()) - prep_before).prepares_sent, 1u);

        detail::PgPipeline reuse_pipe(c.get());
        reuse_pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        const auto reuse_res = reuse_pipe.finish();
        ASSERT_EQ(reuse_res.size(), 1u);
        EXPECT_EQ(PQresultStatus(reuse_res[0].get()), PGRES_TUPLES_OK);
        EXPECT_EQ((detail::prepared_counters_of(c.get()) - prep_before).prepares_sent, 1u);
    }

    {
        auto c = connect_pg(url);
        enable_v3_prepared_statements(c.get());
        const auto prep_before = detail::prepared_counters_of(c.get());
        detail::PgPipeline pipe(c.get());
        pipe.send("SELECT 1 / 0", std::span<const detail::PgParam>{});
        pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        pipe.sync_point();
        pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        const auto res = pipe.finish();
        ASSERT_EQ(res.size(), 3u);
        EXPECT_EQ(PQresultStatus(res[0].get()), PGRES_FATAL_ERROR);
        EXPECT_EQ(PQresultStatus(res[1].get()), PGRES_PIPELINE_ABORTED);
        EXPECT_EQ(PQresultStatus(res[2].get()), PGRES_TUPLES_OK) << PQresultErrorMessage(res[2].get());
        EXPECT_EQ((detail::prepared_counters_of(c.get()) - prep_before).prepares_sent, 1u);
    }
#endif
}

TEST_F(PostgresV3SourceDbTest, PipelineExceptionInsideTransactionKeepsPreparedStateSyncedWithout42P05) {
#ifndef LIBPQ_HAS_PIPELINING
    GTEST_SKIP() << "libpq built without pipeline mode";
#else
    ASSERT_TRUE(detail::pipeline_mode_supported());
    (void)ensure_v3_schema(conn());
    auto c = connect_pg(std::getenv("NEOGRAPH_TEST_POSTGRES_URL"));
    enable_v3_prepared_statements(c.get());

    const auto test_abort_in_tx = [&](std::string_view sql, bool trailing_sync_point) {
        (void)exec_pg(c.get(), "BEGIN");
        EXPECT_THROW(
            {
                detail::PgPipeline pipe(c.get());
                pipe.send(sql, std::span<const detail::PgParam>{});
                if (trailing_sync_point) pipe.sync_point();
                throw std::runtime_error("abort before finish");
            },
            std::runtime_error);
        EXPECT_EQ(PQtransactionStatus(c.get()), PQTRANS_INTRANS);
        (void)exec_pg(c.get(), "COMMIT");

        const auto ok_sync = detail::exec_params_formatted(c.get(), sql, std::span<const detail::PgParam>{});
        EXPECT_EQ(PQresultStatus(ok_sync.get()), PGRES_TUPLES_OK) << PQresultErrorMessage(ok_sync.get());

        detail::PgPipeline ok_pipe(c.get());
        ok_pipe.send(sql, std::span<const detail::PgParam>{});
        const auto p_res = ok_pipe.finish();
        ASSERT_EQ(p_res.size(), 1u);
        EXPECT_EQ(PQresultStatus(p_res[0].get()), PGRES_TUPLES_OK) << PQresultErrorMessage(p_res[0].get());
    };

    test_abort_in_tx(schema::kSelectStoreHeaderSql, false);
    test_abort_in_tx(schema::kSelectCodecProfilesSql, true);
#endif
}

TEST_F(PostgresV3SourceDbTest, PreparedStatementsSkipPrepareInAbortedTransaction) {
    (void)ensure_v3_schema(conn());
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    ASSERT_NE(url, nullptr);
    auto c = connect_pg(url);
    enable_v3_prepared_statements(c.get());

    (void)exec_pg(c.get(), "BEGIN");
    {
        PgResultPtr err(PQexec(c.get(), "SELECT 1 / 0"));
        ASSERT_NE(err.get(), nullptr);
        ASSERT_EQ(PQresultStatus(err.get()), PGRES_FATAL_ERROR);
    }
    ASSERT_EQ(PQtransactionStatus(c.get()), PQTRANS_INERROR);

    const auto sync_prep_before = detail::prepared_counters_of(c.get());
    const auto sync_inerr =
        detail::exec_params_formatted(c.get(), schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
    ASSERT_NE(sync_inerr.get(), nullptr);
    EXPECT_EQ(PQresultStatus(sync_inerr.get()), PGRES_FATAL_ERROR);
    const char* sync_state = PQresultErrorField(sync_inerr.get(), PG_DIAG_SQLSTATE);
    ASSERT_NE(sync_state, nullptr);
    EXPECT_STREQ(sync_state, "25P02");
    const auto sync_prep_delta = detail::prepared_counters_of(c.get()) - sync_prep_before;
    EXPECT_EQ(sync_prep_delta.prepares_sent, 0u);
    EXPECT_EQ(sync_prep_delta.prepared_executions, 0u);

#ifdef LIBPQ_HAS_PIPELINING
    if (detail::pipeline_mode_supported()) {
        const auto       pipe_prep_before = detail::prepared_counters_of(c.get());
        detail::PgPipeline pipe(c.get());
        pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        const auto pipe_res = pipe.finish();
        ASSERT_EQ(pipe_res.size(), 1u);
        ASSERT_NE(pipe_res[0].get(), nullptr);
        EXPECT_EQ(PQresultStatus(pipe_res[0].get()), PGRES_FATAL_ERROR);
        const char* pipe_state = PQresultErrorField(pipe_res[0].get(), PG_DIAG_SQLSTATE);
        ASSERT_NE(pipe_state, nullptr);
        EXPECT_STREQ(pipe_state, "25P02");
        const auto pipe_prep_delta = detail::prepared_counters_of(c.get()) - pipe_prep_before;
        EXPECT_EQ(pipe_prep_delta.prepares_sent, 0u);
        EXPECT_EQ(pipe_prep_delta.prepared_executions, 0u);
    }
#endif

    (void)exec_pg(c.get(), "ROLLBACK");
    const auto prep_after_rb = detail::prepared_counters_of(c.get());
    const auto ok_after_rb =
        detail::exec_params_formatted(c.get(), schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
    ASSERT_EQ(PQresultStatus(ok_after_rb.get()), PGRES_TUPLES_OK) << PQresultErrorMessage(ok_after_rb.get());
    const auto rb_delta = detail::prepared_counters_of(c.get()) - prep_after_rb;
    EXPECT_EQ(rb_delta.prepares_sent, 1u);
    EXPECT_EQ(rb_delta.prepared_executions, 1u);
}

TEST_F(PostgresV3SourceDbTest, PipelineSameUnpreparedStatementTwiceAndDistinctStatementAfterFailedPrepare) {
#ifndef LIBPQ_HAS_PIPELINING
    GTEST_SKIP() << "libpq built without pipeline mode";
#else
    ASSERT_TRUE(detail::pipeline_mode_supported());
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    ASSERT_NE(url, nullptr);

    (void)ensure_v3_schema(conn());
    {
        auto c = connect_pg(url);
        enable_v3_prepared_statements(c.get());
        const auto       prep_before = detail::prepared_counters_of(c.get());
        detail::PgPipeline pipe(c.get());
        pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        const auto res = pipe.finish();
        ASSERT_EQ(res.size(), 2u);
        EXPECT_EQ(PQresultStatus(res[0].get()), PGRES_TUPLES_OK) << PQresultErrorMessage(res[0].get());
        EXPECT_EQ(PQresultStatus(res[1].get()), PGRES_TUPLES_OK) << PQresultErrorMessage(res[1].get());
        const auto delta = detail::prepared_counters_of(c.get()) - prep_before;
        EXPECT_EQ(delta.prepares_sent, 1u);
        EXPECT_EQ(delta.prepared_executions, 2u);
    }

    drop_v3_tables(conn());
    {
        auto c = connect_pg(url);
        enable_v3_prepared_statements(c.get());
        detail::PgPipeline pipe(c.get());
        pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        const auto res = pipe.finish();
        ASSERT_EQ(res.size(), 2u);
        EXPECT_EQ(PQresultStatus(res[0].get()), PGRES_FATAL_ERROR);
        const char* sqlstate = PQresultErrorField(res[0].get(), PG_DIAG_SQLSTATE);
        ASSERT_NE(sqlstate, nullptr);
        EXPECT_STREQ(sqlstate, "42P01");
        EXPECT_EQ(PQresultStatus(res[1].get()), PGRES_PIPELINE_ABORTED);
    }

    {
        auto c = connect_pg(url);
        enable_v3_prepared_statements(c.get());
        detail::PgPipeline pipe(c.get());
        pipe.send(schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
        pipe.send(schema::kSelectCodecProfilesSql, std::span<const detail::PgParam>{});
        const auto res = pipe.finish();
        ASSERT_EQ(res.size(), 2u);
        EXPECT_EQ(PQresultStatus(res[0].get()), PGRES_FATAL_ERROR);
        const char* sqlstate = PQresultErrorField(res[0].get(), PG_DIAG_SQLSTATE);
        ASSERT_NE(sqlstate, nullptr);
        EXPECT_STREQ(sqlstate, "42P01");
        EXPECT_EQ(PQresultStatus(res[1].get()), PGRES_PIPELINE_ABORTED);
    }
#endif
}

TEST_F(PostgresV3SourceDbTest, LookupPrefixMismatchResolverSwitchClearAndInTransDrop) {
    ASSERT_GT(schema::kSelectStoreHeaderSql.size(), 6u);
    EXPECT_FALSE(lookup_v3_prepared_statement(std::string_view(schema::kSelectStoreHeaderSql.data(), 6)).has_value());

    (void)ensure_v3_schema(conn());
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    ASSERT_NE(url, nullptr);
    auto c = connect_pg(url);
    enable_v3_prepared_statements(c.get());

    const auto res_v3 =
        detail::exec_params_formatted(c.get(), schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
    ASSERT_EQ(PQresultStatus(res_v3.get()), PGRES_TUPLES_OK);
    const auto v3_stmts = exec_pg(c.get(), "SELECT name FROM pg_prepared_statements WHERE name LIKE 'ng_v3_p_%'");
    EXPECT_EQ(PQntuples(v3_stmts.get()), 1);

    constexpr const char* kAltSql = "SELECT 1::int4";
    const auto            alt_resolver =
        +[](std::string_view sql) noexcept -> std::optional<detail::PgPreparedDescriptor> {
        if (sql == "SELECT 1::int4") {
            return detail::PgPreparedDescriptor{0, "ng_v3_test_alt_0", "SELECT 1::int4"};
        }
        return std::nullopt;
    };
    detail::set_pg_prepared_statement_resolver(c.get(), alt_resolver);
    const auto v3_after_switch =
        exec_pg(c.get(), "SELECT name FROM pg_prepared_statements WHERE name LIKE 'ng_v3_p_%'");
    EXPECT_EQ(PQntuples(v3_after_switch.get()), 0);

    const auto alt_res = detail::exec_params_formatted(c.get(), kAltSql, std::span<const detail::PgParam>{});
    ASSERT_EQ(PQresultStatus(alt_res.get()), PGRES_TUPLES_OK) << PQresultErrorMessage(alt_res.get());
    EXPECT_EQ(cell_bytes(alt_res.get(), 0, 0), "1");
    const auto alt_stmts =
        exec_pg(c.get(), "SELECT name FROM pg_prepared_statements WHERE name = 'ng_v3_test_alt_0'");
    EXPECT_EQ(PQntuples(alt_stmts.get()), 1);

    detail::clear_pg_prepared_statement_resolver(c.get());
    const auto cleared_before = detail::prepared_counters_of(c.get());
    const auto unprep_res     = detail::exec_params_formatted(c.get(), kAltSql, std::span<const detail::PgParam>{});
    ASSERT_EQ(PQresultStatus(unprep_res.get()), PGRES_TUPLES_OK);
    const auto cleared_delta = detail::prepared_counters_of(c.get()) - cleared_before;
    EXPECT_EQ(cleared_delta.prepares_sent, 0u);
    EXPECT_EQ(cleared_delta.prepared_executions, 0u);

    auto c_tx = connect_pg(url);
    enable_v3_prepared_statements(c_tx.get());
    (void)exec_pg(c_tx.get(), "PREPARE user_keep_tx_stmt (int) AS SELECT $1::int");
    const auto tx_warm =
        detail::exec_params_formatted(c_tx.get(), schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
    ASSERT_EQ(PQresultStatus(tx_warm.get()), PGRES_TUPLES_OK);

    // deallocate_pg_prepared_statements leaves INERROR state untouched and preserves server/client sync.
    (void)exec_pg(c_tx.get(), "BEGIN");
    {
        PgResultPtr err(PQexec(c_tx.get(), "SELECT 1 / 0"));
        ASSERT_NE(err.get(), nullptr);
        ASSERT_EQ(PQresultStatus(err.get()), PGRES_FATAL_ERROR);
    }
    ASSERT_EQ(PQtransactionStatus(c_tx.get()), PQTRANS_INERROR);
    detail::deallocate_pg_prepared_statements(c_tx.get());
    (void)exec_pg(c_tx.get(), "ROLLBACK");
    const auto still_present =
        exec_pg(c_tx.get(), "SELECT name FROM pg_prepared_statements WHERE name LIKE 'ng_v3_p_%'");
    EXPECT_EQ(PQntuples(still_present.get()), 1);
    const auto reuse_before = detail::prepared_counters_of(c_tx.get());
    const auto reuse_ok =
        detail::exec_params_formatted(c_tx.get(), schema::kSelectStoreHeaderSql, std::span<const detail::PgParam>{});
    ASSERT_EQ(PQresultStatus(reuse_ok.get()), PGRES_TUPLES_OK) << PQresultErrorMessage(reuse_ok.get());
    EXPECT_EQ((detail::prepared_counters_of(c_tx.get()) - reuse_before).prepares_sent, 0u);

    // drop_v3_tables inside PQTRANS_INTRANS deallocates client statements while preserving user statements.
    (void)exec_pg(c_tx.get(), "BEGIN");
    drop_v3_tables(c_tx.get());
    const auto in_tx_ng =
        exec_pg(c_tx.get(), "SELECT name FROM pg_prepared_statements WHERE name LIKE 'ng_v3_p_%'");
    EXPECT_EQ(PQntuples(in_tx_ng.get()), 0);
    const auto in_tx_user =
        exec_pg(c_tx.get(), "SELECT name FROM pg_prepared_statements WHERE name = 'user_keep_tx_stmt'");
    EXPECT_EQ(PQntuples(in_tx_user.get()), 1);
    (void)exec_pg(c_tx.get(), "COMMIT");
}

TEST_F(PostgresV3SourceDbTest, FirstSequenceQueriesReturnMinSequenceForSeededAndUnseededStreams) {
    (void)ensure_v3_schema(conn());
    insert_owner_row(conn(), 1, "owner-fs");
    insert_lineage_row(conn(), 10, 1, "lin-fs");
    insert_run_row(conn(), 20, 1, "run-fs-unseeded", 10);
    insert_run_row(conn(), 21, 1, "run-fs-seeded", 10);
    insert_run_row(conn(), 22, 1, "run-fs-child", std::nullopt);

    const std::string hdr(1, '\x01');
    const std::string body = "body";
    insert_run_segment_raw(conn(), 1, 20, 1, hdr, body, std::nullopt);
    insert_run_segment_raw(conn(), 1, 20, 2, hdr, body, std::nullopt);
    insert_run_segment_raw(conn(), 1, 21, 4, hdr, body, std::nullopt);
    insert_run_segment_raw(conn(), 1, 21, 5, hdr, body, std::nullopt);
    insert_lineage_segment_raw(conn(), 1, 10, 3, 1, hdr, body, std::nullopt);
    insert_relation_segment_raw(conn(), 1, 21, 6, 22, hdr, body, std::nullopt);

    const PostgresLayoutSource layout(conn(), true);
    EXPECT_EQ(layout.first_sequence(rv3::StreamKind::Run, 20), std::optional<std::uint64_t>{1});
    EXPECT_EQ(layout.first_sequence(rv3::StreamKind::Run, 21), std::optional<std::uint64_t>{4});
    EXPECT_EQ(layout.first_sequence(rv3::StreamKind::Run, 22), std::nullopt);
    EXPECT_EQ(layout.first_sequence(rv3::StreamKind::Run, 999), std::nullopt);
    EXPECT_EQ(layout.first_sequence(rv3::StreamKind::Lineage, 10), std::optional<std::uint64_t>{3});
    EXPECT_EQ(layout.first_sequence(rv3::StreamKind::Relation, 21), std::optional<std::uint64_t>{6});

    const auto seg_src = layout.open_write_source(std::array{
        mv3::StreamId{rv3::StreamKind::Run, 20},
        mv3::StreamId{rv3::StreamKind::Run, 21},
        mv3::StreamId{rv3::StreamKind::Run, 22},
        mv3::StreamId{rv3::StreamKind::Relation, 21},
    });
    ASSERT_NE(seg_src, nullptr);
    EXPECT_EQ(seg_src->stream_first_sequence(rv3::StreamKind::Run, 20), 1u);
    EXPECT_EQ(seg_src->stream_first_sequence(rv3::StreamKind::Run, 21), 4u);
    EXPECT_EQ(seg_src->stream_first_sequence(rv3::StreamKind::Relation, 21), 6u);
    EXPECT_EQ(seg_src->stream_first_sequence(rv3::StreamKind::Run, 22), 1u);
    EXPECT_THROW((void)seg_src->stream_first_sequence(rv3::StreamKind::Run, 999), PostgresV3Error);

    PostgresV3Codec codec(conn());
    PostgresStage   stage(conn(), codec);
    stage.know_first_sequence(rv3::StreamKind::Run, 21, 4);
    const auto it = stage.state().first_sequences.find(mv3::StreamId{rv3::StreamKind::Run, 21});
    ASSERT_NE(it, stage.state().first_sequences.end());
    EXPECT_EQ(it->second, 4u);
}

}  // namespace
}  // namespace neograph::program::detail::postgres_v3

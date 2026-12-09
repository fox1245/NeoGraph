#include "fixtures/memory_store_shadow.h"
#include "fixtures/memory_v3_reads_fixtures.h"

#include <neograph/program/postgres_transition_store.h>

#include "../core/sha256.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "postgres_pipeline.h"
#include "postgres_v3_error.h"
#include "postgres_v3_source.h"
#include "record_v3_error.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "transition_validator.h"

#include <gtest/gtest.h>
#include <libpq-fe.h>
#include <postgres_v3_schema_generated.h>
#include <postgres_v3_schema_test_generated.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neograph::program::detail::postgres_v3 {
namespace {

namespace mv3 = neograph::program::detail::memory_v3;
namespace rv3 = neograph::program::detail::record_v3;

constexpr std::string_view kOwner  = "owner-a";
constexpr std::string_view kOwnerA = "owner-layout-a";
constexpr std::string_view kOwnerB = "owner-layout-b";

struct PgConnCloser {
    void operator()(PGconn* conn) const noexcept {
        if (conn) PQfinish(conn);
    }
};
using PgConnPtr = std::unique_ptr<PGconn, PgConnCloser>;

PgConnPtr connect_pg(const char* url) {
    PgConnPtr conn(PQconnectdb(url));
    if (!conn || PQstatus(conn.get()) != CONNECTION_OK) {
        const char* msg = conn ? PQerrorMessage(conn.get()) : "null PGconn";
        throw std::runtime_error(std::string("PostgreSQL connection failed: ") + (msg ? msg : ""));
    }
    return conn;
}

detail::PipelineResult exec_pg(PGconn* conn, std::string_view sql) {
    const std::string      copy(sql);
    detail::PipelineResult res(PQexec(conn, copy.c_str()));
    if (!res) throw std::runtime_error(PQerrorMessage(conn));
    const auto status = PQresultStatus(res.get());
    if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
        throw std::runtime_error(PQresultErrorMessage(res.get()));
    }
    return res;
}

detail::PipelineResult exec_pg_params(PGconn* conn, std::string_view sql, std::span<const detail::PgParam> params,
                                      detail::PgWireFormat result_format = detail::PgWireFormat::Text) {
    auto res = detail::exec_params_formatted(conn, sql, params, result_format);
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
        throw std::runtime_error("PostgreSQL v3 read tests require neograph_test; got " + db_name);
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

void truncate_v3_data_tables(PGconn* conn) {
    std::string sql = "TRUNCATE TABLE ";
    bool        first = true;
    for (const auto& tbl : schema::kTables) {
        if (tbl.sql_name == schema::kStoreHeaderTableName || tbl.sql_name == schema::kCodecProfileTableName) {
            continue;
        }
        if (!first) sql.append(", ");
        first = false;
        sql.append(tbl.sql_name);
    }
    sql.append(" RESTART IDENTITY CASCADE;");
    exec_pg(conn, sql);
}

std::string pg_text(PGresult* res, int row, int col) {
    return std::string(PQgetvalue(res, row, col), static_cast<std::size_t>(PQgetlength(res, row, col)));
}

std::optional<std::string> pg_opt_text(PGresult* res, int row, int col) {
    if (PQgetisnull(res, row, col) != 0) return std::nullopt;
    return pg_text(res, row, col);
}

std::uint64_t parse_u64_text(std::string_view sv) {
    std::uint64_t val = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        throw std::runtime_error("Invalid unsigned integer text from PostgreSQL: " + std::string(sv));
    }
    return val;
}

std::uint64_t pg_u64(PGresult* res, int row, int col) {
    return parse_u64_text(pg_text(res, row, col));
}

std::optional<std::uint64_t> pg_opt_u64(PGresult* res, int row, int col) {
    if (PQgetisnull(res, row, col) != 0) return std::nullopt;
    return pg_u64(res, row, col);
}

std::string pg_binary_bytes(PGresult* res, int row, int col) {
    return std::string(PQgetvalue(res, row, col), static_cast<std::size_t>(PQgetlength(res, row, col)));
}

std::optional<std::string> pg_opt_binary_bytes(PGresult* res, int row, int col) {
    if (PQgetisnull(res, row, col) != 0) return std::nullopt;
    return pg_binary_bytes(res, row, col);
}

std::uint64_t pg_binary_u64(PGresult* res, int row, int col) {
    const auto*   raw = reinterpret_cast<const unsigned char*>(PQgetvalue(res, row, col));
    std::uint64_t val = 0;
    for (int i = 0; i < 8; ++i) {
        val = (val << 8U) | static_cast<std::uint64_t>(raw[i]);
    }
    return val;
}

std::optional<std::uint64_t> pg_opt_binary_u64(PGresult* res, int row, int col) {
    if (PQgetisnull(res, row, col) != 0) return std::nullopt;
    return pg_binary_u64(res, row, col);
}

std::string sha256_raw(std::string_view value) {
    const auto d = neograph::detail::sha256_digest(value);
    return std::string(reinterpret_cast<const char*>(d.data()), d.size());
}

void create_identity_gap(PGconn* conn, std::string_view owner_scope, std::string_view run_id,
                         std::string_view lineage_id, int count = 1) {
    const std::string scope_s(owner_scope);
    const std::string run_s(run_id);
    const std::string lin_s(lineage_id);
    for (int i = 0; i < count; ++i) {
        exec_pg(conn, schema::kBeginSql);
        const auto own_res =
            exec_pg_params(conn, schema::kInsertOwnerSql,
                           std::array<detail::PgParam, 1>{detail::PgParam::text(scope_s)});
        if (PQntuples(own_res.get()) == 1) {
            const std::string own_s = pg_text(own_res.get(), 0, 0);
            (void)exec_pg_params(
                conn, schema::kInsertLineageSql,
                std::array<detail::PgParam, 2>{detail::PgParam::text(own_s), detail::PgParam::text(lin_s)});
            (void)exec_pg_params(
                conn, schema::kInsertRunSql,
                std::array<detail::PgParam, 3>{detail::PgParam::text(own_s), detail::PgParam::text(run_s),
                                               detail::PgParam::null()});
        }
        exec_pg(conn, schema::kRollbackSql);
    }
}

class TestPostgresCodec final {
public:
    explicit TestPostgresCodec(PGconn* conn, const rv3::Configuration& config = rv3::schema_data().configuration,
                               bool register_write_profile = true)
        : base_(config, mv3::KeptScopeOptions{0}),
          boot_(ensure_v3_schema(conn, config, register_write_profile)) {}

    [[nodiscard]] mv3::V3CodecEnv env() const noexcept {
        return mv3::V3CodecEnv{
            boot_.write_profile_id,
            base_.write_profile(),
            boot_.profiles,
            base_.rules(),
            rv3::StreamReadEnv(boot_.profiles, base_.rules()),
            nullptr,
            true,
        };
    }

    [[nodiscard]] const BootstrapV3Result&         bootstrap() const noexcept { return boot_; }
    [[nodiscard]] const rv3::CodecProfileTable&    profiles() const noexcept { return boot_.profiles; }
    [[nodiscard]] std::optional<std::uint64_t>     write_profile_id() const noexcept { return boot_.write_profile_id; }

private:
    mv3::MemoryV3Codec base_;
    BootstrapV3Result  boot_;
};

class TestPostgresStage final : public mv3::V3Stage {
public:
    explicit TestPostgresStage(PGconn* conn) : conn_(conn) {
        if (!conn_) throw std::invalid_argument("null PGconn in TestPostgresStage");
        if (PQtransactionStatus(conn_) == PQTRANS_IDLE) {
            exec_pg(conn_, schema::kBeginSql);
            owns_tx_ = true;
        }
    }

    ~TestPostgresStage() override {
        if (owns_tx_ && !committed_ && conn_ && PQstatus(conn_) == CONNECTION_OK &&
            PQtransactionStatus(conn_) != PQTRANS_IDLE) {
            (void)PQexec(conn_, std::string(schema::kRollbackSql).c_str());
        }
    }

    TestPostgresStage(const TestPostgresStage&)            = delete;
    TestPostgresStage& operator=(const TestPostgresStage&) = delete;

    std::uint64_t owner_ordinal(std::string_view owner_scope) override {
        const std::string key(owner_scope);
        if (const auto it = owner_cache_.find(key); it != owner_cache_.end()) return it->second;
        const auto ins = exec_pg_params(
            conn_, schema::kInsertOwnerSql, std::array<detail::PgParam, 1>{detail::PgParam::text(key)});
        std::uint64_t ord = 0;
        if (PQntuples(ins.get()) == 1) {
            ord = pg_u64(ins.get(), 0, 0);
            const std::string own_s  = std::to_string(ord);
            const std::string zero_s = "0";
            const std::string one_s  = "1";
            (void)exec_pg_params(
                conn_, schema::kInsertGcStateIfAbsentSql,
                std::array<detail::PgParam, 3>{detail::PgParam::text(own_s), detail::PgParam::text(zero_s),
                                               detail::PgParam::text(one_s)});
        } else {
            const auto sel = exec_pg_params(
                conn_, schema::kSelectOwnerOrdinalByScopeSql,
                std::array<detail::PgParam, 1>{detail::PgParam::text(key)});
            if (PQntuples(sel.get()) != 1) throw std::runtime_error("owner ordinal lookup failed after conflict");
            ord = pg_u64(sel.get(), 0, 0);
        }
        owner_cache_.emplace(key, ord);
        return ord;
    }

    std::uint64_t run_ordinal(std::uint64_t owner, std::string_view run_id) override {
        const mv3::V3OwnerIdKey key{owner, std::string(run_id)};
        if (const auto it = run_cache_.find(key); it != run_cache_.end()) return it->second;
        const std::string owner_s = std::to_string(owner);
        const auto        ins     = exec_pg_params(
            conn_, schema::kInsertRunSql,
            std::array<detail::PgParam, 3>{detail::PgParam::text(owner_s), detail::PgParam::text(key.id),
                                           detail::PgParam::null()});
        std::uint64_t ord = 0;
        if (PQntuples(ins.get()) == 1) {
            ord = pg_u64(ins.get(), 0, 0);
        } else {
            const auto sel = exec_pg_params(
                conn_, schema::kSelectRunOrdinalByIdSql,
                std::array<detail::PgParam, 2>{detail::PgParam::text(owner_s), detail::PgParam::text(key.id)});
            if (PQntuples(sel.get()) != 1) throw std::runtime_error("run ordinal lookup failed after conflict");
            ord = pg_u64(sel.get(), 0, 0);
        }
        run_cache_.emplace(key, ord);
        return ord;
    }

    std::uint64_t lineage_ordinal(std::uint64_t owner, std::string_view lineage_id) override {
        const mv3::V3OwnerIdKey key{owner, std::string(lineage_id)};
        if (const auto it = lin_cache_.find(key); it != lin_cache_.end()) return it->second;
        const std::string owner_s = std::to_string(owner);
        const auto        ins     = exec_pg_params(
            conn_, schema::kInsertLineageSql,
            std::array<detail::PgParam, 2>{detail::PgParam::text(owner_s), detail::PgParam::text(key.id)});
        std::uint64_t ord = 0;
        if (PQntuples(ins.get()) == 1) {
            ord = pg_u64(ins.get(), 0, 0);
        } else {
            const auto sel = exec_pg_params(
                conn_, schema::kSelectLineageOrdinalByIdSql,
                std::array<detail::PgParam, 2>{detail::PgParam::text(owner_s), detail::PgParam::text(key.id)});
            if (PQntuples(sel.get()) != 1) throw std::runtime_error("lineage ordinal lookup failed after conflict");
            ord = pg_u64(sel.get(), 0, 0);
        }
        lin_cache_.emplace(key, ord);
        return ord;
    }

    mv3::RelationSubject relation_subject(std::uint64_t owner, std::string_view run_id,
                                          std::optional<std::string_view> logical_run_id) override {
        return mv3::RelationSubject{run_ordinal(owner, logical_run_id ? *logical_run_id : run_id)};
    }

    void set_run_lineage(std::uint64_t run_ordinal, std::uint64_t lineage_ordinal) override {
        lineage_sets_[run_ordinal] = lineage_ordinal;
    }

    void append_segment(const rv3::SegmentKey& key, rv3::Segment segment, mv3::SegmentColumns columns = {}) override {
        const mv3::StreamId id{key.kind, key.subject};
        if (appends_.count(id) != 0) throw std::invalid_argument("a stream takes one append per stage");
        (void)rv3::decode_segment_header(segment.header);
        std::optional<std::string> peers_col;
        if (!columns.peers.empty()) {
            peers_col = rv3::encode_transaction_peers(columns.peers);
            (void)rv3::decode_transaction_peers(*peers_col);
        }
        appends_.emplace(id, StagedSeg{key, std::move(segment), std::move(columns), std::move(peers_col)});
    }

    void add_effect_id(std::uint64_t owner, std::uint64_t run, std::string_view digest,
                       std::uint64_t seq) override {
        effects_.emplace(mv3::V3RunDigestKey{owner, run, std::string(digest)}, seq);
    }

    void add_capsule(std::uint64_t owner, std::uint64_t source_run, std::string_view digest,
                     std::uint64_t seq) override {
        capsules_.emplace(mv3::V3RunDigestKey{owner, source_run, std::string(digest)}, seq);
    }

    void add_synthesis_head(std::uint64_t owner, std::uint64_t run, std::string_view digest,
                            std::uint64_t seq) override {
        synthesis_.emplace(mv3::V3RunDigestKey{owner, run, std::string(digest)}, seq);
    }

    void add_generation(std::uint64_t owner, std::uint64_t lineage, std::uint64_t gen_ord,
                        const mv3::GenerationLocator& loc) override {
        generations_.emplace(mv3::V3GenerationKey{owner, lineage, gen_ord}, loc);
    }

    void add_child(std::uint64_t owner, mv3::RelationSubject parent, std::uint64_t child_run,
                   std::uint64_t seq) override {
        children_.insert(mv3::V3ChildKey{owner, parent.ordinal, child_run, seq});
    }

    void add_segment_edge(const mv3::SegmentEdge& edge) override {
        if (edge.owner == 0 || edge.src.kind == rv3::StreamKind::CoreThread ||
            edge.dst.kind == rv3::StreamKind::CoreThread || edge.src.subject == 0 || edge.src.sequence == 0 ||
            edge.dst.subject == 0 || edge.dst.sequence == 0) {
            throw std::invalid_argument("segment edge has invalid owner or endpoint");
        }
        edges_.insert(edge);
    }

    void upsert_shared_blob(const mv3::SharedBlobRow& blob) override {
        if (blob.owner_ordinal == 0 || blob.digest.size() != 32U || blob.codec != 0 || blob.raw_bytes_len == 0 ||
            !blob.body || blob.body->size() != blob.raw_bytes_len) {
            throw std::invalid_argument("shared_blob row violates schema constraints");
        }
        const mv3::SharedBlobKey key{blob.owner_ordinal, blob.digest};
        if (const auto it = shared_blobs_.find(key); it != shared_blobs_.end()) {
            if (it->second.codec != blob.codec || it->second.raw_bytes_len != blob.raw_bytes_len ||
                it->second.max_rel_depth != blob.max_rel_depth || !it->second.body ||
                *it->second.body != *blob.body) {
                throw std::invalid_argument("conflicting shared_blob rows staged for same key");
            }
            return;
        }
        shared_blobs_.emplace(key, blob);
    }

    void add_segment_blob_edge(const mv3::SegmentBlobEdge& edge) override {
        if (edge.owner_ordinal == 0 || edge.src_stream_kind == rv3::StreamKind::CoreThread ||
            edge.src_subject_ordinal == 0 || edge.src_sequence == 0 || edge.blob_digest.size() != 32U) {
            throw std::invalid_argument("segment_blob_edge violates schema constraints");
        }
        segment_blob_edges_.insert(edge);
    }

    void move_run_ref(std::uint64_t run, std::optional<mv3::RefTuple> expected, mv3::RunRef next) override {
        run_moves_.push_back({run, std::move(expected), std::move(next)});
    }

    void move_relation_ref(mv3::RelationSubject subject, std::optional<mv3::RefTuple> expected,
                           mv3::RelationRef next) override {
        relation_moves_.push_back({subject.ordinal, std::move(expected), std::move(next)});
    }

    void move_lineage_ref(std::uint64_t lineage, std::optional<mv3::RefTuple> expected,
                          mv3::LineageRef next) override {
        lineage_moves_.push_back({lineage, std::move(expected), std::move(next)});
    }

    void expect_run_ref(std::uint64_t run, std::optional<mv3::RefTuple> expected) override {
        read_refs_.push_back({rv3::StreamKind::Run, run, std::move(expected)});
    }

    void expect_relation_ref(mv3::RelationSubject subject, std::optional<mv3::RefTuple> expected) override {
        read_refs_.push_back({rv3::StreamKind::Relation, subject.ordinal, std::move(expected)});
    }

    void expect_lineage_ref(std::uint64_t lineage, std::optional<mv3::RefTuple> expected) override {
        read_refs_.push_back({rv3::StreamKind::Lineage, lineage, std::move(expected)});
    }

    void after_commit(std::shared_ptr<const mv3::CommitAction> action) override {
        after_commit_.push_back(std::move(action));
    }

    [[nodiscard]] std::uint64_t layout_serial() const noexcept override { return 0; }

    void commit() {
        const PostgresLayoutSource source(conn_);
        for (const auto& r : read_refs_) {
            std::optional<mv3::RefTuple> actual;
            if (r.kind == rv3::StreamKind::Run) {
                if (const auto ref = source.run_ref(r.subject)) {
                    actual = mv3::RefTuple{ref->sequence, ref->fence, ref->head_id};
                }
            } else if (r.kind == rv3::StreamKind::Relation) {
                if (const auto ref = source.relation_ref(mv3::RelationSubject{r.subject})) {
                    actual = mv3::RefTuple{ref->sequence, std::nullopt, ref->head_id};
                }
            } else {
                if (const auto ref = source.lineage_ref(r.subject)) {
                    actual = mv3::RefTuple{ref->sequence, std::nullopt, ref->head_id};
                }
            }
            if (actual != r.expected) throw std::runtime_error("TestPostgresStage read_ref mismatch");
        }

        for (const auto& [run_ord, lin_ord] : lineage_sets_) {
            const std::string lin_s = std::to_string(lin_ord);
            const std::string run_s = std::to_string(run_ord);
            const auto        res   = exec_pg_params(
                conn_, schema::kUpdateRunLineageSql,
                std::array<detail::PgParam, 2>{detail::PgParam::text(lin_s), detail::PgParam::text(run_s)});
            if (std::strcmp(PQcmdTuples(res.get()), "1") != 0) {
                throw std::runtime_error("TestPostgresStage set_run_lineage conflict");
            }
        }

        for (const auto& [bkey, blob] : shared_blobs_) {
            const std::string own_s   = std::to_string(bkey.owner_ordinal);
            const std::string codec_s = std::to_string(blob.codec);
            const std::string len_s   = std::to_string(blob.raw_bytes_len);
            const std::string depth_s = std::to_string(blob.max_rel_depth);
            (void)exec_pg_params(
                conn_, schema::kUpsertSharedBlobSql,
                std::array<detail::PgParam, 6>{
                    detail::PgParam::text(own_s),
                    detail::PgParam::binary(bkey.digest),
                    detail::PgParam::text(codec_s),
                    detail::PgParam::text(len_s),
                    detail::PgParam::text(depth_s),
                    detail::PgParam::binary(*blob.body),
                });
        }

        for (const auto& [_, st] : appends_) {
            const auto owner = (st.key.kind == rv3::StreamKind::Lineage)
                                   ? source.lineage_owner(st.key.subject)
                                   : source.run_owner(st.key.subject);
            if (!owner) throw std::runtime_error("TestPostgresStage segment subject has no owner");
            const std::string own_s  = std::to_string(*owner);
            const std::string subj_s = std::to_string(st.key.subject);
            const std::string seq_s  = std::to_string(st.key.sequence);
            if (st.key.kind == rv3::StreamKind::Run) {
                (void)exec_pg_params(
                    conn_, schema::kInsertRunSegmentSql,
                    std::array<detail::PgParam, 6>{
                        detail::PgParam::text(own_s),
                        detail::PgParam::text(subj_s),
                        detail::PgParam::text(seq_s),
                        detail::PgParam::binary(st.segment.header),
                        detail::PgParam::binary(st.segment.body),
                        st.peers_column ? detail::PgParam::binary(*st.peers_column)
                                        : detail::PgParam::null(detail::PgWireFormat::Binary),
                    });
            } else if (st.key.kind == rv3::StreamKind::Lineage) {
                const std::string gen_s =
                    st.columns.generation_ordinal ? std::to_string(*st.columns.generation_ordinal) : std::string{};
                (void)exec_pg_params(
                    conn_, schema::kInsertLineageSegmentSql,
                    std::array<detail::PgParam, 7>{
                        detail::PgParam::text(own_s),
                        detail::PgParam::text(subj_s),
                        detail::PgParam::text(seq_s),
                        st.columns.generation_ordinal ? detail::PgParam::text(gen_s) : detail::PgParam::null(),
                        detail::PgParam::binary(st.segment.header),
                        detail::PgParam::binary(st.segment.body),
                        st.peers_column ? detail::PgParam::binary(*st.peers_column)
                                        : detail::PgParam::null(detail::PgWireFormat::Binary),
                    });
            } else {
                const std::string child_s =
                    st.columns.child_run_ordinal ? std::to_string(*st.columns.child_run_ordinal) : std::string{};
                (void)exec_pg_params(
                    conn_, schema::kInsertRelationSegmentSql,
                    std::array<detail::PgParam, 7>{
                        detail::PgParam::text(own_s),
                        detail::PgParam::text(subj_s),
                        detail::PgParam::text(seq_s),
                        st.columns.child_run_ordinal ? detail::PgParam::text(child_s) : detail::PgParam::null(),
                        detail::PgParam::binary(st.segment.header),
                        detail::PgParam::binary(st.segment.body),
                        st.peers_column ? detail::PgParam::binary(*st.peers_column)
                                        : detail::PgParam::null(detail::PgWireFormat::Binary),
                    });
            }
        }

        const auto insert_digests = [&](std::string_view sql, const auto& rows) {
            for (const auto& [k, seq] : rows) {
                const std::string own_s = std::to_string(k.owner);
                const std::string run_s = std::to_string(k.run);
                const std::string seq_s = std::to_string(seq);
                (void)exec_pg_params(
                    conn_, sql,
                    std::array<detail::PgParam, 4>{
                        detail::PgParam::text(own_s),
                        detail::PgParam::text(run_s),
                        detail::PgParam::binary(k.digest),
                        detail::PgParam::text(seq_s),
                    });
            }
        };
        insert_digests(schema::kInsertEffectIdIndexSql, effects_);
        insert_digests(schema::kInsertCapsuleIndexSql, capsules_);
        insert_digests(schema::kInsertSynthesisHeadIndexSql, synthesis_);

        for (const auto& [gk, loc] : generations_) {
            const std::string own_s  = std::to_string(gk.owner);
            const std::string lin_s  = std::to_string(gk.lineage);
            const std::string gen_s  = std::to_string(gk.generation);
            const std::string lseq_s = std::to_string(loc.lineage_segment_sequence);
            const std::string run_s  = std::to_string(loc.run_ordinal);
            const std::string rseq_s = std::to_string(loc.run_segment_sequence);
            (void)exec_pg_params(
                conn_, schema::kInsertGenerationIndexSql,
                std::array<detail::PgParam, 6>{
                    detail::PgParam::text(own_s),
                    detail::PgParam::text(lin_s),
                    detail::PgParam::text(gen_s),
                    detail::PgParam::text(lseq_s),
                    detail::PgParam::text(run_s),
                    detail::PgParam::text(rseq_s),
                });
        }

        for (const auto& ck : children_) {
            const std::string own_s   = std::to_string(ck.owner);
            const std::string par_s   = std::to_string(ck.parent);
            const std::string child_s = std::to_string(ck.child);
            const std::string seq_s   = std::to_string(ck.sequence);
            (void)exec_pg_params(
                conn_, schema::kInsertChildIndexSql,
                std::array<detail::PgParam, 4>{
                    detail::PgParam::text(own_s),
                    detail::PgParam::text(par_s),
                    detail::PgParam::text(child_s),
                    detail::PgParam::text(seq_s),
                });
        }

        for (const auto& mv : run_moves_) {
            const auto owner = source.run_owner(mv.subject);
            ASSERT_TRUE(owner.has_value());
            const std::string own_s     = std::to_string(*owner);
            const std::string subj_s    = std::to_string(mv.subject);
            const std::string seq_s     = std::to_string(mv.next.sequence);
            const std::string fence_s   = std::to_string(mv.next.fence);
            const std::string lseq_s    = mv.next.lease_segment_sequence ? std::to_string(*mv.next.lease_segment_sequence) : std::string{};
            const std::string cseq_s    = mv.next.latest_command_sequence ? std::to_string(*mv.next.latest_command_sequence) : std::string{};
            const std::string from_v2_s = std::to_string(mv.next.from_v2 ? 1 : 0);
            if (!mv.expected) {
                (void)exec_pg_params(
                    conn_, schema::kInsertRunRefIfAbsentSql,
                    std::array<detail::PgParam, 9>{
                        detail::PgParam::text(own_s),
                        detail::PgParam::text(subj_s),
                        detail::PgParam::text(seq_s),
                        detail::PgParam::text(fence_s),
                        detail::PgParam::text(mv.next.head_id),
                        mv.next.lease_id ? detail::PgParam::text(*mv.next.lease_id) : detail::PgParam::null(),
                        mv.next.lease_segment_sequence ? detail::PgParam::text(lseq_s) : detail::PgParam::null(),
                        mv.next.latest_command_sequence ? detail::PgParam::text(cseq_s) : detail::PgParam::null(),
                        detail::PgParam::text(from_v2_s),
                    });
            } else {
                const std::string exp_seq_s   = std::to_string(mv.expected->sequence);
                const std::string exp_fence_s = std::to_string(*mv.expected->fence);
                const auto        res         = exec_pg_params(
                    conn_, schema::kUpdateRunRefCasSql,
                    std::array<detail::PgParam, 12>{
                        detail::PgParam::text(own_s),
                        detail::PgParam::text(subj_s),
                        detail::PgParam::text(seq_s),
                        detail::PgParam::text(fence_s),
                        detail::PgParam::text(mv.next.head_id),
                        mv.next.lease_id ? detail::PgParam::text(*mv.next.lease_id) : detail::PgParam::null(),
                        mv.next.lease_segment_sequence ? detail::PgParam::text(lseq_s) : detail::PgParam::null(),
                        mv.next.latest_command_sequence ? detail::PgParam::text(cseq_s) : detail::PgParam::null(),
                        detail::PgParam::text(from_v2_s),
                        detail::PgParam::text(exp_seq_s),
                        detail::PgParam::text(exp_fence_s),
                        detail::PgParam::text(mv.expected->head_id),
                    });
                if (std::strcmp(PQcmdTuples(res.get()), "1") != 0) {
                    throw std::runtime_error("TestPostgresStage run_ref CAS miss");
                }
            }
        }

        for (const auto& mv : lineage_moves_) {
            const auto owner = source.lineage_owner(mv.subject);
            ASSERT_TRUE(owner.has_value());
            const std::string own_s     = std::to_string(*owner);
            const std::string subj_s    = std::to_string(mv.subject);
            const std::string seq_s     = std::to_string(mv.next.sequence);
            const std::string from_v2_s = std::to_string(mv.next.from_v2 ? 1 : 0);
            if (!mv.expected) {
                (void)exec_pg_params(
                    conn_, schema::kInsertLineageRefIfAbsentSql,
                    std::array<detail::PgParam, 5>{
                        detail::PgParam::text(own_s),
                        detail::PgParam::text(subj_s),
                        detail::PgParam::text(seq_s),
                        detail::PgParam::text(mv.next.head_id),
                        detail::PgParam::text(from_v2_s),
                    });
            } else {
                const std::string exp_seq_s = std::to_string(mv.expected->sequence);
                const auto        res       = exec_pg_params(
                    conn_, schema::kUpdateLineageRefCasSql,
                    std::array<detail::PgParam, 7>{
                        detail::PgParam::text(own_s),
                        detail::PgParam::text(subj_s),
                        detail::PgParam::text(seq_s),
                        detail::PgParam::text(mv.next.head_id),
                        detail::PgParam::text(from_v2_s),
                        detail::PgParam::text(exp_seq_s),
                        detail::PgParam::text(mv.expected->head_id),
                    });
                if (std::strcmp(PQcmdTuples(res.get()), "1") != 0) {
                    throw std::runtime_error("TestPostgresStage lineage_ref CAS miss");
                }
            }
        }

        for (const auto& mv : relation_moves_) {
            const auto owner = source.run_owner(mv.subject);
            ASSERT_TRUE(owner.has_value());
            const std::string own_s     = std::to_string(*owner);
            const std::string subj_s    = std::to_string(mv.subject);
            const std::string seq_s     = std::to_string(mv.next.sequence);
            const std::string from_v2_s = std::to_string(mv.next.from_v2 ? 1 : 0);
            if (!mv.expected) {
                (void)exec_pg_params(
                    conn_, schema::kInsertRelationRefIfAbsentSql,
                    std::array<detail::PgParam, 5>{
                        detail::PgParam::text(own_s),
                        detail::PgParam::text(subj_s),
                        detail::PgParam::text(seq_s),
                        detail::PgParam::text(mv.next.head_id),
                        detail::PgParam::text(from_v2_s),
                    });
            } else {
                const std::string exp_seq_s = std::to_string(mv.expected->sequence);
                const auto        res       = exec_pg_params(
                    conn_, schema::kUpdateRelationRefCasSql,
                    std::array<detail::PgParam, 7>{
                        detail::PgParam::text(own_s),
                        detail::PgParam::text(subj_s),
                        detail::PgParam::text(seq_s),
                        detail::PgParam::text(mv.next.head_id),
                        detail::PgParam::text(from_v2_s),
                        detail::PgParam::text(exp_seq_s),
                        detail::PgParam::text(mv.expected->head_id),
                    });
                if (std::strcmp(PQcmdTuples(res.get()), "1") != 0) {
                    throw std::runtime_error("TestPostgresStage relation_ref CAS miss");
                }
            }
        }

        for (const mv3::SegmentEdge& edge : edges_) {
            const auto dst_opt = [&](rv3::StreamKind kind, const std::string& val) {
                return edge.dst.kind == kind ? detail::PgParam::text(val) : detail::PgParam::null();
            };
            const auto kind_code = [](rv3::StreamKind kind) {
                const auto* e = rv3::find_stream_kind(kind);
                if (!e) throw std::invalid_argument("unknown stream kind");
                return std::to_string(e->code);
            };
            const std::string own_s     = std::to_string(edge.owner);
            const std::string src_k_s   = kind_code(edge.src.kind);
            const std::string src_sub_s = std::to_string(edge.src.subject);
            const std::string src_seq_s = std::to_string(edge.src.sequence);
            const std::string dst_k_s   = kind_code(edge.dst.kind);
            const std::string dst_sub_s = std::to_string(edge.dst.subject);
            const std::string dst_seq_s = std::to_string(edge.dst.sequence);
            const std::string ek_s      = std::to_string(static_cast<std::uint64_t>(edge.kind));
            (void)exec_pg_params(
                conn_, schema::kInsertSegmentEdgeSql,
                std::array<detail::PgParam, 14>{
                    detail::PgParam::text(own_s),
                    detail::PgParam::text(src_k_s),
                    detail::PgParam::text(src_sub_s),
                    detail::PgParam::text(src_seq_s),
                    detail::PgParam::text(dst_k_s),
                    detail::PgParam::text(dst_sub_s),
                    detail::PgParam::text(dst_seq_s),
                    detail::PgParam::text(ek_s),
                    dst_opt(rv3::StreamKind::Run, dst_sub_s),
                    dst_opt(rv3::StreamKind::Run, dst_seq_s),
                    dst_opt(rv3::StreamKind::Relation, dst_sub_s),
                    dst_opt(rv3::StreamKind::Relation, dst_seq_s),
                    dst_opt(rv3::StreamKind::Lineage, dst_sub_s),
                    dst_opt(rv3::StreamKind::Lineage, dst_seq_s),
                });
        }

        for (const mv3::SegmentBlobEdge& edge : segment_blob_edges_) {
            const auto* k_entry = rv3::find_stream_kind(edge.src_stream_kind);
            if (!k_entry) throw std::invalid_argument("unknown stream kind");
            const std::string own_s  = std::to_string(edge.owner_ordinal);
            const std::string kind_s = std::to_string(k_entry->code);
            const std::string subj_s = std::to_string(edge.src_subject_ordinal);
            const std::string seq_s  = std::to_string(edge.src_sequence);
            (void)exec_pg_params(
                conn_, schema::kInsertSegmentBlobEdgeSql,
                std::array<detail::PgParam, 5>{
                    detail::PgParam::text(own_s),
                    detail::PgParam::text(kind_s),
                    detail::PgParam::text(subj_s),
                    detail::PgParam::text(seq_s),
                    detail::PgParam::binary(edge.blob_digest),
                });
        }

        if (owns_tx_) {
            exec_pg(conn_, schema::kCommitSql);
        }
        committed_ = true;
        for (const auto& action : after_commit_) {
            action->run();
        }
    }

private:
    struct StagedSeg {
        rv3::SegmentKey            key;
        rv3::Segment               segment;
        mv3::SegmentColumns        columns;
        std::optional<std::string> peers_column;
    };

    PGconn* conn_      = nullptr;
    bool    owns_tx_   = false;
    bool    committed_ = false;
    std::map<std::string, std::uint64_t>                      owner_cache_;
    std::map<mv3::V3OwnerIdKey, std::uint64_t, mv3::V3KeyLess> run_cache_;
    std::map<mv3::V3OwnerIdKey, std::uint64_t, mv3::V3KeyLess> lin_cache_;
    std::map<std::uint64_t, std::uint64_t>                    lineage_sets_;
    std::map<mv3::StreamId, StagedSeg, mv3::V3KeyLess>        appends_;
    std::map<mv3::V3RunDigestKey, std::uint64_t, mv3::V3KeyLess> effects_;
    std::map<mv3::V3RunDigestKey, std::uint64_t, mv3::V3KeyLess> capsules_;
    std::map<mv3::V3RunDigestKey, std::uint64_t, mv3::V3KeyLess> synthesis_;
    std::map<mv3::V3GenerationKey, mv3::GenerationLocator, mv3::V3KeyLess> generations_;
    std::set<mv3::V3ChildKey, mv3::V3KeyLess>                 children_;
    std::set<mv3::SegmentEdge>                                edges_;
    std::map<mv3::SharedBlobKey, mv3::SharedBlobRow, mv3::V3KeyLess> shared_blobs_;
    std::set<mv3::SegmentBlobEdge, mv3::V3KeyLess>            segment_blob_edges_;
    std::vector<mv3::V3RefMove<mv3::RunRef>>                  run_moves_;
    std::vector<mv3::V3RefMove<mv3::RelationRef>>             relation_moves_;
    std::vector<mv3::V3RefMove<mv3::LineageRef>>              lineage_moves_;
    std::vector<mv3::V3ReadRef>                               read_refs_;
    std::vector<std::shared_ptr<const mv3::CommitAction>>     after_commit_;
};

std::string decode_hex(std::string_view hex_str) {
    if (hex_str.size() % 2 != 0) throw std::invalid_argument("odd hex length");
    auto nibble = [](char c) -> unsigned {
        if (c >= '0' && c <= '9') return static_cast<unsigned>(c - '0');
        if (c >= 'a' && c <= 'f') return static_cast<unsigned>(c - 'a' + 10);
        if (c >= 'A' && c <= 'F') return static_cast<unsigned>(c - 'A' + 10);
        throw std::invalid_argument("invalid hex character");
    };
    std::string out;
    out.reserve(hex_str.size() / 2);
    for (std::size_t i = 0; i < hex_str.size(); i += 2) {
        out.push_back(static_cast<char>((nibble(hex_str[i]) << 4u) | nibble(hex_str[i + 1])));
    }
    return out;
}

std::optional<std::uint64_t> parse_opt_u64_tok(std::string_view tok) {
    return tok == "-" ? std::nullopt : std::optional<std::uint64_t>(parse_u64_text(tok));
}

std::optional<std::string> parse_opt_hex_tok(std::string_view tok) {
    return tok == "-" ? std::nullopt : std::optional<std::string>(decode_hex(tok));
}

std::vector<std::string_view> split_spaces(std::string_view line) {
    std::vector<std::string_view> parts;
    std::size_t pos = 0;
    while (pos <= line.size()) {
        const std::size_t next = line.find(' ', pos);
        if (next == std::string_view::npos) {
            parts.push_back(line.substr(pos));
            break;
        }
        parts.push_back(line.substr(pos, next - pos));
        pos = next + 1;
    }
    return parts;
}

std::string_view strip_prefix(std::string_view tok, std::string_view prefix) {
    if (tok.substr(0, prefix.size()) != prefix) {
        throw std::invalid_argument("missing prefix '" + std::string(prefix) + "' in '" + std::string(tok) + "'");
    }
    return tok.substr(prefix.size());
}

rv3::StreamKind parse_stream_kind(std::string_view name) {
    for (const rv3::StreamKind k : {rv3::StreamKind::Run, rv3::StreamKind::Relation, rv3::StreamKind::Lineage}) {
        const auto* e = rv3::find_stream_kind(k);
        if (e && e->name == name) return k;
    }
    throw std::invalid_argument("unknown stream kind name: " + std::string(name));
}

struct ParsedSegment {
    std::string                  header;
    std::string                  body;
    std::optional<std::uint64_t> child;
    std::optional<std::uint64_t> generation;
    std::optional<std::string>   peers_blob;
};

struct ParsedLayout {
    std::string                                             raw_text;
    std::uint64_t                                           next_owner   = 1;
    std::uint64_t                                           next_run     = 1;
    std::uint64_t                                           next_lineage = 1;
    std::map<std::uint64_t, std::string>                    owners_by_ord;
    std::map<std::uint64_t, std::pair<std::uint64_t, std::string>> runs_by_ord;
    std::map<std::uint64_t, std::pair<std::uint64_t, std::string>> lineages_by_ord;
    std::map<std::uint64_t, std::optional<std::uint64_t>>   run_lineages;
    std::map<std::uint64_t, mv3::RunRef>                    run_refs;
    std::map<std::uint64_t, mv3::RelationRef>               relation_refs;
    std::map<std::uint64_t, mv3::LineageRef>                lineage_refs;
    std::map<mv3::StreamId, std::vector<ParsedSegment>>     streams;

    using DigestKey     = std::tuple<std::uint64_t, std::uint64_t, std::string>;
    using GenerationKey = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;
    using ChildKey      = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t>;
    struct ParsedSharedBlob {
        std::uint64_t                      codec         = 0;
        std::uint64_t                      raw_bytes_len = 0;
        std::uint64_t                      max_rel_depth = 0;
        std::shared_ptr<const std::string> body;
    };
    using SharedBlobKey = std::pair<std::uint64_t, std::string>;
    using BlobEdgeKey   = std::tuple<std::uint64_t, rv3::StreamKind, std::uint64_t, std::uint64_t, std::string>;
    std::map<DigestKey, std::uint64_t>                      effects;
    std::map<DigestKey, std::uint64_t>                      capsules;
    std::map<DigestKey, std::uint64_t>                      synthesis;
    std::map<GenerationKey, mv3::GenerationLocator>         generations;
    std::set<ChildKey>                                      children;
    std::map<SharedBlobKey, ParsedSharedBlob>               shared_blobs;
    std::set<BlobEdgeKey>                                   segment_blob_edges;
};

ParsedLayout parse_layout_description(std::string_view desc) {
    ParsedLayout out;
    out.raw_text = std::string(desc);
    std::optional<mv3::StreamId> active_stream;
    std::size_t pos = 0;
    while (pos < desc.size()) {
        std::size_t eol = desc.find('\n', pos);
        if (eol == std::string_view::npos) eol = desc.size();
        const std::string_view line = desc.substr(pos, eol - pos);
        pos = eol + 1;
        if (line.empty()) continue;

        if (line.substr(0, 2) == "  ") {
            const auto t = split_spaces(line.substr(2));
            ParsedSegment seg;
            seg.header     = decode_hex(strip_prefix(t[2], "header="));
            seg.body       = decode_hex(strip_prefix(t[3], "body="));
            seg.child      = parse_opt_u64_tok(strip_prefix(t[4], "child="));
            seg.generation = parse_opt_u64_tok(strip_prefix(t[5], "generation="));
            seg.peers_blob = parse_opt_hex_tok(strip_prefix(t[6], "peers="));
            out.streams[*active_stream].push_back(std::move(seg));
            continue;
        }
        active_stream.reset();

        const auto t = split_spaces(line);
        if (t[0] == "counters") {
            out.next_owner   = parse_u64_text(strip_prefix(t[1], "owner="));
            out.next_run     = parse_u64_text(strip_prefix(t[2], "run="));
            out.next_lineage = parse_u64_text(strip_prefix(t[3], "lineage="));
        } else if (t[0] == "owner") {
            out.owners_by_ord[parse_u64_text(t[1])] = decode_hex(t[2]);
        } else if (t[0] == "run_key") {
            out.runs_by_ord[parse_u64_text(t[4])] = {parse_u64_text(t[1]), decode_hex(t[2])};
        } else if (t[0] == "lineage_key") {
            out.lineages_by_ord[parse_u64_text(t[4])] = {parse_u64_text(t[1]), decode_hex(t[2])};
        } else if (t[0] == "run") {
            out.run_lineages[parse_u64_text(t[1])] = parse_opt_u64_tok(strip_prefix(t[3], "lineage="));
        } else if (t[0] == "run_ref") {
            mv3::RunRef ref;
            ref.sequence                = parse_u64_text(strip_prefix(t[2], "seq="));
            ref.fence                   = parse_u64_text(strip_prefix(t[3], "fence="));
            ref.head_id                 = decode_hex(strip_prefix(t[4], "head="));
            ref.lease_id                = parse_opt_hex_tok(strip_prefix(t[5], "lease="));
            ref.lease_segment_sequence  = parse_opt_u64_tok(strip_prefix(t[6], "lease_seq="));
            ref.latest_command_sequence = parse_opt_u64_tok(strip_prefix(t[7], "command="));
            ref.from_v2                 = parse_u64_text(strip_prefix(t[8], "v2=")) != 0;
            out.run_refs[parse_u64_text(t[1])] = std::move(ref);
        } else if (t[0] == "relation_ref") {
            mv3::RelationRef ref;
            ref.sequence = parse_u64_text(strip_prefix(t[2], "seq="));
            ref.head_id  = decode_hex(strip_prefix(t[3], "head="));
            ref.from_v2  = parse_u64_text(strip_prefix(t[4], "v2=")) != 0;
            out.relation_refs[parse_u64_text(t[1])] = std::move(ref);
        } else if (t[0] == "lineage_ref") {
            mv3::LineageRef ref;
            ref.sequence = parse_u64_text(strip_prefix(t[2], "seq="));
            ref.head_id  = decode_hex(strip_prefix(t[3], "head="));
            ref.from_v2  = parse_u64_text(strip_prefix(t[4], "v2=")) != 0;
            out.lineage_refs[parse_u64_text(t[1])] = std::move(ref);
        } else if (t[0] == "stream") {
            active_stream = mv3::StreamId{parse_stream_kind(t[1]), parse_u64_text(t[2])};
            (void)out.streams[*active_stream];
        } else if (t[0] == "effect") {
            out.effects[{parse_u64_text(t[1]), parse_u64_text(t[2]), decode_hex(t[3])}] = parse_u64_text(t[5]);
        } else if (t[0] == "capsule") {
            out.capsules[{parse_u64_text(t[1]), parse_u64_text(t[2]), decode_hex(t[3])}] = parse_u64_text(t[5]);
        } else if (t[0] == "synthesis") {
            out.synthesis[{parse_u64_text(t[1]), parse_u64_text(t[2]), decode_hex(t[3])}] = parse_u64_text(t[5]);
        } else if (t[0] == "generation") {
            out.generations[{parse_u64_text(t[1]), parse_u64_text(t[2]), parse_u64_text(t[3])}] =
                mv3::GenerationLocator{parse_u64_text(t[5]), parse_u64_text(t[6]), parse_u64_text(t[7])};
        } else if (t[0] == "child") {
            out.children.emplace(parse_u64_text(t[1]), parse_u64_text(t[2]), parse_u64_text(t[3]),
                                 parse_u64_text(t[4]));
        } else if (t[0] == "shared_blob") {
            ParsedLayout::ParsedSharedBlob blob;
            blob.codec          = parse_u64_text(strip_prefix(t[3], "codec="));
            blob.raw_bytes_len  = parse_u64_text(strip_prefix(t[4], "len="));
            blob.max_rel_depth  = parse_u64_text(strip_prefix(t[5], "depth="));
            const auto body_opt = parse_opt_hex_tok(strip_prefix(t[6], "body="));
            if (body_opt) {
                blob.body = std::make_shared<const std::string>(*body_opt);
            }
            out.shared_blobs.emplace(ParsedLayout::SharedBlobKey{parse_u64_text(t[1]), decode_hex(t[2])},
                                     std::move(blob));
        } else if (t[0] == "segment_blob_edge") {
            out.segment_blob_edges.emplace(parse_u64_text(t[1]), parse_stream_kind(t[2]), parse_u64_text(t[3]),
                                           parse_u64_text(t[4]), decode_hex(t[5]));
        }
    }
    return out;
}

// Logical normalized view of either MemoryV3Layout or PostgreSQL v3 tables: ordinals are replaced
// everywhere by their logical identities `(owner_scope, id)`.
struct LogicalPeer {
    rv3::StreamKind kind = rv3::StreamKind::Run;
    std::string     owner_scope;
    std::string     subject_id;
    std::uint64_t   sequence = 0;
    auto operator<=>(const LogicalPeer&) const = default;
    bool operator==(const LogicalPeer&) const  = default;
};

struct LogicalSegment {
    std::string                header;
    std::string                body;
    std::optional<std::string> child_run_id;
    std::optional<std::uint64_t> generation_ordinal;
    std::vector<LogicalPeer>   peers;
    bool operator==(const LogicalSegment&) const = default;
};

struct LogicalLayoutView {
    std::set<std::string>                                    owners;
    std::map<std::pair<std::string, std::string>, std::optional<std::string>> runs;
    std::set<std::pair<std::string, std::string>>            lineages;
    std::map<std::pair<std::string, std::string>, mv3::RunRef>      run_refs;
    std::map<std::pair<std::string, std::string>, mv3::RelationRef> relation_refs;
    std::map<std::pair<std::string, std::string>, mv3::LineageRef>  lineage_refs;
    using StreamKey   = std::tuple<rv3::StreamKind, std::string, std::string>;
    using DigestKey   = std::tuple<std::string, std::string, std::string>;
    using GenKey      = std::tuple<std::string, std::string, std::uint64_t>;
    using GenTarget   = std::tuple<std::uint64_t, std::string, std::uint64_t>;
    using ChildRowKey = std::tuple<std::string, std::string, std::string, std::uint64_t>;
    struct LogicalSharedBlob {
        std::uint64_t codec         = 0;
        std::uint64_t raw_bytes_len = 0;
        std::uint64_t max_rel_depth = 0;
        std::string   body;
        bool operator==(const LogicalSharedBlob&) const = default;
    };
    using SharedBlobKey  = std::pair<std::string, std::string>;
    using BlobEdgeRowKey = std::tuple<std::string, rv3::StreamKind, std::string, std::string, std::uint64_t, std::string>;
    std::map<StreamKey, std::map<std::uint64_t, LogicalSegment>> streams;
    std::map<DigestKey, std::uint64_t>                           effects;
    std::map<DigestKey, std::uint64_t>                           capsules;
    std::map<DigestKey, std::uint64_t>                           synthesis;
    std::map<GenKey, GenTarget>                                  generations;
    std::set<ChildRowKey>                                        children;
    std::map<SharedBlobKey, LogicalSharedBlob>                   shared_blobs;
    std::set<BlobEdgeRowKey>                                     segment_blob_edges;
};

LogicalLayoutView normalize_parsed_layout(const ParsedLayout& p) {
    LogicalLayoutView v;
    const auto owner_name = [&](std::uint64_t o) -> const std::string& { return p.owners_by_ord.at(o); };
    const auto run_id_of  = [&](std::uint64_t r) -> const std::string& { return p.runs_by_ord.at(r).second; };
    const auto lin_id_of  = [&](std::uint64_t l) -> const std::string& { return p.lineages_by_ord.at(l).second; };

    for (const auto& [_, name] : p.owners_by_ord) v.owners.insert(name);
    for (const auto& [r_ord, pair] : p.runs_by_ord) {
        const auto& own   = owner_name(pair.first);
        const auto  l_opt = p.run_lineages.at(r_ord);
        v.runs.emplace(std::make_pair(own, pair.second), l_opt ? std::optional<std::string>(lin_id_of(*l_opt)) : std::nullopt);
    }
    for (const auto& [_, pair] : p.lineages_by_ord) {
        v.lineages.emplace(owner_name(pair.first), pair.second);
    }
    for (const auto& [r_ord, ref] : p.run_refs) {
        const auto& [o_ord, rid] = p.runs_by_ord.at(r_ord);
        v.run_refs.emplace(std::make_pair(owner_name(o_ord), rid), ref);
    }
    for (const auto& [r_ord, ref] : p.relation_refs) {
        const auto& [o_ord, rid] = p.runs_by_ord.at(r_ord);
        v.relation_refs.emplace(std::make_pair(owner_name(o_ord), rid), ref);
    }
    for (const auto& [l_ord, ref] : p.lineage_refs) {
        const auto& [o_ord, lid] = p.lineages_by_ord.at(l_ord);
        v.lineage_refs.emplace(std::make_pair(owner_name(o_ord), lid), ref);
    }
    const auto resolve_stream = [&](rv3::StreamKind kind, std::uint64_t subj) -> std::pair<std::string, std::string> {
        if (kind == rv3::StreamKind::Lineage) {
            const auto& [o_ord, lid] = p.lineages_by_ord.at(subj);
            return {owner_name(o_ord), lid};
        }
        const auto& [o_ord, rid] = p.runs_by_ord.at(subj);
        return {owner_name(o_ord), rid};
    };
    for (const auto& [id, segs] : p.streams) {
        const auto [own, sid] = resolve_stream(id.kind, id.subject);
        auto& dst = v.streams[{id.kind, own, sid}];
        for (std::size_t idx = 0; idx < segs.size(); ++idx) {
            const ParsedSegment& ps = segs[idx];
            LogicalSegment       ls;
            ls.header             = ps.header;
            ls.body               = ps.body;
            ls.child_run_id       = ps.child ? std::optional<std::string>(run_id_of(*ps.child)) : std::nullopt;
            ls.generation_ordinal = ps.generation;
            if (ps.peers_blob) {
                for (const auto& tp : rv3::decode_transaction_peers(*ps.peers_blob)) {
                    const auto [p_own, p_sid] = resolve_stream(tp.kind, tp.subject);
                    ls.peers.push_back(LogicalPeer{tp.kind, p_own, p_sid, tp.sequence});
                }
            }
            dst.emplace(static_cast<std::uint64_t>(idx + 1), std::move(ls));
        }
    }
    for (const auto& [k, seq] : p.effects) {
        v.effects.emplace(LogicalLayoutView::DigestKey{owner_name(std::get<0>(k)), run_id_of(std::get<1>(k)), std::get<2>(k)}, seq);
    }
    for (const auto& [k, seq] : p.capsules) {
        v.capsules.emplace(LogicalLayoutView::DigestKey{owner_name(std::get<0>(k)), run_id_of(std::get<1>(k)), std::get<2>(k)}, seq);
    }
    for (const auto& [k, seq] : p.synthesis) {
        v.synthesis.emplace(LogicalLayoutView::DigestKey{owner_name(std::get<0>(k)), run_id_of(std::get<1>(k)), std::get<2>(k)}, seq);
    }
    for (const auto& [k, loc] : p.generations) {
        v.generations.emplace(
            LogicalLayoutView::GenKey{owner_name(std::get<0>(k)), lin_id_of(std::get<1>(k)), std::get<2>(k)},
            LogicalLayoutView::GenTarget{loc.lineage_segment_sequence, run_id_of(loc.run_ordinal), loc.run_segment_sequence});
    }
    for (const auto& k : p.children) {
        v.children.emplace(owner_name(std::get<0>(k)), run_id_of(std::get<1>(k)), run_id_of(std::get<2>(k)), std::get<3>(k));
    }
    for (const auto& [bkey, blob] : p.shared_blobs) {
        v.shared_blobs.emplace(
            LogicalLayoutView::SharedBlobKey{owner_name(bkey.first), bkey.second},
            LogicalLayoutView::LogicalSharedBlob{blob.codec, blob.raw_bytes_len, blob.max_rel_depth,
                                                 blob.body ? *blob.body : std::string{}});
    }
    for (const auto& ek : p.segment_blob_edges) {
        const auto [s_own, s_sid] = resolve_stream(std::get<1>(ek), std::get<2>(ek));
        v.segment_blob_edges.emplace(owner_name(std::get<0>(ek)), std::get<1>(ek), s_own, s_sid, std::get<3>(ek),
                                     std::get<4>(ek));
    }
    return v;
}

ParsedLayout read_postgres_raw_layout(PGconn* conn) {
    ParsedLayout out;
    const PostgresLayoutSource source(conn);
    // The database assigns ordinals at insert, so this layout has no counter; the next_* fields stay unused here.

    {
        const auto r = exec_pg(conn, "SELECT ordinal, owner_scope FROM neograph_program_v3_owner ORDER BY ordinal ASC");
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            out.owners_by_ord[pg_u64(r.get(), i, 0)] = pg_text(r.get(), i, 1);
        }
    }
    {
        const auto r = exec_pg(conn, "SELECT ordinal, owner_ordinal, lineage_ordinal, run_id FROM neograph_program_v3_run ORDER BY ordinal ASC");
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            const auto ord = pg_u64(r.get(), i, 0);
            const auto own = pg_u64(r.get(), i, 1);
            out.runs_by_ord[ord]  = {own, pg_text(r.get(), i, 3)};
            out.run_lineages[ord] = pg_opt_u64(r.get(), i, 2);
        }
    }
    {
        const auto r = exec_pg(conn, "SELECT ordinal, owner_ordinal, lineage_id FROM neograph_program_v3_lineage ORDER BY ordinal ASC");
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            out.lineages_by_ord[pg_u64(r.get(), i, 0)] = {pg_u64(r.get(), i, 1), pg_text(r.get(), i, 2)};
        }
    }
    {
        const auto r = exec_pg(conn, "SELECT run_ordinal, sequence, fence, head_id, lease_id, lease_segment_sequence, latest_command_sequence, from_v2 FROM neograph_program_v3_run_ref");
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            mv3::RunRef ref;
            ref.sequence                = pg_u64(r.get(), i, 1);
            ref.fence                   = pg_u64(r.get(), i, 2);
            ref.head_id                 = pg_text(r.get(), i, 3);
            ref.lease_id                = pg_opt_text(r.get(), i, 4);
            ref.lease_segment_sequence  = pg_opt_u64(r.get(), i, 5);
            ref.latest_command_sequence = pg_opt_u64(r.get(), i, 6);
            ref.from_v2                 = pg_u64(r.get(), i, 7) != 0;
            out.run_refs[pg_u64(r.get(), i, 0)] = std::move(ref);
        }
    }
    {
        const auto r = exec_pg(conn, "SELECT parent_run_ordinal, sequence, head_id, from_v2 FROM neograph_program_v3_relation_ref");
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            mv3::RelationRef ref;
            ref.sequence = pg_u64(r.get(), i, 1);
            ref.head_id  = pg_text(r.get(), i, 2);
            ref.from_v2  = pg_u64(r.get(), i, 3) != 0;
            out.relation_refs[pg_u64(r.get(), i, 0)] = std::move(ref);
        }
    }
    {
        const auto r = exec_pg(conn, "SELECT lineage_ordinal, sequence, head_id, from_v2 FROM neograph_program_v3_lineage_ref");
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            mv3::LineageRef ref;
            ref.sequence = pg_u64(r.get(), i, 1);
            ref.head_id  = pg_text(r.get(), i, 2);
            ref.from_v2  = pg_u64(r.get(), i, 3) != 0;
            out.lineage_refs[pg_u64(r.get(), i, 0)] = std::move(ref);
        }
    }
    {
        const auto r = exec_pg_params(
            conn, "SELECT run_ordinal, sequence, header, body, peers FROM neograph_program_v3_run_segment ORDER BY run_ordinal ASC, sequence ASC",
            {}, detail::PgWireFormat::Binary);
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            ParsedSegment seg;
            seg.header     = pg_binary_bytes(r.get(), i, 2);
            seg.body       = pg_binary_bytes(r.get(), i, 3);
            seg.peers_blob = pg_opt_binary_bytes(r.get(), i, 4);
            out.streams[{rv3::StreamKind::Run, pg_binary_u64(r.get(), i, 0)}].push_back(std::move(seg));
        }
    }
    {
        const auto r = exec_pg_params(
            conn, "SELECT parent_run_ordinal, sequence, child_run_ordinal, header, body, peers FROM neograph_program_v3_relation_segment ORDER BY parent_run_ordinal ASC, sequence ASC",
            {}, detail::PgWireFormat::Binary);
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            ParsedSegment seg;
            seg.child      = pg_opt_binary_u64(r.get(), i, 2);
            seg.header     = pg_binary_bytes(r.get(), i, 3);
            seg.body       = pg_binary_bytes(r.get(), i, 4);
            seg.peers_blob = pg_opt_binary_bytes(r.get(), i, 5);
            out.streams[{rv3::StreamKind::Relation, pg_binary_u64(r.get(), i, 0)}].push_back(std::move(seg));
        }
    }
    {
        const auto r = exec_pg_params(
            conn, "SELECT lineage_ordinal, sequence, generation_ordinal, header, body, peers FROM neograph_program_v3_lineage_segment ORDER BY lineage_ordinal ASC, sequence ASC",
            {}, detail::PgWireFormat::Binary);
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            ParsedSegment seg;
            seg.generation = pg_opt_binary_u64(r.get(), i, 2);
            seg.header     = pg_binary_bytes(r.get(), i, 3);
            seg.body       = pg_binary_bytes(r.get(), i, 4);
            seg.peers_blob = pg_opt_binary_bytes(r.get(), i, 5);
            out.streams[{rv3::StreamKind::Lineage, pg_binary_u64(r.get(), i, 0)}].push_back(std::move(seg));
        }
    }
    {
        const auto r = exec_pg_params(
            conn, "SELECT owner_ordinal, run_ordinal, digest, sequence FROM neograph_program_v3_effect_id_index",
            {}, detail::PgWireFormat::Binary);
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            out.effects[{pg_binary_u64(r.get(), i, 0), pg_binary_u64(r.get(), i, 1), pg_binary_bytes(r.get(), i, 2)}] =
                pg_binary_u64(r.get(), i, 3);
        }
    }
    {
        const auto r = exec_pg_params(
            conn, "SELECT owner_ordinal, run_ordinal, digest, sequence FROM neograph_program_v3_capsule_index",
            {}, detail::PgWireFormat::Binary);
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            out.capsules[{pg_binary_u64(r.get(), i, 0), pg_binary_u64(r.get(), i, 1), pg_binary_bytes(r.get(), i, 2)}] =
                pg_binary_u64(r.get(), i, 3);
        }
    }
    {
        const auto r = exec_pg_params(
            conn, "SELECT owner_ordinal, run_ordinal, digest, sequence FROM neograph_program_v3_synthesis_head_index",
            {}, detail::PgWireFormat::Binary);
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            out.synthesis[{pg_binary_u64(r.get(), i, 0), pg_binary_u64(r.get(), i, 1), pg_binary_bytes(r.get(), i, 2)}] =
                pg_binary_u64(r.get(), i, 3);
        }
    }
    {
        const auto r = exec_pg(conn, "SELECT owner_ordinal, lineage_ordinal, generation_ordinal, lineage_segment_sequence, run_ordinal, run_segment_sequence FROM neograph_program_v3_generation_index");
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            out.generations[{pg_u64(r.get(), i, 0), pg_u64(r.get(), i, 1), pg_u64(r.get(), i, 2)}] =
                mv3::GenerationLocator{pg_u64(r.get(), i, 3), pg_u64(r.get(), i, 4), pg_u64(r.get(), i, 5)};
        }
    }
    {
        const auto r = exec_pg(conn, "SELECT owner_ordinal, parent_run_ordinal, child_run_ordinal, sequence FROM neograph_program_v3_child_index");
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            out.children.emplace(pg_u64(r.get(), i, 0), pg_u64(r.get(), i, 1), pg_u64(r.get(), i, 2), pg_u64(r.get(), i, 3));
        }
    }
    {
        const auto r = exec_pg_params(
            conn,
            "SELECT owner_ordinal, digest, codec, raw_bytes_len, max_rel_depth, body FROM neograph_program_v3_shared_blob ORDER BY owner_ordinal ASC, digest ASC",
            {}, detail::PgWireFormat::Binary);
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            ParsedLayout::ParsedSharedBlob blob;
            blob.codec         = pg_binary_u64(r.get(), i, 2);
            blob.raw_bytes_len = pg_binary_u64(r.get(), i, 3);
            blob.max_rel_depth = pg_binary_u64(r.get(), i, 4);
            blob.body          = std::make_shared<const std::string>(pg_binary_bytes(r.get(), i, 5));
            out.shared_blobs.emplace(
                ParsedLayout::SharedBlobKey{pg_binary_u64(r.get(), i, 0), pg_binary_bytes(r.get(), i, 1)},
                std::move(blob));
        }
    }
    {
        const auto r = exec_pg_params(
            conn,
            "SELECT owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, blob_digest FROM neograph_program_v3_segment_blob_edge ORDER BY owner_ordinal ASC, src_stream_kind ASC, src_subject_ordinal ASC, src_sequence ASC, blob_digest ASC",
            {}, detail::PgWireFormat::Binary);
        for (int i = 0; i < PQntuples(r.get()); ++i) {
            const auto code = static_cast<std::uint32_t>(pg_binary_u64(r.get(), i, 1));
            const auto* entry = rv3::find_stream_kind_code(code);
            if (!entry) throw std::runtime_error("unknown stream_kind code in segment_blob_edge: " + std::to_string(code));
            out.segment_blob_edges.emplace(
                pg_binary_u64(r.get(), i, 0),
                entry->kind,
                pg_binary_u64(r.get(), i, 2),
                pg_binary_u64(r.get(), i, 3),
                pg_binary_bytes(r.get(), i, 4));
        }
    }
    return out;
}

void expect_logical_layouts_equal(PGconn* conn, std::string_view mem_desc, const std::string& label) {
    const LogicalLayoutView pg  = normalize_parsed_layout(read_postgres_raw_layout(conn));
    const LogicalLayoutView mem = normalize_parsed_layout(parse_layout_description(mem_desc));
    EXPECT_EQ(pg.owners, mem.owners) << label;
    EXPECT_EQ(pg.runs, mem.runs) << label;
    EXPECT_EQ(pg.lineages, mem.lineages) << label;
    EXPECT_EQ(pg.run_refs, mem.run_refs) << label;
    EXPECT_EQ(pg.relation_refs, mem.relation_refs) << label;
    EXPECT_EQ(pg.lineage_refs, mem.lineage_refs) << label;
    EXPECT_EQ(pg.streams, mem.streams) << label;
    EXPECT_EQ(pg.effects, mem.effects) << label;
    EXPECT_EQ(pg.capsules, mem.capsules) << label;
    EXPECT_EQ(pg.synthesis, mem.synthesis) << label;
    EXPECT_EQ(pg.generations, mem.generations) << label;
    EXPECT_EQ(pg.children, mem.children) << label;
    EXPECT_EQ(pg.shared_blobs, mem.shared_blobs) << label;
    EXPECT_EQ(pg.segment_blob_edges, mem.segment_blob_edges) << label;
}

struct MemToPgOrdinalMap {
    std::map<std::uint64_t, std::uint64_t> owner;
    std::map<std::uint64_t, std::uint64_t> lineage;
    std::map<std::uint64_t, std::uint64_t> run;
};

void sync_layout_delta_to_postgres(PGconn* conn, MemToPgOrdinalMap& map, const ParsedLayout& prev,
                                   const ParsedLayout& cur) {
    if (prev.raw_text == cur.raw_text) return;

    const bool need_ordinals =
        cur.next_owner > prev.next_owner || cur.next_lineage > prev.next_lineage || cur.next_run > prev.next_run;
    bool need_run_lineages = false;
    for (const auto& [m_run, m_lin_opt] : cur.run_lineages) {
        if (!m_lin_opt) continue;
        const auto it = prev.run_lineages.find(m_run);
        if (it == prev.run_lineages.end() || it->second != m_lin_opt) {
            need_run_lineages = true;
            break;
        }
    }
    if (need_ordinals || need_run_lineages) {
        TestPostgresStage ord_stage(conn);
        for (std::uint64_t o = prev.next_owner; o < cur.next_owner; ++o) {
            map.owner[o] = ord_stage.owner_ordinal(cur.owners_by_ord.at(o));
        }
        for (std::uint64_t l = prev.next_lineage; l < cur.next_lineage; ++l) {
            const auto& [m_own, id] = cur.lineages_by_ord.at(l);
            map.lineage[l] = ord_stage.lineage_ordinal(map.owner.at(m_own), id);
        }
        for (std::uint64_t r = prev.next_run; r < cur.next_run; ++r) {
            const auto& [m_own, id] = cur.runs_by_ord.at(r);
            map.run[r] = ord_stage.run_ordinal(map.owner.at(m_own), id);
        }
        for (const auto& [m_run, m_lin_opt] : cur.run_lineages) {
            if (!m_lin_opt) continue;
            const auto it = prev.run_lineages.find(m_run);
            if (it == prev.run_lineages.end() || it->second != m_lin_opt) {
                ord_stage.set_run_lineage(map.run.at(m_run), map.lineage.at(*m_lin_opt));
            }
        }
        ord_stage.commit();
    }

    const auto remap_subj = [&](rv3::StreamKind kind, std::uint64_t m_subj) {
        return (kind == rv3::StreamKind::Lineage) ? map.lineage.at(m_subj) : map.run.at(m_subj);
    };

    struct NewSeg {
        rv3::SegmentKey                   m_key;
        ParsedSegment                     parsed;
        std::vector<rv3::TransactionPeer> m_peers;
    };
    std::vector<NewSeg>                   new_segs;
    std::map<rv3::SegmentKey, std::size_t> seg_index;
    std::map<mv3::StreamId, std::uint64_t> committed_seq;

    for (const auto& [m_id, segs] : cur.streams) {
        const auto          prev_it  = prev.streams.find(m_id);
        const std::uint64_t prev_len = prev_it == prev.streams.end() ? 0 : prev_it->second.size();
        committed_seq[m_id]          = prev_len;
        for (std::uint64_t seq = prev_len + 1; seq <= segs.size(); ++seq) {
            const ParsedSegment&              ps = segs[static_cast<std::size_t>(seq - 1)];
            std::vector<rv3::TransactionPeer> decoded_peers;
            if (ps.peers_blob) {
                decoded_peers = rv3::decode_transaction_peers(*ps.peers_blob);
            }
            const rv3::SegmentKey m_key{m_id.kind, m_id.subject, seq};
            seg_index.emplace(m_key, new_segs.size());
            new_segs.push_back(NewSeg{m_key, ps, std::move(decoded_peers)});
        }
    }

    const PostgresLayoutSource source(conn);
    if (!new_segs.empty()) {
        std::vector<std::size_t> uf(new_segs.size());
        std::iota(uf.begin(), uf.end(), 0);
        std::function<std::size_t(std::size_t)> find_root = [&](std::size_t x) -> std::size_t {
            return uf[x] == x ? x : (uf[x] = find_root(uf[x]));
        };
        const auto unite = [&](std::size_t a, std::size_t b) {
            a = find_root(a);
            b = find_root(b);
            if (a != b) uf[b] = a;
        };

        for (std::size_t i = 0; i < new_segs.size(); ++i) {
            for (const rv3::TransactionPeer& peer : new_segs[i].m_peers) {
                const rv3::SegmentKey pkey{peer.kind, peer.subject, peer.sequence};
                if (const auto found = seg_index.find(pkey); found != seg_index.end()) {
                    unite(i, found->second);
                }
            }
        }
        for (const auto& [gkey, loc] : cur.generations) {
            if (prev.generations.count(gkey) != 0) continue;
            const auto l_it =
                seg_index.find(rv3::SegmentKey{rv3::StreamKind::Lineage, std::get<1>(gkey), loc.lineage_segment_sequence});
            const auto r_it = seg_index.find(rv3::SegmentKey{rv3::StreamKind::Run, loc.run_ordinal, loc.run_segment_sequence});
            if (l_it != seg_index.end() && r_it != seg_index.end()) {
                unite(l_it->second, r_it->second);
            }
        }

        std::map<std::size_t, std::vector<std::size_t>> components;
        for (std::size_t i = 0; i < new_segs.size(); ++i) {
            components[find_root(i)].push_back(i);
        }

        std::set<std::size_t> pending_comps;
        for (const auto& [root, _] : components) pending_comps.insert(root);

        while (!pending_comps.empty()) {
            std::optional<std::size_t> ready_root;
            for (const std::size_t root : pending_comps) {
                bool ok = true;
                for (const std::size_t idx : components.at(root)) {
                    const auto& key = new_segs[idx].m_key;
                    if (key.sequence != committed_seq.at(mv3::StreamId{key.kind, key.subject}) + 1) {
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    ready_root = root;
                    break;
                }
            }
            if (!ready_root.has_value()) {
                ADD_FAILURE() << "could not find ready transaction component while syncing PostgreSQL layout";
                return;
            }
            const auto& seg_indices = components.at(*ready_root);

            mv3::WritePlan                         plan;
            std::map<rv3::SegmentKey, std::size_t> in_comp;
            for (const std::size_t idx : seg_indices) {
                const NewSeg& ns = new_segs[idx];
                in_comp.emplace(ns.m_key, idx);

                mv3::PlannedSegment ps;
                ps.key            = rv3::SegmentKey{ns.m_key.kind, remap_subj(ns.m_key.kind, ns.m_key.subject), ns.m_key.sequence};
                ps.segment.header = ns.parsed.header;
                ps.segment.body   = ns.parsed.body;
                if (ns.parsed.child) ps.columns.child_run_ordinal = map.run.at(*ns.parsed.child);
                ps.columns.generation_ordinal = ns.parsed.generation;
                for (const auto& tp : ns.m_peers) {
                    ps.columns.peers.push_back(rv3::TransactionPeer{tp.kind, remap_subj(tp.kind, tp.subject), tp.sequence});
                }
                plan.segments.push_back(std::move(ps));
            }

            const auto add_digests = [&](const auto& cur_map, const auto& prev_map, auto& out_vec) {
                for (const auto& [dkey, seq] : cur_map) {
                    if (prev_map.count(dkey) != 0) continue;
                    const rv3::SegmentKey target{rv3::StreamKind::Run, std::get<1>(dkey), seq};
                    if (in_comp.count(target) != 0) {
                        out_vec.push_back(mv3::PlannedDigestRow{map.owner.at(std::get<0>(dkey)),
                                                                map.run.at(std::get<1>(dkey)), std::get<2>(dkey), seq});
                    }
                }
            };
            add_digests(cur.effects, prev.effects, plan.effect_rows);
            add_digests(cur.capsules, prev.capsules, plan.capsule_rows);
            add_digests(cur.synthesis, prev.synthesis, plan.synthesis_rows);

            for (const auto& [gkey, loc] : cur.generations) {
                if (prev.generations.count(gkey) != 0) continue;
                if (in_comp.count(rv3::SegmentKey{rv3::StreamKind::Lineage, std::get<1>(gkey), loc.lineage_segment_sequence}) != 0) {
                    plan.generation_rows.push_back(mv3::PlannedGenerationRow{
                        map.owner.at(std::get<0>(gkey)), map.lineage.at(std::get<1>(gkey)), std::get<2>(gkey),
                        mv3::GenerationLocator{loc.lineage_segment_sequence, map.run.at(loc.run_ordinal),
                                               loc.run_segment_sequence}});
                }
            }
            for (const auto& ckey : cur.children) {
                if (prev.children.count(ckey) != 0) continue;
                if (in_comp.count(rv3::SegmentKey{rv3::StreamKind::Relation, std::get<1>(ckey), std::get<3>(ckey)}) != 0) {
                    plan.child_rows.push_back(mv3::PlannedChildRow{
                        map.owner.at(std::get<0>(ckey)), mv3::RelationSubject{map.run.at(std::get<1>(ckey))},
                        map.run.at(std::get<2>(ckey)), std::get<3>(ckey)});
                }
            }
            std::set<ParsedLayout::SharedBlobKey> comp_blob_keys;
            for (const auto& ekey : cur.segment_blob_edges) {
                if (prev.segment_blob_edges.count(ekey) != 0) continue;
                const rv3::SegmentKey m_src{std::get<1>(ekey), std::get<2>(ekey), std::get<3>(ekey)};
                if (in_comp.count(m_src) == 0) continue;
                const std::uint64_t pg_own  = map.owner.at(std::get<0>(ekey));
                const std::uint64_t pg_subj = remap_subj(std::get<1>(ekey), std::get<2>(ekey));
                plan.segment_blob_edges.push_back(mv3::SegmentBlobEdge{
                    pg_own, std::get<1>(ekey), pg_subj, std::get<3>(ekey), std::get<4>(ekey)});
                const ParsedLayout::SharedBlobKey m_bkey{std::get<0>(ekey), std::get<4>(ekey)};
                if (comp_blob_keys.insert(m_bkey).second) {
                    const auto& b = cur.shared_blobs.at(m_bkey);
                    plan.shared_blobs.push_back(mv3::SharedBlobRow{
                        pg_own, m_bkey.second, b.codec, b.raw_bytes_len, b.max_rel_depth, b.body});
                }
            }

            for (const std::size_t idx : seg_indices) {
                const rv3::SegmentKey& m_key = new_segs[idx].m_key;
                if (m_key.kind == rv3::StreamKind::Run) {
                    const auto  pg_run    = map.run.at(m_key.subject);
                    const auto  cur_ref   = source.run_ref(pg_run);
                    const auto& final_ref = cur.run_refs.at(m_key.subject);
                    mv3::PlannedRunMove mv;
                    mv.run = pg_run;
                    if (cur_ref) mv.expected = mv3::RefTuple{cur_ref->sequence, cur_ref->fence, cur_ref->head_id};
                    if (m_key.sequence == final_ref.sequence) {
                        mv.next = final_ref;
                    } else {
                        mv.next.sequence = m_key.sequence;
                        mv.next.fence    = cur_ref ? cur_ref->fence : 1;
                        mv.next.head_id  = "pending-head-" + std::to_string(m_key.sequence);
                    }
                    plan.run_moves.push_back(std::move(mv));
                } else if (m_key.kind == rv3::StreamKind::Relation) {
                    const mv3::RelationSubject pg_subj{map.run.at(m_key.subject)};
                    const auto                 cur_ref   = source.relation_ref(pg_subj);
                    const auto&                final_ref = cur.relation_refs.at(m_key.subject);
                    mv3::PlannedRelationMove mv;
                    mv.subject = pg_subj;
                    if (cur_ref) mv.expected = mv3::RefTuple{cur_ref->sequence, std::nullopt, cur_ref->head_id};
                    if (m_key.sequence == final_ref.sequence) {
                        mv.next = final_ref;
                    } else {
                        mv.next.sequence = m_key.sequence;
                        mv.next.head_id  = "pending-head-" + std::to_string(m_key.sequence);
                    }
                    plan.relation_moves.push_back(std::move(mv));
                } else if (m_key.kind == rv3::StreamKind::Lineage) {
                    const auto  pg_lin    = map.lineage.at(m_key.subject);
                    const auto  cur_ref   = source.lineage_ref(pg_lin);
                    const auto& final_ref = cur.lineage_refs.at(m_key.subject);
                    mv3::PlannedLineageMove mv;
                    mv.lineage = pg_lin;
                    if (cur_ref) mv.expected = mv3::RefTuple{cur_ref->sequence, std::nullopt, cur_ref->head_id};
                    if (m_key.sequence == final_ref.sequence) {
                        mv.next = final_ref;
                    } else {
                        mv.next.sequence = m_key.sequence;
                        mv.next.head_id  = "pending-head-" + std::to_string(m_key.sequence);
                    }
                    plan.lineage_moves.push_back(std::move(mv));
                }
            }

            TestPostgresStage stage(conn);
            mv3::apply_v3_write_plan(stage, plan);
            stage.commit();

            for (const std::size_t idx : seg_indices) {
                const rv3::SegmentKey& m_key                         = new_segs[idx].m_key;
                committed_seq[mv3::StreamId{m_key.kind, m_key.subject}] = m_key.sequence;
            }
            pending_comps.erase(*ready_root);
        }
    }

    mv3::WritePlan ref_plan;
    for (const auto& [m_run, final_ref] : cur.run_refs) {
        const auto pg_run  = map.run.at(m_run);
        const auto cur_ref = source.run_ref(pg_run);
        if (!cur_ref || cur_ref->sequence != final_ref.sequence || cur_ref->fence != final_ref.fence ||
            cur_ref->head_id != final_ref.head_id || cur_ref->lease_id != final_ref.lease_id ||
            cur_ref->lease_segment_sequence != final_ref.lease_segment_sequence ||
            cur_ref->latest_command_sequence != final_ref.latest_command_sequence ||
            cur_ref->from_v2 != final_ref.from_v2) {
            std::optional<mv3::RefTuple> exp;
            if (cur_ref) exp = mv3::RefTuple{cur_ref->sequence, cur_ref->fence, cur_ref->head_id};
            ref_plan.run_moves.push_back(mv3::PlannedRunMove{pg_run, std::move(exp), final_ref});
        }
    }
    for (const auto& [m_run, final_ref] : cur.relation_refs) {
        const mv3::RelationSubject pg_subj{map.run.at(m_run)};
        const auto                 cur_ref = source.relation_ref(pg_subj);
        if (!cur_ref || cur_ref->sequence != final_ref.sequence || cur_ref->head_id != final_ref.head_id ||
            cur_ref->from_v2 != final_ref.from_v2) {
            std::optional<mv3::RefTuple> exp;
            if (cur_ref) exp = mv3::RefTuple{cur_ref->sequence, std::nullopt, cur_ref->head_id};
            ref_plan.relation_moves.push_back(mv3::PlannedRelationMove{pg_subj, std::move(exp), final_ref});
        }
    }
    for (const auto& [m_lin, final_ref] : cur.lineage_refs) {
        const auto pg_lin  = map.lineage.at(m_lin);
        const auto cur_ref = source.lineage_ref(pg_lin);
        if (!cur_ref || cur_ref->sequence != final_ref.sequence || cur_ref->head_id != final_ref.head_id ||
            cur_ref->from_v2 != final_ref.from_v2) {
            std::optional<mv3::RefTuple> exp;
            if (cur_ref) exp = mv3::RefTuple{cur_ref->sequence, std::nullopt, cur_ref->head_id};
            ref_plan.lineage_moves.push_back(mv3::PlannedLineageMove{pg_lin, std::move(exp), final_ref});
        }
    }
    if (!ref_plan.run_moves.empty() || !ref_plan.relation_moves.empty() || !ref_plan.lineage_moves.empty()) {
        TestPostgresStage ref_stage(conn);
        mv3::apply_v3_write_plan(ref_stage, ref_plan);
        ref_stage.commit();
    }
}

template <class Fn>
std::string capture_outcome_tag(Fn&& fn) {
    try {
        fn();
        return "ok";
    } catch (const mv3::StoredSegmentCorrupt& e) {
        return "corrupt:" + std::to_string(static_cast<unsigned>(e.reason()));
    } catch (const mv3::HistoryCorrupt& e) {
        return "history:" + std::to_string(static_cast<unsigned>(e.reason()));
    } catch (const rv3::RecordV3Error& e) {
        return "record:" + std::to_string(static_cast<unsigned>(e.code()));
    }
}

template <class FnMem, class FnPg>
void compare_optional_outcome(test_support::Diff& diff, std::string_view label, FnMem&& fn_mem, FnPg&& fn_pg) {
    decltype(fn_mem()) m_val;
    decltype(fn_pg())  p_val;
    const std::string m_tag = capture_outcome_tag([&] { m_val = fn_mem(); });
    const std::string p_tag = capture_outcome_tag([&] { p_val = fn_pg(); });
    diff.check(m_tag == p_tag, std::string(label) + " outcome mismatch: mem=" + m_tag + " pg=" + p_tag);
    if (m_tag == "ok" && p_tag == "ok") {
        diff.same(m_val, p_val, std::string(label));
    }
}

struct ReadSubjects {
    std::set<std::string>                        owners;
    std::set<std::string>                        runs;
    std::set<std::string>                        children;
    std::set<std::string>                        lineages;
    std::map<std::string, std::set<std::string>> lineage_heads;
    std::set<std::string>                        effect_ids;
};

ReadSubjects collect_read_subjects(const ParsedLayout& parsed, const test_support::ShadowSubjects* extra = nullptr) {
    ReadSubjects out;
    for (const auto& [_, name] : parsed.owners_by_ord) out.owners.insert(name);
    for (const auto& [_, pair] : parsed.runs_by_ord) out.runs.insert(pair.second);
    for (const auto& [_, pair] : parsed.lineages_by_ord) out.lineages.insert(pair.second);
    for (const auto& [_, ref] : parsed.lineage_refs) {
        if (!ref.head_id.empty()) {
            for (const auto& l : out.lineages) out.lineage_heads[l].insert(ref.head_id);
        }
    }
    if (extra != nullptr) {
        if (!extra->owner.empty()) out.owners.insert(extra->owner);
        out.runs.insert(extra->runs.begin(), extra->runs.end());
        out.children.insert(extra->children.begin(), extra->children.end());
        out.lineages.insert(extra->lineages.begin(), extra->lineages.end());
        for (const auto& [l, heads] : extra->lineage_heads) {
            out.lineage_heads[l].insert(heads.begin(), heads.end());
        }
        out.effect_ids.insert(extra->effect_ids.begin(), extra->effect_ids.end());
    }
    out.owners.insert("");
    out.owners.insert("absent-owner");
    out.runs.insert("");
    out.runs.insert("absent-run");
    out.children.insert("");
    out.children.insert("absent-child");
    out.children.insert(out.runs.begin(), out.runs.end());
    out.lineages.insert("");
    out.lineages.insert("absent-lineage");
    out.effect_ids.insert("");
    out.effect_ids.insert("absent-effect");
    return out;
}

void compare_postgres_and_memory_all_reads(const mv3::MemoryV3Storage&         mem_v3,
                                           const TestPostgresCodec&            pg_codec,
                                           const PostgresLayoutSource&         pg_source,
                                           const ParsedLayout&                 parsed,
                                           const test_support::ShadowSubjects* extra_subjects,
                                           const std::string&                  step_label) {
    SCOPED_TRACE("PostgreSQL vs Memory reads after: " + step_label);
    const ReadSubjects        subjects = collect_read_subjects(parsed, extra_subjects);
    test_support::Differences found;
    test_support::Diff        diff(found);
    const mv3::MemoryV3Reader m_reader(mem_v3);
    const mv3::V3Reader       p_reader(pg_codec.env(), pg_source);

    const std::array<std::uint64_t, 6> afters      = {0, 1, 2, 3, 4, 1000};
    const std::array<std::uint64_t, 5> generations = {0, 1, 2, 3, 4};
    const std::array<std::uint64_t, 5> fences      = {0, 1, 2, 3, 100};

    std::set<std::string> present_owners;
    for (const auto& [_, name] : parsed.owners_by_ord) present_owners.insert(name);

    const auto pick_representative_probes = [](const std::set<std::string>& items) {
        std::vector<std::string> out{""};
        for (const std::string& item : items) {
            if (!item.empty()) {
                out.push_back(item);
                break;
            }
        }
        return out;
    };

    for (const std::string& owner : subjects.owners) {
        mv3::MemoryV3Reads m_reads(mem_v3, owner);
        mv3::V3Reads       p_reads(pg_codec.env(), pg_source, owner);
        using Lock = transition::TransitionReads::Lock;

        const bool owner_present = present_owners.count(owner) != 0;
        const std::vector<std::string> runs_to_check =
            owner_present ? std::vector<std::string>(subjects.runs.begin(), subjects.runs.end())
                          : pick_representative_probes(subjects.runs);

        for (const std::string& r : runs_to_check) {
            const bool run_present = m_reader.run(owner, r).has_value();
            const std::span<const std::uint64_t> run_afters =
                run_present ? std::span<const std::uint64_t>(afters)
                            : std::span<const std::uint64_t>(afters.data(), 2);
            const std::vector<std::string> children_to_check =
                run_present ? std::vector<std::string>(subjects.children.begin(), subjects.children.end())
                            : pick_representative_probes(subjects.children);
            const std::span<const std::uint64_t> run_fences =
                run_present ? std::span<const std::uint64_t>(fences)
                            : std::span<const std::uint64_t>(fences.data(), 2);

            diff.set_context("owner '" + owner + "', run '" + r + "': ");
            diff.guarded("public and validator reads of run", [&] {
                {
                    std::optional<ProgramRunPublicationHead> mv;
                    std::optional<ProgramRunPublicationHead> pv;
                    const std::string m_t = capture_outcome_tag([&] { mv = m_reader.run_publication_head(owner, r); });
                    const std::string p_t = capture_outcome_tag([&] { pv = p_reader.run_publication_head(owner, r); });
                    diff.check(m_t == p_t, "run_publication_head outcome mismatch: mem=" + m_t + " pg=" + p_t);
                    if (m_t == "ok" && p_t == "ok") {
                        diff.check(mv.has_value() == pv.has_value(), "run_publication_head presence");
                        if (mv && pv) {
                            diff.same(std::optional<ProgramRunRecord>(mv->run_record),
                                      std::optional<ProgramRunRecord>(pv->run_record), "run_publication_head run_record");
                            diff.same(std::optional<ProgramJournalRecord>(mv->journal_record),
                                      std::optional<ProgramJournalRecord>(pv->journal_record),
                                      "run_publication_head journal_record");
                        }
                    }
                }
                {
                    std::optional<ProgramCommandPublicationHead> mv;
                    std::optional<ProgramCommandPublicationHead> pv;
                    const std::string m_t =
                        capture_outcome_tag([&] { mv = m_reader.command_publication_head(owner, r); });
                    const std::string p_t =
                        capture_outcome_tag([&] { pv = p_reader.command_publication_head(owner, r); });
                    diff.check(m_t == p_t, "command_publication_head outcome mismatch: mem=" + m_t + " pg=" + p_t);
                    if (m_t == "ok" && p_t == "ok") {
                        diff.check(mv.has_value() == pv.has_value(), "command_publication_head presence");
                        if (mv && pv) {
                            diff.same(std::optional<ProgramRunRecord>(mv->run_record),
                                      std::optional<ProgramRunRecord>(pv->run_record),
                                      "command_publication_head run_record");
                            diff.same(mv->latest_command, pv->latest_command,
                                      "command_publication_head latest_command");
                        }
                    }
                }
                compare_optional_outcome(diff, "run", [&] { return m_reader.run(owner, r); },
                                         [&] { return p_reader.run(owner, r); });
                compare_optional_outcome(diff, "latest", [&] { return m_reader.latest(owner, r); },
                                         [&] { return p_reader.latest(owner, r); });

                for (const std::uint64_t after : run_afters) {
                    const std::string suffix = " after " + std::to_string(after);
                    compare_optional_outcome(diff, "events" + suffix,
                                             [&] { return m_reader.events(owner, r, after); },
                                             [&] { return p_reader.events(owner, r, after); });
                    compare_optional_outcome(diff, "effects" + suffix,
                                             [&] { return m_reader.effects(owner, r, after); },
                                             [&] { return p_reader.effects(owner, r, after); });
                    compare_optional_outcome(diff, "javascript_commands" + suffix,
                                             [&] { return m_reader.javascript_commands(owner, r, after); },
                                             [&] { return p_reader.javascript_commands(owner, r, after); });
                    compare_optional_outcome(diff, "context_publications" + suffix,
                                             [&] { return m_reader.context_publications(owner, r, after); },
                                             [&] { return p_reader.context_publications(owner, r, after); });
                }
                compare_optional_outcome(diff, "child_syntheses",
                                         [&] { return m_reader.child_syntheses(owner, r); },
                                         [&] { return p_reader.child_syntheses(owner, r); });
                compare_optional_outcome(diff, "hook_outbox_entries",
                                         [&] { return m_reader.hook_outbox_entries(owner, r); },
                                         [&] { return p_reader.hook_outbox_entries(owner, r); });
                compare_optional_outcome(diff, "migration_plan",
                                         [&] { return m_reader.migration_plan(owner, r); },
                                         [&] { return p_reader.migration_plan(owner, r); });
                compare_optional_outcome(diff, "run_lineage",
                                         [&] { return m_reader.run_lineage(owner, r); },
                                         [&] { return p_reader.run_lineage(owner, r); });
                compare_optional_outcome(diff, "execution_lease",
                                         [&] { return m_reader.execution_lease(owner, r); },
                                         [&] { return p_reader.execution_lease(owner, r); });
                compare_optional_outcome(diff, "child_relation_head",
                                         [&] { return m_reader.child_relation_head(owner, r); },
                                         [&] { return p_reader.child_relation_head(owner, r); });
                compare_optional_outcome(diff, "child_relations(all)",
                                         [&] { return m_reader.child_relations(owner, r, false); },
                                         [&] { return p_reader.child_relations(owner, r, false); });
                compare_optional_outcome(diff, "child_relations(open)",
                                         [&] { return m_reader.child_relations(owner, r, true); },
                                         [&] { return p_reader.child_relations(owner, r, true); });
                for (const std::string& c : children_to_check) {
                    compare_optional_outcome(diff, "child_relation(" + c + ")",
                                             [&] { return m_reader.child_relation(owner, r, c); },
                                             [&] { return p_reader.child_relation(owner, r, c); });
                    compare_optional_outcome(diff, "V3Reads::relation_row(" + c + ")",
                                             [&] { return m_reads.relation_row(r, c, Lock::None); },
                                             [&] { return p_reads.relation_row(r, c, Lock::None); });
                }
                for (const std::uint64_t f : run_fences) {
                    diff.check(m_reader.writer_is_stale(owner, r, f) == p_reader.writer_is_stale(owner, r, f),
                               "writer_is_stale(" + std::to_string(f) + ")");
                }

                std::string head_id = "absent-head";
                if (const auto j = m_reader.latest(owner, r)) head_id = j->id;
                const std::vector<std::string> probes =
                    run_present ? std::vector<std::string>{head_id, std::string("not-the-head")}
                                : std::vector<std::string>{head_id};
                const std::vector<bool> plan_flags =
                    run_present ? std::vector<bool>{true, false} : std::vector<bool>{true};
                for (const std::string& probe : probes) {
                    for (const bool with_plan : plan_flags) {
                        const std::string tag = "current_run(probe=" + probe + ", plan=" + std::to_string(with_plan) + ")";
                        std::optional<mv3::CurrentRun> mc;
                        std::optional<mv3::CurrentRun> pc;
                        const std::string m_t = capture_outcome_tag([&] { mc = m_reader.current_run(owner, r, probe, with_plan); });
                        const std::string p_t = capture_outcome_tag([&] { pc = p_reader.current_run(owner, r, probe, with_plan); });
                        diff.check(m_t == p_t, tag + " outcome mismatch");
                        if (m_t == "ok" && p_t == "ok") {
                            diff.check(mc.has_value() == pc.has_value(), tag + " presence");
                            if (mc && pc) {
                                diff.same(std::optional<ProgramRunRecord>(mc->run_record),
                                          std::optional<ProgramRunRecord>(pc->run_record), tag + " run_record");
                                diff.same(std::optional<ProgramJournalRecord>(mc->journal_record),
                                          std::optional<ProgramJournalRecord>(pc->journal_record), tag + " journal");
                                diff.same(mc->migration_plan, pc->migration_plan, tag + " migration_plan");
                                diff.same(mc->lease, pc->lease, tag + " lease");
                                diff.check(mc->last_publication_bytes == pc->last_publication_bytes,
                                           tag + " last_publication_bytes");
                            }
                        }
                    }
                }

                compare_optional_outcome(diff, "V3Reads::run_record(None)",
                                         [&] { return m_reads.run_record(r, Lock::None); },
                                         [&] { return p_reads.run_record(r, Lock::None); });
                compare_optional_outcome(diff, "V3Reads::run_record(Update)",
                                         [&] { return m_reads.run_record(r, Lock::Update); },
                                         [&] { return p_reads.run_record(r, Lock::Update); });
                compare_optional_outcome(diff, "V3Reads::journal_record(None)",
                                         [&] { return m_reads.journal_record(r, Lock::None); },
                                         [&] { return p_reads.journal_record(r, Lock::None); });
                compare_optional_outcome(diff, "V3Reads::latest_command",
                                         [&] { return m_reads.latest_command(r); },
                                         [&] { return p_reads.latest_command(r); });
                compare_optional_outcome(diff, "V3Reads::command_log",
                                         [&] { return m_reads.command_log(r).get(); },
                                         [&] { return p_reads.command_log(r).get(); });
                compare_optional_outcome(diff, "V3Reads::run_lineage_id",
                                         [&] { return m_reads.run_lineage_id(r); },
                                         [&] { return p_reads.run_lineage_id(r); });
                compare_optional_outcome(diff, "V3Reads::context_history",
                                         [&] { return m_reads.context_history(r).get(); },
                                         [&] { return p_reads.context_history(r).get(); });
                {
                    mv3::V3Reads::LatestContextPublication mv;
                    mv3::V3Reads::LatestContextPublication pv;
                    const std::string m_t = capture_outcome_tag([&] { mv = m_reads.latest_context_publication(r); });
                    const std::string p_t = capture_outcome_tag([&] { pv = p_reads.latest_context_publication(r); });
                    diff.check(m_t == p_t,
                               "V3Reads::latest_context_publication outcome mismatch: mem=" + m_t + " pg=" + p_t);
                    if (m_t == "ok" && p_t == "ok") {
                        diff.check(mv.intact == pv.intact, "V3Reads::latest_context_publication intact");
                        diff.same(mv.latest, pv.latest, "V3Reads::latest_context_publication latest");
                    }
                }
                {
                    const auto m_hist = m_reads.context_history(r).get();
                    const auto p_hist = p_reads.context_history(r).get();
                    diff.check(m_reads.context_history_is_intact(m_hist) == p_reads.context_history_is_intact(p_hist),
                               "V3Reads::context_history_is_intact");
                }
                compare_optional_outcome(diff, "V3Reads::synthesis_heads",
                                         [&] { return m_reads.synthesis_heads(r).get(); },
                                         [&] { return p_reads.synthesis_heads(r).get(); });
                if (const auto rec = m_reader.run(owner, r)) {
                    compare_optional_outcome(diff, "V3Reads::hook_heads",
                                             [&] { return m_reads.hook_heads(r, *rec).get(); },
                                             [&] { return p_reads.hook_heads(r, *rec).get(); });
                    for (const auto& hook : m_reads.hook_heads(r, *rec).get()) {
                        const auto inv_id = hook.data().invocation.id();
                        compare_optional_outcome(diff, "V3Reads::hook_head_for_invocation(" + inv_id + ")",
                                                 [&] { return m_reads.hook_head_for_invocation(r, inv_id, *rec); },
                                                 [&] { return p_reads.hook_head_for_invocation(r, inv_id, *rec); });
                    }
                    compare_optional_outcome(
                        diff, "V3Reads::hook_head_for_invocation(missing)",
                        [&] { return m_reads.hook_head_for_invocation(r, "missing-invocation", *rec); },
                        [&] { return p_reads.hook_head_for_invocation(r, "missing-invocation", *rec); });
                }
                for (const std::string& eid : subjects.effect_ids) {
                    bool              mb = false;
                    bool              pb = false;
                    const std::string mt = capture_outcome_tag([&] { mb = m_reads.effect_id_published(r, eid); });
                    const std::string pt = capture_outcome_tag([&] { pb = p_reads.effect_id_published(r, eid); });
                    diff.check(mt == pt && (mt != "ok" || mb == pb),
                               "V3Reads::effect_id_published(" + eid + ")");
                }
                compare_optional_outcome(diff, "V3Reads::relation_head(Update)",
                                         [&] { return m_reads.relation_head(r, Lock::Update); },
                                         [&] { return p_reads.relation_head(r, Lock::Update); });
                for (const auto& [lin, heads] : subjects.lineage_heads) {
                    (void)lin;
                    for (const std::string& h : heads) {
                        compare_optional_outcome(diff, "graph_migration_capsule(" + h + ")",
                                                 [&] { return m_reader.graph_migration_capsule(owner, r, h); },
                                                 [&] { return p_reader.graph_migration_capsule(owner, r, h); });
                        compare_optional_outcome(diff, "V3Reads::graph_migration_capsule(" + h + ")",
                                                 [&] { return m_reads.graph_migration_capsule(r, h); },
                                                 [&] { return p_reads.graph_migration_capsule(r, h); });
                    }
                }
            });
        }

        const std::vector<std::string> lineages_to_check =
            owner_present ? std::vector<std::string>(subjects.lineages.begin(), subjects.lineages.end())
                          : pick_representative_probes(subjects.lineages);

        for (const std::string& l : lineages_to_check) {
            const bool lin_present = m_reader.lineage(owner, l).has_value();
            const std::span<const std::uint64_t> lin_generations =
                lin_present ? std::span<const std::uint64_t>(generations)
                            : std::span<const std::uint64_t>(generations.data(), 2);
            diff.set_context("owner '" + owner + "', lineage '" + l + "': ");
            diff.guarded("public and validator reads of lineage", [&] {
                compare_optional_outcome(diff, "lineage", [&] { return m_reader.lineage(owner, l); },
                                         [&] { return p_reader.lineage(owner, l); });
                compare_optional_outcome(diff, "V3Reads::lineage_head",
                                         [&] { return m_reads.lineage_head(l, Lock::Update); },
                                         [&] { return p_reads.lineage_head(l, Lock::Update); });
                std::set<std::string> heads;
                if (const auto it = subjects.lineage_heads.find(l); it != subjects.lineage_heads.end()) {
                    heads = it->second;
                }
                heads.insert("");
                heads.insert("sha256:not-a-head");
                for (const std::string& h : heads) {
                    compare_optional_outcome(diff, "lineage_head(" + h + ")",
                                             [&] { return m_reader.lineage_head(owner, l, h); },
                                             [&] { return p_reader.lineage_head(owner, l, h); });
                }
                for (const std::uint64_t g : lin_generations) {
                    compare_optional_outcome(diff, "generation(" + std::to_string(g) + ")",
                                             [&] { return m_reader.generation(owner, l, g); },
                                             [&] { return p_reader.generation(owner, l, g); });
                    compare_optional_outcome(diff, "generation_initial_publication(" + std::to_string(g) + ")",
                                             [&] { return m_reader.generation_initial_publication(owner, l, g); },
                                             [&] { return p_reader.generation_initial_publication(owner, l, g); });
                    compare_optional_outcome(diff, "V3Reads::generation(" + std::to_string(g) + ")",
                                             [&] { return m_reads.generation(l, g); },
                                             [&] { return p_reads.generation(l, g); });
                }
            });
        }
    }

    for (const std::string& entry : found) {
        ADD_FAILURE() << entry;
    }
}

struct BothHooksGuard {
    mv3::BothHooks saved;
    BothHooksGuard() : saved(mv3::both_hooks()) {}
    ~BothHooksGuard() { mv3::both_hooks() = saved; }
    BothHooksGuard(const BothHooksGuard&)            = delete;
    BothHooksGuard& operator=(const BothHooksGuard&) = delete;
};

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

rv3::Segment make_segment(std::uint64_t profile_id, std::uint64_t index_in_frame, std::string body) {
    rv3::Segment out;
    out.header = rv3::encode_segment_header(rv3::SegmentHeader{profile_id, index_in_frame, 1, body.size()});
    out.body   = std::move(body);
    return out;
}

class PostgresV3ReadsDbTestBase : public ::testing::Test {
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

class PostgresV3LayoutSourceDbTest : public PostgresV3ReadsDbTestBase {};
class PostgresV3ReadsDbTest : public PostgresV3ReadsDbTestBase {};

using DiffScriptParam = std::tuple<std::uint64_t, std::size_t>;
class PostgresV3ReadsDifferentialDbTest : public PostgresV3ReadsDbTestBase,
                                          public ::testing::WithParamInterface<DiffScriptParam> {};

class PostgresV3ReadsPlannerDifferentialDbTest : public PostgresV3ReadsDbTestBase,
                                                public ::testing::WithParamInterface<std::uint64_t> {};

struct DualPlannerWorld {
    PGconn*                      conn;
    std::uint64_t                k;
    mv3::MemoryV3Storage         mem;
    TestPostgresCodec            pg_codec;
    PostgresLayoutSource         pg_source;
    std::string                  owner = std::string(kOwner);
    test_support::ShadowSubjects subjects;

    DualPlannerWorld(PGconn* connection, std::uint64_t frame_k)
        : conn(connection),
          k(frame_k),
          mem(mv3::config_with_k(frame_k), mv3::LayoutOptions{3}, mv3::kFixtureKeptScopes),
          pg_codec(connection, mv3::config_with_k(frame_k), true),
          pg_source(connection) {
        subjects.owner = owner;
        subjects.afters = {0, 1, 2, 3, 4, 1000};
    }

    std::string head_id(const std::string& run_id) const {
        const mv3::V3Reader reader(pg_codec.env(), pg_source);
        const auto          j = reader.latest(owner, run_id);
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

        const auto current_m = m_reader.current_run(owner, pub.run_record.run_id(), pub.journal_record.id, true);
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

        TestPostgresStage    p_stage(conn);
        const mv3::WritePlan p_plan = mv3::with_v3_read_scope(pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(p_stage, scoped_layout, pg_codec.env(), pw);
        });
        mv3::apply_v3_write_plan(p_stage, p_plan);
        p_stage.commit();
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

        TestPostgresStage    p_stage(conn);
        const mv3::WritePlan p_plan = mv3::with_v3_read_scope(pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(p_stage, scoped_layout, pg_codec.env(), pw);
        });
        mv3::apply_v3_write_plan(p_stage, p_plan);
        p_stage.commit();
    }

    void write_takeover(const std::string&           step_name,
                        const std::string&           run_id,
                        const ProgramExecutionLease* expected_lease = nullptr) {
        subjects.runs.insert(run_id);
        const mv3::MemoryV3Reader m_reader(mem);
        const auto                run     = m_reader.run(owner, run_id);
        const auto                journal = m_reader.latest(owner, run_id);
        ASSERT_TRUE(run.has_value() && journal.has_value());
        const auto lin = m_reader.run_lineage(owner, run_id);
        const auto tk  = transition::prepare_takeover(owner, run_id, journal->id, run->continuation().fence, *run,
                                                      *journal, lin);
        ASSERT_TRUE(tk.has_value()) << step_name;
        if (tk->run_lineage) {
            subjects.lineages.insert(tk->run_lineage->lineage_id());
            subjects.lineage_heads[tk->run_lineage->lineage_id()].insert(tk->run_lineage->id());
        }
        const mv3::TakeoverWrite tw{owner, journal->id, run->continuation().fence, *tk, expected_lease};

        mv3::Stage                 m_stage_raw = mem.layout().begin_stage();
        mv3::MemoryV3StageAdapter  m_stage(m_stage_raw);
        mv3::MemoryV3LayoutAdapter m_layout(mem.layout());
        const mv3::WritePlan       m_plan = mv3::with_v3_read_scope(m_layout, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_takeover(m_stage, scoped_layout, mv3::make_v3_codec_env(mem.codec()), tw);
        });
        mv3::apply_v3_write_plan(m_stage, m_plan);
        ASSERT_TRUE(m_stage_raw.check().ok()) << step_name;
        ASSERT_TRUE(m_stage_raw.commit()) << step_name;

        TestPostgresStage    p_stage(conn);
        const mv3::WritePlan p_plan = mv3::with_v3_read_scope(pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_takeover(p_stage, scoped_layout, pg_codec.env(), tw);
        });
        mv3::apply_v3_write_plan(p_stage, p_plan);
        p_stage.commit();
    }

    void write_relation(const std::string&        step_name,
                        const std::string&        parent_run_id,
                        bool                      is_insert,
                        const ProgramChildRecord& child) {
        subjects.runs.insert(parent_run_id);
        subjects.children.insert(child.child_run_id);
        mv3::MemoryV3Reads        m_reads(mem, owner);
        const mv3::MemoryV3Reader m_reader(mem);
        const auto                parent_run = m_reader.run(owner, parent_run_id);
        ASSERT_TRUE(parent_run.has_value());
        const auto planned =
            is_insert
                ? transition::plan_relation_insert(m_reads, owner, parent_run_id, parent_run->continuation().fence,
                                                   child, false)
                : transition::plan_relation_update(m_reads, owner, parent_run_id, parent_run->continuation().fence,
                                                   std::nullopt, child, nullptr);
        ASSERT_EQ(planned.status, ProgramChildRelationStatus::Applied) << step_name;
        const auto                head_before = m_reader.child_relation_head(owner, parent_run_id);
        const mv3::RelationWrite  rw{owner, *planned.row, *planned.head, head_before, planned.parent_read};

        mv3::Stage                 m_stage_raw = mem.layout().begin_stage();
        mv3::MemoryV3StageAdapter  m_stage(m_stage_raw);
        mv3::MemoryV3LayoutAdapter m_layout(mem.layout());
        const mv3::WritePlan       m_plan = mv3::with_v3_read_scope(m_layout, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(m_stage, scoped_layout, mv3::make_v3_codec_env(mem.codec()), rw);
        });
        mv3::apply_v3_write_plan(m_stage, m_plan);
        ASSERT_TRUE(m_stage_raw.check().ok()) << step_name;
        ASSERT_TRUE(m_stage_raw.commit()) << step_name;

        TestPostgresStage    p_stage(conn);
        const mv3::WritePlan p_plan = mv3::with_v3_read_scope(pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_relation(p_stage, scoped_layout, pg_codec.env(), rw);
        });
        mv3::apply_v3_write_plan(p_stage, p_plan);
        p_stage.commit();
    }

    void check_parity(const std::string& step_name) {
        const std::string  mem_desc = mem.layout().describe();
        const ParsedLayout parsed   = parse_layout_description(mem_desc);
        expect_logical_layouts_equal(conn, mem_desc, step_name);
        compare_postgres_and_memory_all_reads(mem, pg_codec, pg_source, parsed, &subjects, step_name);
    }
};

TEST_F(PostgresV3LayoutSourceDbTest, LayoutSourceAnswersIdenticallyToMemoryLayoutIncludingRolledBackIdentityGaps) {
    EXPECT_THROW((void)PostgresLayoutSource(nullptr), std::invalid_argument);
    (void)ensure_v3_schema(conn());

    // Rolled-back IDENTITY allocation shifts PostgreSQL ordinals away from 1-based sequential ordinals.
    create_identity_gap(conn(), "rolled-back-owner", "rolled-back-run", "rolled-back-lin", 2);

    mv3::MemoryV3Layout layout(mv3::LayoutOptions{4});
    std::uint64_t       m_own_a = 0, m_own_b = 0, m_par = 0, m_kid = 0, m_phys = 0, m_lin = 0, m_kid2 = 0;
    {
        mv3::Stage s = layout.begin_stage();
        m_own_a  = s.owner_ordinal(kOwnerA);
        m_own_b  = s.owner_ordinal(kOwnerB);
        m_par    = s.run_ordinal(m_own_a, "parent-run");
        m_kid    = s.run_ordinal(m_own_a, "child-run");
        m_phys   = s.run_ordinal(m_own_a, "child-run-phys-2");
        m_lin    = s.lineage_ordinal(m_own_a, "lin-1");
        const auto m_par_subj  = s.relation_subject(m_own_a, "parent-run", std::nullopt);
        (void)s.relation_subject(m_own_a, "child-run-phys-2", std::string_view("child-run"));
        s.set_run_lineage(m_par, m_lin);

        s.append_segment({rv3::StreamKind::Lineage, m_lin, 1}, make_segment(0, 0, "lin-seg-1"),
                         mv3::SegmentColumns{std::nullopt, std::uint64_t{7}, {}});
        s.append_segment({rv3::StreamKind::Run, m_par, 1}, make_segment(0, 0, "run-seg-1"),
                         mv3::SegmentColumns{std::nullopt, std::nullopt, {rv3::TransactionPeer{rv3::StreamKind::Lineage, m_lin, 1}}});
        s.append_segment({rv3::StreamKind::Relation, m_par_subj.ordinal, 1}, make_segment(0, 0, "rel-seg-1"),
                         mv3::SegmentColumns{m_kid, std::nullopt, {rv3::TransactionPeer{rv3::StreamKind::Run, m_par, 1}}});
        s.add_effect_id(m_own_a, m_par, sha256_raw("eff"), 1);
        s.add_capsule(m_own_a, m_par, sha256_raw("cap"), 1);
        s.add_synthesis_head(m_own_a, m_par, sha256_raw("syn"), 1);
        s.add_generation(m_own_a, m_lin, 7, mv3::GenerationLocator{1, m_par, 1});
        s.add_child(m_own_a, m_par_subj, m_kid, 1);
        s.move_lineage_ref(m_lin, std::nullopt, mv3::LineageRef{1, "lin-head-1", false});
        s.move_run_ref(m_par, std::nullopt, mv3::RunRef{1, 3, "run-head-1", std::string("lease-1"), 1, 1, false});
        s.move_relation_ref(m_par_subj, std::nullopt, mv3::RelationRef{1, "rel-head-1", false});
        ASSERT_TRUE(s.check().ok());
        ASSERT_TRUE(s.commit());
    }
    MemToPgOrdinalMap  omap;
    const ParsedLayout step1 = parse_layout_description(layout.describe());
    sync_layout_delta_to_postgres(conn(), omap, ParsedLayout{}, step1);
    {
        mv3::Stage s = layout.begin_stage();
        m_kid2       = s.run_ordinal(m_own_a, "child-run-2");
        const mv3::RelationSubject m_par_subj{m_par};
        s.append_segment({rv3::StreamKind::Relation, m_par_subj.ordinal, 2}, make_segment(0, 1, "rel-seg-2"),
                         mv3::SegmentColumns{m_kid2, std::nullopt, {}});
        s.add_child(m_own_a, m_par_subj, m_kid2, 2);
        s.move_relation_ref(m_par_subj, mv3::RefTuple{1, std::nullopt, "rel-head-1"},
                            mv3::RelationRef{2, "rel-head-2", false});
        ASSERT_TRUE(s.check().ok());
        ASSERT_TRUE(s.commit());
    }

    sync_layout_delta_to_postgres(conn(), omap, step1, parse_layout_description(layout.describe()));

    const std::uint64_t p_own_a = omap.owner.at(m_own_a);
    const std::uint64_t p_own_b = omap.owner.at(m_own_b);
    const std::uint64_t p_par   = omap.run.at(m_par);
    const std::uint64_t p_kid   = omap.run.at(m_kid);
    const std::uint64_t p_phys  = omap.run.at(m_phys);
    const std::uint64_t p_lin   = omap.lineage.at(m_lin);
    const std::uint64_t p_kid2  = omap.run.at(m_kid2);
    EXPECT_GT(p_own_a, m_own_a);  // IDENTITY gap created above

    PostgresLayoutSource pg_src(conn());
    EXPECT_EQ(pg_src.serial(), 0u);

    // Ordinals & ownership
    EXPECT_EQ(pg_src.find_owner(kOwnerA), p_own_a);
    EXPECT_EQ(pg_src.find_owner(kOwnerB), p_own_b);
    EXPECT_EQ(pg_src.find_owner("missing-owner"), std::nullopt);
    EXPECT_TRUE(pg_src.has_owner(p_own_a));
    EXPECT_FALSE(pg_src.has_owner(0));
    EXPECT_FALSE(pg_src.has_owner(99999));

    EXPECT_EQ(pg_src.find_run(p_own_a, "parent-run"), p_par);
    EXPECT_EQ(pg_src.find_run(p_own_b, "parent-run"), std::nullopt);
    EXPECT_EQ(pg_src.find_run(p_own_a, "missing-run"), std::nullopt);
    EXPECT_EQ(pg_src.find_lineage(p_own_a, "lin-1"), p_lin);
    EXPECT_EQ(pg_src.find_lineage(p_own_b, "lin-1"), std::nullopt);

    EXPECT_EQ(pg_src.run_owner(p_par), p_own_a);
    EXPECT_EQ(pg_src.run_owner(p_phys), p_own_a);
    EXPECT_EQ(pg_src.run_owner(99999), std::nullopt);
    EXPECT_EQ(pg_src.lineage_owner(p_lin), p_own_a);
    EXPECT_EQ(pg_src.lineage_owner(99999), std::nullopt);
    EXPECT_EQ(pg_src.run_lineage(p_par), p_lin);
    EXPECT_EQ(pg_src.run_lineage(p_kid), std::nullopt);

    // Ordinals are database-assigned: the layout has no counter to compare with the in-memory one.
    for (const auto space : {mv3::OrdinalSpace::Owner, mv3::OrdinalSpace::Run, mv3::OrdinalSpace::Lineage}) {
        try {
            (void)pg_src.next_ordinal(space);
            ADD_FAILURE() << "Expected PostgresV3Error(OrdinalAssignedByDatabase)";
        } catch (const PostgresV3Error& err) {
            EXPECT_EQ(err.reason(), PostgresV3ErrorReason::OrdinalAssignedByDatabase);
        }
    }

    // Refs
    EXPECT_EQ(pg_src.run_ref(p_par), layout.run_ref(m_par));
    EXPECT_EQ(pg_src.run_ref(p_kid), std::nullopt);
    EXPECT_EQ(pg_src.relation_ref(mv3::RelationSubject{p_par}), layout.relation_ref(mv3::RelationSubject{m_par}));
    EXPECT_EQ(pg_src.lineage_ref(p_lin), layout.lineage_ref(m_lin));
    EXPECT_EQ(pg_src.lineage_ref(99999), std::nullopt);

    // Combined ID reads
    const auto lin_by_id = pg_src.read_lineage_by_id(kOwnerA, "lin-1");
    EXPECT_EQ(lin_by_id.ordinal, p_lin);
    EXPECT_EQ(lin_by_id.ref, layout.lineage_ref(m_lin));
    const auto run_by_id = pg_src.read_run_by_id(kOwnerA, "parent-run");
    EXPECT_EQ(run_by_id.ordinal, p_par);
    EXPECT_EQ(run_by_id.lineage_ordinal, p_lin);
    EXPECT_EQ(run_by_id.ref, layout.run_ref(m_par));
    const auto rel_by_id = pg_src.read_relation_by_id(kOwnerA, "parent-run");
    EXPECT_EQ(rel_by_id.parent_run_ordinal, p_par);
    EXPECT_EQ(rel_by_id.ref, layout.relation_ref(mv3::RelationSubject{m_par}));
    EXPECT_EQ(pg_src.read_child_segment_by_ids(kOwnerA, "parent-run", "child-run"), 1u);

    // Observer hooks (both outside and inside a transaction)
    std::vector<PostgresLayoutSource::RefReadObservation> observed;
    pg_src.set_ref_read_observer([&](const PostgresLayoutSource::RefReadObservation& obs) { observed.push_back(obs); });
    (void)pg_src.run_ref(p_par);
    exec_pg(conn(), schema::kBeginSql);
    (void)pg_src.child_segment(p_own_a, mv3::RelationSubject{p_par}, p_kid);
    exec_pg(conn(), schema::kCommitSql);
    pg_src.clear_ref_read_observer();
    ASSERT_EQ(observed.size(), 2u);
    EXPECT_FALSE(observed[0].in_transaction);
    EXPECT_EQ(observed[0].kind, PostgresLayoutSource::RefReadKind::Run);
    EXPECT_TRUE(observed[1].in_transaction);
    EXPECT_EQ(observed[1].kind, PostgresLayoutSource::RefReadKind::RelationRow);

    // Indexes
    EXPECT_EQ(pg_src.effect_id_segment(p_own_a, p_par, sha256_raw("eff")), 1u);
    EXPECT_EQ(pg_src.effect_id_segment(p_own_a, p_par, sha256_raw("z")), std::nullopt);
    EXPECT_EQ(pg_src.capsule_segment(p_own_a, p_par, sha256_raw("cap")), 1u);
    EXPECT_EQ(pg_src.synthesis_head_segment(p_own_a, p_par, sha256_raw("syn")), 1u);
    const auto gen_loc = pg_src.generation(p_own_a, p_lin, 7);
    ASSERT_TRUE(gen_loc.has_value());
    EXPECT_EQ(gen_loc->lineage_segment_sequence, 1u);
    EXPECT_EQ(gen_loc->run_ordinal, p_par);
    EXPECT_EQ(gen_loc->run_segment_sequence, 1u);
    EXPECT_EQ(pg_src.generation(p_own_a, p_lin, 8), std::nullopt);
    EXPECT_EQ(pg_src.child_segment(p_own_a, mv3::RelationSubject{p_par}, p_kid), 1u);
    EXPECT_TRUE(pg_src.has_child_row(p_own_a, mv3::RelationSubject{p_par}, p_kid, 1));
    EXPECT_FALSE(pg_src.has_child_row(p_own_a, mv3::RelationSubject{p_par}, p_kid, 2));
    EXPECT_EQ(pg_src.children_of(p_own_a, mv3::RelationSubject{p_par}),
              (std::vector<std::pair<std::uint64_t, std::uint64_t>>{{p_kid, 1}, {p_kid2, 2}}));

    // Segment columns, headers, head & captured snapshot sources
    EXPECT_EQ(pg_src.segment_columns({rv3::StreamKind::Lineage, p_lin, 1}),
              (mv3::StoredSegmentColumns{std::nullopt, std::uint64_t{7}}));
    EXPECT_EQ(pg_src.segment_columns({rv3::StreamKind::Relation, p_par, 1}),
              (mv3::StoredSegmentColumns{p_kid, std::nullopt}));
    EXPECT_EQ(pg_src.segment_columns({rv3::StreamKind::Run, p_par, 99}), std::nullopt);
    EXPECT_THROW((void)pg_src.segment_columns({rv3::StreamKind::CoreThread, 1, 1}), std::invalid_argument);
    EXPECT_THROW((void)pg_src.head_sequence(rv3::StreamKind::CoreThread, 1), std::invalid_argument);

    const auto hdr = pg_src.head(rv3::StreamKind::Run, p_par);
    ASSERT_TRUE(hdr.has_value());
    EXPECT_EQ(hdr->sequence, 1u);
    EXPECT_EQ(hdr->header.body_length, 9u);

    const auto write_src = pg_src.open_write_source(std::array<mv3::StreamId, 1>{mv3::StreamId{rv3::StreamKind::Run, p_par}});
    ASSERT_NE(write_src, nullptr);
    const auto w_res = write_src->fetch(std::array<rv3::SegmentKey, 1>{rv3::SegmentKey{rv3::StreamKind::Run, p_par, 1}});
    ASSERT_EQ(w_res.size(), 1u);
    ASSERT_TRUE(w_res[0].has_value());
    EXPECT_EQ(w_res[0]->segment.body, "run-seg-1");
    EXPECT_THROW((void)write_src->fetch(std::array<rv3::SegmentKey, 1>{rv3::SegmentKey{rv3::StreamKind::Lineage, p_lin, 1}}),
                 PostgresV3Error);

    const auto point_src = pg_src.open_point_read_source(rv3::SegmentKey{rv3::StreamKind::Run, p_par, 1});
    ASSERT_NE(point_src, nullptr);
    const auto p_res = point_src->fetch(std::array<rv3::SegmentKey, 2>{
        rv3::SegmentKey{rv3::StreamKind::Run, p_par, 1},
        rv3::SegmentKey{rv3::StreamKind::Lineage, p_lin, 1},
    });
    ASSERT_EQ(p_res.size(), 2u);
    ASSERT_TRUE(p_res[0].has_value());
    ASSERT_TRUE(p_res[1].has_value());
    EXPECT_EQ(p_res[1]->segment.body, "lin-seg-1");

    // Out-of-range uint64 key returns absent cleanly, matching MemoryV3Layout.
    EXPECT_EQ(pg_src.run_owner(std::numeric_limits<std::uint64_t>::max()), std::nullopt);
}

TEST_P(PostgresV3ReadsDifferentialDbTest, SharedStepScriptsMatchMemoryAcrossAllReads) {
    const auto [frame_k, script_idx]       = GetParam();
    const auto                  scripts    = mv3::differential_scripts();
    const mv3::DifferentialScript& script  = scripts.at(script_idx);
    SCOPED_TRACE(std::string(script.name) + " (k=" + std::to_string(frame_k) + ")");

    const auto                 pg_cfg = mv3::config_with_k(frame_k);
    const TestPostgresCodec    pg_codec(conn(), pg_cfg, true);
    const PostgresLayoutSource pg_source(conn());
    const BothHooksGuard       guard;

    const mv3::Both*  active_both  = nullptr;
    bool              need_reset   = false;
    bool              checked_once = false;
    ParsedLayout      prev_parsed;
    MemToPgOrdinalMap omap;

    mv3::both_hooks().on_step = [&](mv3::Both& b, const std::string& label) {
        if (&b != active_both) {
            active_both  = &b;
            checked_once = false;
            if (need_reset) {
                truncate_v3_data_tables(conn());
            }
            need_reset = true;
            create_identity_gap(conn(), "gap-owner", "gap-run", "gap-lin", 1);
            prev_parsed = ParsedLayout{};
            omap        = MemToPgOrdinalMap{};
        }
        const ParsedLayout cur_parsed = parse_layout_description(b.v3.layout().describe());
        if (checked_once && cur_parsed.raw_text == prev_parsed.raw_text) {
            if (label == "the end of the pair") {
                active_both = nullptr;
            }
            return;
        }
        sync_layout_delta_to_postgres(conn(), omap, prev_parsed, cur_parsed);
        prev_parsed  = cur_parsed;
        checked_once = true;

        expect_logical_layouts_equal(conn(), cur_parsed.raw_text, std::string(script.name) + " after: " + label);
        const auto subjects = mv3::subjects_of_both(b);
        compare_postgres_and_memory_all_reads(b.v3, pg_codec, pg_source, cur_parsed, &subjects,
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

INSTANTIATE_TEST_SUITE_P(
    FrameSizes,
    PostgresV3ReadsDifferentialDbTest,
    ::testing::Combine(::testing::Values(1ULL, 2ULL, 8ULL),
                       ::testing::Range<std::size_t>(0, mv3::differential_scripts().size())),
    [](const ::testing::TestParamInfo<DiffScriptParam>& info) {
        return "k" + std::to_string(std::get<0>(info.param)) + "_" +
               std::string(mv3::differential_scripts().at(std::get<1>(info.param)).name);
    });

TEST_P(PostgresV3ReadsPlannerDifferentialDbTest, DirectPlannerMatchesMemoryAcrossMultiGenerationFrameBoundariesAndIdentityGaps) {
    const std::uint64_t       frame_k = GetParam();
    mv3::ScopedSimulatedClock clock;
    DualPlannerWorld          w(conn(), frame_k);

    create_identity_gap(conn(), "gap-o-1", "gap-r-1", "gap-l-1", 2);
    auto par1 = mv3::with_run_data(mv3::first_pub("par-1", mv3::parent_budget(), 10), [](ProgramRunRecordData& d) {
        d.recorded_binding_set_fingerprint = mv3::digest('4');
    });
    mv3::attach_initial_lineage(par1);
    const auto par_lease = mv3::lease_for(par1, mv3::digest('6'));
    w.write_publication("1: parent first with lineage and lease", par1, nullptr, &par_lease);
    w.check_parity("1: parent first with lineage and lease");

    create_identity_gap(conn(), "gap-o-2", "gap-r-2", "gap-l-2", 1);
    auto par2                = mv3::next_pub(par1, 20);
    par2.commands            = {mv3::command_for("par-1", 1)};
    par2.context_publication = make_context_pub("par-1", 1);
    mv3::attach_same_generation_lineage(par2, *par1.run_lineage);
    w.write_publication("2: command increment + context + kept lease", par2, &par_lease, &par_lease);
    w.check_parity("2: command increment + context + kept lease");

    const auto x1 = mv3::child_record("child-x1", mv3::leaf_grant(), "par-1", 1, ProgramChildState::Publishing);
    w.write_relation("3: standalone relation insert", "par-1", true, x1);
    w.check_parity("3: standalone relation insert");

    auto child_first               = mv3::first_pub("child-p", mv3::child_grant(), 25, "par-1", 1);
    const auto c_row               = mv3::child_record("child-p", mv3::child_grant(), "par-1", 1, ProgramChildState::Dispatched);
    child_first.child_relations    = ProgramChildRelationPart{};
    child_first.child_relations->spawn = ProgramChildRelationSpawn{"par-1", 1, c_row};
    w.write_publication("4a: child spawn publication", child_first);
    w.check_parity("4a: child spawn publication");

    auto child_done                        = mv3::terminal_pub(child_first, 35);
    auto c_done_row                        = c_row;
    c_done_row.state                       = ProgramChildState::Completed;
    c_done_row.terminal_result             = child_done.run_record.terminal_result();
    child_done.child_relations             = ProgramChildRelationPart{};
    child_done.child_relations->completion = ProgramChildRelationCompletion{"par-1", 1, std::nullopt, c_done_row};
    w.write_publication("4b: child completion publication", child_done);
    w.check_parity("4b: child completion publication");

    w.write_takeover("5: takeover ending lease", "par-1", &par_lease);
    w.check_parity("5: takeover ending lease");

    ProgramTransitionPublication prev = par2;
    {
        const mv3::V3Reader r(w.pg_codec.env(), w.pg_source);
        prev.run_record     = *r.run(w.owner, "par-1");
        prev.journal_record = *r.latest(w.owner, "par-1");
        prev.run_lineage    = r.lineage(w.owner, par1.run_lineage->lineage_id());
    }
    for (int i = 2; i <= 9; ++i) {
        auto nxt = mv3::keep_pub(prev, 600 + i * 10, static_cast<std::uint64_t>(i));
        mv3::attach_same_generation_lineage(nxt, *prev.run_lineage);
        w.write_publication("6." + std::to_string(i) + ": post-takeover command increment", nxt);
        w.check_parity("6." + std::to_string(i) + ": post-takeover command increment");
        prev = nxt;
    }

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

    auto succ = mv3::first_pub("par-2", mv3::parent_budget(), 800);
    {
        const mv3::V3Reader r(w.pg_codec.env(), w.pg_source);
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

INSTANTIATE_TEST_SUITE_P(FrameSizes, PostgresV3ReadsPlannerDifferentialDbTest, ::testing::Values(1ULL, 2ULL, 8ULL));

TEST_F(PostgresV3ReadsDbTest, PlannerSelectsProfileIdFromStoredCodecProfileTableAndRefusesMissingProfileLikeMemory) {
    (void)ensure_v3_schema(conn(), mv3::config_with_k(1), false);
    PostgresLayoutSource pg_source(conn());

    const auto write_step = [&](const TestPostgresCodec& codec, const ProgramTransitionPublication& pub) {
        const mv3::V3Reader r(codec.env(), pg_source);
        const auto          prev_j   = r.latest(kOwner, pub.run_record.run_id());
        const std::string   exp_head = prev_j ? prev_j->id : std::string();
        const auto bytes = transition::prepare_transition(kOwner, exp_head, pub.run_record.continuation().fence, pub,
                                                          nullptr, nullptr, nullptr, nullptr);
        ASSERT_TRUE(bytes.has_value());
        const transition::TransitionRequest req{kOwner, exp_head, pub.run_record.continuation().fence, pub, *bytes,
                                                nullptr, nullptr, nullptr, nullptr, true};
        transition::TransitionPlan          tx;
        tx.own_relation_read = transition::TransitionPlan::RelationHeadRead{r.child_relation_head(kOwner, pub.run_record.run_id())};
        TestPostgresStage    stage(conn());
        const mv3::WritePlan plan = mv3::with_v3_read_scope(pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(stage, scoped_layout, codec.env(), {req, tx, std::nullopt, std::nullopt});
        });
        mv3::apply_v3_write_plan(stage, plan);
        stage.commit();
    };

    const auto p1 = mv3::first_pub("run-prof", mv3::solo_budget(), 10);
    {
        TestPostgresCodec c0(conn(), mv3::config_with_k(1), true);
        EXPECT_EQ(c0.write_profile_id(), 0u);
        write_step(c0, p1);
    }

    const auto p2    = mv3::with_run_data(mv3::next_pub(p1, 20), [](ProgramRunRecordData& d) { d.event_sequence = 2; });
    auto       p2_ev = p2;
    p2_ev.events     = {mv3::make_event("run-prof", 2, ProgramEventKind::Started, ProgramStartedEvent{mv3::solo_budget()}, 20, 1)};
    const auto p3    = mv3::next_pub(p2_ev, 30);
    {
        TestPostgresCodec c1(conn(), mv3::config_with_k(8), true);
        EXPECT_EQ(c1.write_profile_id(), 1u);
        write_step(c1, p2_ev);
        write_step(c1, p3);
    }

    const auto hdr_rows = exec_pg_params(
        conn(), "SELECT sequence, header FROM neograph_program_v3_run_segment ORDER BY sequence ASC",
        {}, detail::PgWireFormat::Binary);
    ASSERT_EQ(PQntuples(hdr_rows.get()), 3);
    for (int i = 0; i < 3; ++i) {
        const rv3::SegmentHeader h = rv3::decode_segment_header(pg_binary_bytes(hdr_rows.get(), i, 1));
        EXPECT_EQ(pg_binary_u64(hdr_rows.get(), i, 0), static_cast<std::uint64_t>(i + 1));
        EXPECT_EQ(h.profile_id, i == 0 ? 0ULL : 1ULL);
        EXPECT_EQ(h.index_in_frame, i == 2 ? 1ULL : 0ULL);
    }

    TestPostgresCodec   reader_codec(conn(), mv3::config_with_k(2), false);
    const mv3::V3Reader reader(reader_codec.env(), pg_source);
    EXPECT_EQ(reader_codec.profiles().profiles().size(), 2u);
    EXPECT_EQ(reader.events(kOwner, "run-prof", 0).size(), 2u);
    const auto head = reader.latest(kOwner, "run-prof");
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->id, p3.journal_record.id);

    exec_pg(conn(), "DELETE FROM neograph_program_v3_codec_profile WHERE profile_id = 1");
    TestPostgresCodec   missing_prof_codec(conn(), mv3::config_with_k(1), false);
    const mv3::V3Reader missing_reader(missing_prof_codec.env(), pg_source);
    EXPECT_EQ(record_error_of([&] { (void)missing_reader.run(kOwner, "run-prof"); }),
              std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::UnknownProfile));

    exec_pg(conn(),
            "INSERT INTO neograph_program_v3_codec_profile(profile_id, container_version, field_table_version, codec_id, restart_frame_k) "
            "VALUES(2, 1, 1, 99999, 1)");
    try {
        (void)ensure_v3_schema(conn(), mv3::config_with_k(1), false);
        ADD_FAILURE() << "expected PostgresV3Error(CodecProfileMismatch)";
    } catch (const PostgresV3Error& e) {
        EXPECT_EQ(e.reason(), PostgresV3ErrorReason::CodecProfileMismatch);
    }
}

TEST_F(PostgresV3ReadsDbTest, CorruptBytesColumnsRefsAndIndexRowsMatchMemoryRefusals) {
    mv3::ScopedSimulatedClock clock;

    // 1. Corrupt segment header / body bytes match MemoryV3Reader RecordV3ErrorCode.
    for (const bool corrupt_body : {false, true}) {
        reset_all_program_tables(conn());
        DualPlannerWorld w(conn(), 1);
        const auto       p1 = mv3::first_pub("run-c", mv3::solo_budget(), 10);
        w.write_publication("first", p1);

        {
            const auto q = exec_pg_params(
                conn(), "SELECT header, body FROM neograph_program_v3_run_segment WHERE sequence = 1",
                {}, detail::PgWireFormat::Binary);
            ASSERT_EQ(PQntuples(q.get()), 1);
            std::string hdr = pg_binary_bytes(q.get(), 0, 0);
            std::string bdy = pg_binary_bytes(q.get(), 0, 1);
            if (corrupt_body) {
                bdy.back() ^= static_cast<char>(0xffu);
                exec_pg_params(conn(), "UPDATE neograph_program_v3_run_segment SET body = $1::bytea WHERE sequence = 1",
                               std::array<detail::PgParam, 1>{detail::PgParam::binary(bdy)});
            } else {
                auto decoded = rv3::decode_segment_header(hdr);
                decoded.body_length += 1;
                hdr = rv3::encode_segment_header(decoded);
                exec_pg_params(conn(), "UPDATE neograph_program_v3_run_segment SET header = $1::bytea WHERE sequence = 1",
                               std::array<detail::PgParam, 1>{detail::PgParam::binary(hdr)});
            }
        }

        mv3::MemoryV3Storage mem2(mv3::config_with_k(1), mv3::LayoutOptions{3});
        {
            mv3::Stage                s = mem2.layout().begin_stage();
            mv3::MemoryV3StageAdapter sa(s);
            const std::string         bytes = p1.serialize_canonical();
            const transition::TransitionRequest req{kOwner, {}, p1.run_record.continuation().fence, p1, bytes,
                                                    nullptr, nullptr, nullptr, nullptr, true};
            transition::TransitionPlan tx;
            tx.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
            mv3::WritePlan plan = mv3::with_v3_read_scope(
                mv3::MemoryV3LayoutAdapter(mem2.layout()), [&](mv3::V3ScopedLayout scoped_layout) {
                    return mv3::plan_v3_publication(
                        sa, scoped_layout, mv3::make_v3_codec_env(mem2.codec()),
                        {req, tx, std::nullopt, std::nullopt});
                });
            if (corrupt_body) {
                plan.segments.at(0).segment.body.back() ^= static_cast<char>(0xffu);
            } else {
                auto decoded = rv3::decode_segment_header(plan.segments.at(0).segment.header);
                decoded.body_length += 1;
                plan.segments.at(0).segment.header = rv3::encode_segment_header(decoded);
            }
            mv3::apply_v3_write_plan(sa, plan);
            ASSERT_TRUE(s.check().ok());
            ASSERT_TRUE(s.commit());
        }

        const mv3::MemoryV3Reader mr(mem2);
        const mv3::V3Reader       pr(w.pg_codec.env(), w.pg_source);
        const auto                m_err = record_error_of([&] { (void)mr.run(kOwner, "run-c"); });
        const auto                p_err = record_error_of([&] { (void)pr.run(kOwner, "run-c"); });
        ASSERT_TRUE(m_err.has_value());
        EXPECT_EQ(p_err, m_err);
    }

    // 2. Corrupt CBOR in header & peers + missing/unused peers.
    {
        const std::string bad_cbor(1, static_cast<char>(0xffu));
        const std::string wrong_cbor(1, '\x00');
        reset_all_program_tables(conn());
        DualPlannerWorld w(conn(), 1);
        auto             p1 = mv3::first_pub("run-lin", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(p1);
        w.write_publication("first with lineage", p1);
        const mv3::V3Reader pr(w.pg_codec.env(), w.pg_source);

        exec_pg_params(conn(), "UPDATE neograph_program_v3_run_segment SET peers = $1::bytea WHERE sequence = 1",
                       std::array<detail::PgParam, 1>{detail::PgParam::binary(bad_cbor)});
        EXPECT_EQ(record_error_of([&] { (void)pr.run(kOwner, "run-lin"); }),
                  std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::IndefiniteLength));

        exec_pg_params(conn(), "UPDATE neograph_program_v3_run_segment SET peers = $1::bytea WHERE sequence = 1",
                       std::array<detail::PgParam, 1>{detail::PgParam::binary(wrong_cbor)});
        EXPECT_EQ(record_error_of([&] { (void)pr.run(kOwner, "run-lin"); }),
                  std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::BadPeers));

        exec_pg(conn(), "UPDATE neograph_program_v3_run_segment SET peers = NULL WHERE sequence = 1");
        EXPECT_EQ(record_error_of([&] { (void)pr.run(kOwner, "run-lin"); }),
                  std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::MissingReference));

        exec_pg_params(conn(), "UPDATE neograph_program_v3_run_segment SET header = $1::bytea WHERE sequence = 1",
                       std::array<detail::PgParam, 1>{detail::PgParam::binary(bad_cbor)});
        EXPECT_EQ(record_error_of([&] { (void)pr.run(kOwner, "run-lin"); }),
                  std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::IndefiniteLength));

        exec_pg_params(conn(), "UPDATE neograph_program_v3_run_segment SET header = $1::bytea WHERE sequence = 1",
                       std::array<detail::PgParam, 1>{detail::PgParam::binary(wrong_cbor)});
        EXPECT_EQ(record_error_of([&] { (void)pr.run(kOwner, "run-lin"); }),
                  std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::BadHeader));
    }

    // UnusedPeer
    {
        reset_all_program_tables(conn());
        DualPlannerWorld w(conn(), 1);
        w.write_publication("parent", mv3::first_pub("par-p", mv3::parent_budget(), 10));
        auto c_first = mv3::first_pub("child-p", mv3::child_grant(), 20, "par-p", 1);
        c_first.child_relations = ProgramChildRelationPart{};
        c_first.child_relations->spawn =
            ProgramChildRelationSpawn{"par-p", 1, mv3::child_record("child-p", mv3::child_grant(), "par-p", 1, ProgramChildState::Dispatched)};
        w.write_publication("child", c_first);

        const auto own_ord   = *w.pg_source.find_owner(kOwner);
        const auto par_ord   = *w.pg_source.find_run(own_ord, "par-p");
        const auto child_ord = *w.pg_source.find_run(own_ord, "child-p");
        const std::string unused = rv3::encode_transaction_peers(
            std::vector<rv3::TransactionPeer>{{rv3::StreamKind::Relation, par_ord, 1}});
        const std::string child_ord_s = std::to_string(child_ord);
        exec_pg_params(
            conn(), "UPDATE neograph_program_v3_run_segment SET peers = $1::bytea WHERE run_ordinal = $2::int8",
            std::array<detail::PgParam, 2>{detail::PgParam::binary(unused),
                                           detail::PgParam::text(child_ord_s)});
        const mv3::V3Reader pr(w.pg_codec.env(), w.pg_source);
        EXPECT_EQ(record_error_of([&] { (void)pr.run(kOwner, "child-p"); }),
                  std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::UnusedPeer));
    }

    // 3. Ref & table column mismatches match CorruptReason values.
    const auto expect_corrupt = [&](mv3::CorruptReason want, auto mutate_pg, auto read_pg) {
        reset_all_program_tables(conn());
        DualPlannerWorld w(conn(), 1);
        auto p1 = mv3::with_run_data(mv3::first_pub("run-col", mv3::parent_budget(), 10), [](ProgramRunRecordData& d) {
            d.recorded_binding_set_fingerprint = mv3::digest('4');
        });
        mv3::attach_initial_lineage(p1);
        const auto lease1 = mv3::lease_for(p1, mv3::digest('6'));
        w.write_publication("p1", p1, nullptr, &lease1);

        auto p2       = mv3::next_pub(p1, 20);
        p2.commands   = {mv3::command_for("run-col", 1)};
        mv3::attach_same_generation_lineage(p2, *p1.run_lineage);
        w.write_publication("p2", p2, &lease1, &lease1);

        const auto child = mv3::child_record("kid-1", mv3::leaf_grant(), "run-col", 1, ProgramChildState::Publishing);
        w.write_relation("rel1", "run-col", true, child);

        mutate_pg(w);
        const mv3::V3Reader pr(w.pg_codec.env(), w.pg_source);
        const mv3::V3Reads  preads(w.pg_codec.env(), w.pg_source, kOwner);
        EXPECT_EQ(corrupt_reason_of([&] { read_pg(w, pr, preads); }), std::optional<mv3::CorruptReason>(want));
    };

    const std::string mismatch_id = mv3::digest('e');

    expect_corrupt(
        mv3::CorruptReason::RefHeadId,
        [&](DualPlannerWorld&) {
            exec_pg_params(conn(), "UPDATE neograph_program_v3_run_ref SET head_id = $1::text",
                           std::array<detail::PgParam, 1>{detail::PgParam::text(mismatch_id)});
        },
        [](DualPlannerWorld&, const mv3::V3Reader& pr, const mv3::V3Reads&) {
            (void)pr.run_publication_head(kOwner, "run-col");
        });

    expect_corrupt(
        mv3::CorruptReason::RefFence,
        [&](DualPlannerWorld&) { exec_pg(conn(), "UPDATE neograph_program_v3_run_ref SET fence = fence + 1"); },
        [](DualPlannerWorld&, const mv3::V3Reader& pr, const mv3::V3Reads&) { (void)pr.run(kOwner, "run-col"); });

    expect_corrupt(
        mv3::CorruptReason::BeyondRef,
        [&](DualPlannerWorld&) {
            exec_pg(conn(), "UPDATE neograph_program_v3_run_ref SET sequence = 1, latest_command_sequence = NULL");
        },
        [](DualPlannerWorld& w, const mv3::V3Reader&, const mv3::V3Reads&) {
            const auto run_ord = *w.pg_source.find_run(*w.pg_source.find_owner(kOwner), "run-col");
            mv3::with_v3_read_scope(w.pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
                (void)mv3::read_v3_run_segment(scoped_layout, w.pg_codec.env(), run_ord, 2);
            });
        });

    expect_corrupt(
        mv3::CorruptReason::SegmentNotHeld,
        [&](DualPlannerWorld&) {
            exec_pg(conn(),
                    "DO $$ DECLARE c text; BEGIN "
                    "FOR c IN SELECT conname FROM pg_constraint "
                    "WHERE conrelid = 'neograph_program_v3_run_ref'::regclass AND contype = 'f' LOOP "
                    "EXECUTE format('ALTER TABLE neograph_program_v3_run_ref DROP CONSTRAINT %I', c); "
                    "END LOOP; END $$;");
            exec_pg(conn(), "UPDATE neograph_program_v3_run_ref SET sequence = 99");
        },
        [](DualPlannerWorld&, const mv3::V3Reader& pr, const mv3::V3Reads&) { (void)pr.run(kOwner, "run-col"); });

    expect_corrupt(
        mv3::CorruptReason::LeaseColumns,
        [&](DualPlannerWorld&) {
            exec_pg_params(conn(), "UPDATE neograph_program_v3_run_ref SET lease_id = $1::text",
                           std::array<detail::PgParam, 1>{detail::PgParam::text(mismatch_id)});
        },
        [](DualPlannerWorld&, const mv3::V3Reader& pr, const mv3::V3Reads&) {
            (void)pr.execution_lease(kOwner, "run-col");
        });

    expect_corrupt(
        mv3::CorruptReason::CommandColumn,
        [&](DualPlannerWorld&) {
            exec_pg(conn(), "UPDATE neograph_program_v3_run_ref SET latest_command_sequence = NULL");
        },
        [](DualPlannerWorld&, const mv3::V3Reader& pr, const mv3::V3Reads&) {
            (void)pr.command_publication_head(kOwner, "run-col");
        });

    expect_corrupt(
        mv3::CorruptReason::RefHeadId,
        [&](DualPlannerWorld&) {
            exec_pg_params(conn(), "UPDATE neograph_program_v3_lineage_ref SET head_id = $1::text",
                           std::array<detail::PgParam, 1>{detail::PgParam::text(mismatch_id)});
        },
        [](DualPlannerWorld&, const mv3::V3Reader& pr, const mv3::V3Reads&) { (void)pr.run_lineage(kOwner, "run-col"); });

    expect_corrupt(
        mv3::CorruptReason::RefHeadId,
        [&](DualPlannerWorld&) {
            exec_pg_params(conn(), "UPDATE neograph_program_v3_relation_ref SET head_id = $1::text",
                           std::array<detail::PgParam, 1>{detail::PgParam::text(mismatch_id)});
        },
        [](DualPlannerWorld&, const mv3::V3Reader& pr, const mv3::V3Reads&) {
            (void)pr.child_relation_head(kOwner, "run-col");
        });

    expect_corrupt(
        mv3::CorruptReason::NoTableRow,
        [&](DualPlannerWorld& w) {
            const auto        own_ord = *w.pg_source.find_owner(kOwner);
            const std::string own_s   = std::to_string(own_ord);
            const std::string ghost_name = "ghost-lin";
            const auto        g_res   = exec_pg_params(
                conn(), schema::kInsertLineageSql,
                std::array<detail::PgParam, 2>{detail::PgParam::text(own_s), detail::PgParam::text(ghost_name)});
            ASSERT_EQ(PQntuples(g_res.get()), 1);
            const std::string ghost_lin_s = pg_text(g_res.get(), 0, 0);
            exec_pg_params(conn(), "UPDATE neograph_program_v3_run SET lineage_ordinal = $1::int8",
                           std::array<detail::PgParam, 1>{detail::PgParam::text(ghost_lin_s)});
        },
        [](DualPlannerWorld&, const mv3::V3Reader& pr, const mv3::V3Reads&) { (void)pr.run_lineage(kOwner, "run-col"); });

    expect_corrupt(
        mv3::CorruptReason::RunLineageColumn,
        [&](DualPlannerWorld&) { exec_pg(conn(), "UPDATE neograph_program_v3_run SET lineage_ordinal = NULL"); },
        [](DualPlannerWorld&, const mv3::V3Reader& pr, const mv3::V3Reads&) { (void)pr.run(kOwner, "run-col"); });

    // 4. GenerationColumn, GenerationRow, GenerationPeer, EffectRow, and ChildIndex corruption parity.
    {
        reset_all_program_tables(conn());
        DualPlannerWorld w(conn(), 1);
        auto             p1 = mv3::first_pub("run-gen", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(p1);
        w.write_publication("p1", p1);
        auto p2 = mv3::next_pub(p1, 20);
        mv3::attach_same_generation_lineage(p2, *p1.run_lineage);
        w.write_publication("p2", p2);

        const auto owner_ord = *w.pg_source.find_owner(kOwner);
        const auto lin_ord   = *w.pg_source.find_lineage(owner_ord, p1.run_lineage->lineage_id());
        const auto run_ord   = *w.pg_source.find_run(owner_ord, "run-gen");
        const mv3::V3Reader pr(w.pg_codec.env(), w.pg_source);

        exec_pg(conn(), "UPDATE neograph_program_v3_lineage_segment SET generation_ordinal = 9 WHERE sequence = 1");
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_lineage_segment(scoped_layout, w.pg_codec.env(), lin_ord, 1);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::GenerationColumn));

        exec_pg(conn(), "UPDATE neograph_program_v3_lineage_segment SET generation_ordinal = 1 WHERE sequence = 1");
        exec_pg(conn(), "DELETE FROM neograph_program_v3_generation_index");
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_lineage_segment(scoped_layout, w.pg_codec.env(), lin_ord, 1);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::GenerationRow));

        const std::string own_s = std::to_string(owner_ord);
        const std::string lin_s = std::to_string(lin_ord);
        const std::string run_s = std::to_string(run_ord);
        const std::string one   = "1";
        const std::string two   = "2";
        exec_pg_params(
            conn(), schema::kInsertGenerationIndexSql,
            std::array<detail::PgParam, 6>{
                detail::PgParam::text(own_s), detail::PgParam::text(lin_s), detail::PgParam::text(one),
                detail::PgParam::text(two), detail::PgParam::text(run_s), detail::PgParam::text(one),
            });
        EXPECT_EQ(corrupt_reason_of([&] { (void)pr.generation_initial_publication(kOwner, p1.run_lineage->lineage_id(), 1); }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::GenerationPeer));
    }

    {
        reset_all_program_tables(conn());
        DualPlannerWorld w(conn(), 1);
        const auto       p1 = mv3::first_pub("run-eff", mv3::solo_budget(), 10);
        w.write_publication("p1", p1);
        const auto p2 = mv3::interrupted_effect_pub(p1);
        w.write_publication("p2", p2);
        const auto        owner_ord = *w.pg_source.find_owner(kOwner);
        const auto        run_ord   = *w.pg_source.find_run(owner_ord, "run-eff");
        const std::string eff_id    = p2.effects.at(0).effect().effect_id();

        exec_pg(conn(), "UPDATE neograph_program_v3_effect_id_index SET sequence = 1");
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_by_effect_id(scoped_layout, w.pg_codec.env(), owner_ord, run_ord, eff_id);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::IndexRowRecord));

        exec_pg(conn(), "DELETE FROM neograph_program_v3_effect_id_index");
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_run_segment(scoped_layout, w.pg_codec.env(), run_ord, 2);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::EffectRow));
    }

    {
        reset_all_program_tables(conn());
        DualPlannerWorld w(conn(), 1);
        w.write_publication("p1", mv3::first_pub("par-c", mv3::parent_budget(), 10));
        w.write_relation("ins kid1", "par-c", true, mv3::child_record("kid-1", mv3::leaf_grant(), "par-c", 1, ProgramChildState::Publishing));
        w.write_relation("ins kid2", "par-c", true, mv3::child_record("kid-2", mv3::leaf_grant(), "par-c", 1, ProgramChildState::Publishing));
        const auto owner_ord = *w.pg_source.find_owner(kOwner);
        const auto par_ord   = *w.pg_source.find_run(owner_ord, "par-c");
        const auto kid2_ord  = *w.pg_source.find_run(owner_ord, "kid-2");
        const mv3::V3Reader pr(w.pg_codec.env(), w.pg_source);

        const std::string own_s  = std::to_string(owner_ord);
        const std::string par_s  = std::to_string(par_ord);
        const std::string kid2_s = std::to_string(kid2_ord);
        exec_pg_params(conn(), "DELETE FROM neograph_program_v3_child_index WHERE child_run_ordinal = $1::int8",
                       std::array<detail::PgParam, 1>{detail::PgParam::text(kid2_s)});
        const std::string one = "1";
        exec_pg_params(
            conn(), schema::kInsertChildIndexSql,
            std::array<detail::PgParam, 4>{detail::PgParam::text(own_s), detail::PgParam::text(par_s),
                                           detail::PgParam::text(kid2_s), detail::PgParam::text(one)});
        EXPECT_EQ(corrupt_reason_of([&] { (void)pr.child_relation(kOwner, "par-c", "kid-2"); }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::IndexRowRecord));

        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_relation_segment(scoped_layout, w.pg_codec.env(),
                                                              mv3::RelationSubject{par_ord}, 2);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::ChildRow));

        exec_pg_params(
            conn(), "UPDATE neograph_program_v3_relation_segment SET child_run_ordinal = $1::int8 WHERE sequence = 1",
            std::array<detail::PgParam, 1>{detail::PgParam::text(par_s)});
        EXPECT_EQ(corrupt_reason_of([&] {
                      mv3::with_v3_read_scope(w.pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
                          (void)mv3::read_v3_relation_segment(scoped_layout, w.pg_codec.env(),
                                                              mv3::RelationSubject{par_ord}, 1);
                      });
                  }),
                  std::optional<mv3::CorruptReason>(mv3::CorruptReason::ChildColumn));
    }

    // 5. HistoryCorrupt(EventSequence)
    {
        reset_all_program_tables(conn());
        DualPlannerWorld w(conn(), 1);
        const auto       p1 = mv3::first_pub("run-dup", mv3::solo_budget(), 10);
        w.write_publication("p1", p1);
        auto p2   = mv3::with_run_data(mv3::next_pub(p1, 20), [](ProgramRunRecordData& d) { d.event_sequence = 2; });
        p2.events = {mv3::make_event("run-dup", 2, ProgramEventKind::Started, ProgramStartedEvent{mv3::solo_budget()}, 20, 1)};
        w.write_publication("p2", p2);
        auto p3   = mv3::next_pub(p2, 30);
        p3.events = p2.events;
        w.write_publication_unchecked("p3", p3);
        const mv3::MemoryV3Reader mr(w.mem);
        const mv3::V3Reader       pr(w.pg_codec.env(), w.pg_source);
        EXPECT_EQ(history_reason_of([&] { (void)mr.events(kOwner, "run-dup", 0); }),
                  std::optional<mv3::HistoryReason>(mv3::HistoryReason::EventSequence));
        EXPECT_EQ(history_reason_of([&] { (void)pr.events(kOwner, "run-dup", 0); }),
                  std::optional<mv3::HistoryReason>(mv3::HistoryReason::EventSequence));
    }
}

void commit_publication_on_connection(DualPlannerWorld& w,
                                      PGconn* target_conn,
                                      PostgresLayoutSource& target_source,
                                      const std::string& step_name,
                                      const ProgramTransitionPublication& pub,
                                      const ProgramExecutionLease* expected_lease = nullptr,
                                      const ProgramExecutionLease* next_lease     = nullptr) {
    w.track_pub(pub);
    const mv3::MemoryV3Reader m_reader(w.mem);
    const auto                prev          = m_reader.latest(w.owner, pub.run_record.run_id());
    const std::string         expected_head = prev ? prev->id : std::string();
    const std::uint64_t       fence         = pub.run_record.continuation().fence;
    const auto                bytes =
        transition::prepare_transition(w.owner, expected_head, fence, pub, nullptr, nullptr, expected_lease, next_lease);
    ASSERT_TRUE(bytes.has_value()) << step_name;

    const auto current_m = m_reader.current_run(w.owner, pub.run_record.run_id(), pub.journal_record.id, true);
    std::optional<transition::CurrentHead> head_m;
    if (current_m) head_m.emplace(current_m->head());
    mv3::MemoryV3Reads                m_reads(w.mem, w.owner);
    const transition::TransitionRequest req{
        w.owner, expected_head, fence, pub, *bytes, nullptr, nullptr, expected_lease, next_lease, true};
    transition::TransitionPlan tx_plan;
    const auto                 verdict = transition::validate_transition(
        req, head_m ? &*head_m : nullptr, (current_m && current_m->lease) ? &*current_m->lease : nullptr, m_reads,
        tx_plan);
    ASSERT_EQ(verdict, transition::TransitionVerdict::Proceed) << step_name;

    std::optional<ProgramChildRelationHead> parent_rel_before;
    std::optional<ProgramChildRelationHead> own_rel_before;
    if (tx_plan.relation_head) {
        parent_rel_before = m_reads.relation_head(tx_plan.relation_head->data().parent_run_id,
                                                  transition::TransitionReads::Lock::None);
    }
    if (tx_plan.closed_relation_head) {
        own_rel_before = m_reads.relation_head(tx_plan.closed_relation_head->data().parent_run_id,
                                               transition::TransitionReads::Lock::None);
    }
    const mv3::PublicationWrite pw{req, tx_plan, parent_rel_before, own_rel_before};

    mv3::Stage                 m_stage_raw = w.mem.layout().begin_stage();
    mv3::MemoryV3StageAdapter  m_stage(m_stage_raw);
    mv3::MemoryV3LayoutAdapter m_layout(w.mem.layout());
    const mv3::WritePlan       m_plan = mv3::with_v3_read_scope(m_layout, [&](mv3::V3ScopedLayout scoped_layout) {
        return mv3::plan_v3_publication(m_stage, scoped_layout, mv3::make_v3_codec_env(w.mem.codec()), pw);
    });
    mv3::apply_v3_write_plan(m_stage, m_plan);
    ASSERT_TRUE(m_stage_raw.check().ok()) << step_name;
    ASSERT_TRUE(m_stage_raw.commit()) << step_name;

    TestPostgresStage    p_stage(target_conn);
    const mv3::WritePlan p_plan = mv3::with_v3_read_scope(target_source, [&](mv3::V3ScopedLayout scoped_layout) {
        return mv3::plan_v3_publication(p_stage, scoped_layout, w.pg_codec.env(), pw);
    });
    mv3::apply_v3_write_plan(p_stage, p_plan);
    p_stage.commit();
}

void commit_relation_on_connection(DualPlannerWorld& w,
                                   PGconn* target_conn,
                                   PostgresLayoutSource& target_source,
                                   const std::string& step_name,
                                   const std::string& parent_run_id,
                                   bool is_insert,
                                   const ProgramChildRecord& child) {
    w.subjects.runs.insert(parent_run_id);
    w.subjects.children.insert(child.child_run_id);
    mv3::MemoryV3Reads        m_reads(w.mem, w.owner);
    const mv3::MemoryV3Reader m_reader(w.mem);
    const auto                parent_run = m_reader.run(w.owner, parent_run_id);
    ASSERT_TRUE(parent_run.has_value());
    const auto planned =
        is_insert
            ? transition::plan_relation_insert(m_reads, w.owner, parent_run_id, parent_run->continuation().fence, child,
                                               false)
            : transition::plan_relation_update(m_reads, w.owner, parent_run_id, parent_run->continuation().fence,
                                               std::nullopt, child, nullptr);
    ASSERT_EQ(planned.status, ProgramChildRelationStatus::Applied) << step_name;
    const auto               head_before = m_reader.child_relation_head(w.owner, parent_run_id);
    const mv3::RelationWrite rw{w.owner, *planned.row, *planned.head, head_before, planned.parent_read};

    mv3::Stage                 m_stage_raw = w.mem.layout().begin_stage();
    mv3::MemoryV3StageAdapter  m_stage(m_stage_raw);
    mv3::MemoryV3LayoutAdapter m_layout(w.mem.layout());
    const mv3::WritePlan       m_plan = mv3::with_v3_read_scope(m_layout, [&](mv3::V3ScopedLayout scoped_layout) {
        return mv3::plan_v3_relation(m_stage, scoped_layout, mv3::make_v3_codec_env(w.mem.codec()), rw);
    });
    mv3::apply_v3_write_plan(m_stage, m_plan);
    ASSERT_TRUE(m_stage_raw.check().ok()) << step_name;
    ASSERT_TRUE(m_stage_raw.commit()) << step_name;

    TestPostgresStage    p_stage(target_conn);
    const mv3::WritePlan p_plan = mv3::with_v3_read_scope(target_source, [&](mv3::V3ScopedLayout scoped_layout) {
        return mv3::plan_v3_relation(p_stage, scoped_layout, w.pg_codec.env(), rw);
    });
    mv3::apply_v3_write_plan(p_stage, p_plan);
    p_stage.commit();
}

TEST_F(PostgresV3ReadsDbTest, ChildRelationsReadSeesSingleSnapshotAcrossConcurrentChildCloseAndSpawn) {
    mv3::ScopedSimulatedClock clock;
    DualPlannerWorld          w(conn(), 1);
    w.write_publication("parent", mv3::first_pub("par-snap", mv3::parent_budget(), 10));

    const auto kid1 = mv3::child_record("kid-1", mv3::leaf_grant(), "par-snap", 1, ProgramChildState::Publishing);
    w.write_relation("ins kid1", "par-snap", true, kid1);
    auto kid1_disp  = kid1;
    kid1_disp.state = ProgramChildState::Dispatched;
    w.write_relation("disp kid1", "par-snap", false, kid1_disp);
    w.write_relation("ins kid2", "par-snap", true,
                     mv3::child_record("kid-2", mv3::leaf_grant(), "par-snap", 1, ProgramChildState::Publishing));

    PgConnPtr            conn2 = connect_pg(std::getenv("NEOGRAPH_TEST_POSTGRES_URL"));
    PostgresLayoutSource pg_source2(conn2.get());
    const mv3::V3Reader  pr(w.pg_codec.env(), w.pg_source);
    const auto           head_before = pr.child_relation_head(kOwner, "par-snap");
    ASSERT_TRUE(head_before.has_value());
    ASSERT_EQ(head_before->epoch(), 3u);

    bool                                                interleaved = false;
    std::vector<PostgresLayoutSource::RefReadObservation> observed;
    w.pg_source.set_ref_read_observer([&](const PostgresLayoutSource::RefReadObservation& obs) {
        observed.push_back(obs);
        if (!interleaved && obs.kind == PostgresLayoutSource::RefReadKind::RelationParent) {
            interleaved      = true;
            auto kid1_closed = kid1_disp;
            kid1_closed.state = ProgramChildState::Cancelled;
            kid1_closed.terminal_result =
                record_v3_cases::relation_child_result("kid-1", ProgramTerminalStatus::Cancelled);
            commit_relation_on_connection(w, conn2.get(), pg_source2, "close kid1", "par-snap", false, kid1_closed);
            commit_relation_on_connection(
                w, conn2.get(), pg_source2, "spawn kid3", "par-snap", true,
                mv3::child_record("kid-3", mv3::leaf_grant(), "par-snap", 1, ProgramChildState::Publishing));
        }
    });

    const auto open_rows = pr.child_relations(kOwner, "par-snap", true);
    w.pg_source.clear_ref_read_observer();

    EXPECT_TRUE(interleaved);
    EXPECT_EQ(PQtransactionStatus(conn()), PQTRANS_IDLE);
    // The batch read takes the relation head once, inside the snapshot; the commits arrive during that read and the
    // rows are wholly the state before them.
    ASSERT_EQ(observed.size(), 1u);
    for (const auto& obs : observed) {
        EXPECT_TRUE(obs.in_transaction);
        EXPECT_EQ(obs.sequence, std::optional<std::uint64_t>{3u});
        EXPECT_EQ(obs.head_id, head_before->id());
    }
    ASSERT_EQ(open_rows.size(), 2u);
    EXPECT_EQ(open_rows[0].child_run_id(), "kid-1");
    EXPECT_EQ(open_rows[0].child().state, ProgramChildState::Dispatched);
    EXPECT_EQ(open_rows[1].child_run_id(), "kid-2");
    EXPECT_EQ(open_rows[1].child().state, ProgramChildState::Publishing);

    const auto post_rows = pr.child_relations(kOwner, "par-snap", true);
    ASSERT_EQ(post_rows.size(), 2u);
    EXPECT_EQ(post_rows[0].child_run_id(), "kid-2");
    EXPECT_EQ(post_rows[1].child_run_id(), "kid-3");
}

TEST_F(PostgresV3ReadsDbTest, CurrentRunReadSeesSingleSnapshotAcrossConcurrentLeaseRelease) {
    mv3::ScopedSimulatedClock clock;
    DualPlannerWorld          w(conn(), 1);
    const auto p1 = mv3::with_run_data(
        mv3::first_pub("run-lease-snap", mv3::solo_budget(), 10),
        [](ProgramRunRecordData& d) { d.recorded_binding_set_fingerprint = mv3::digest('4'); });
    const auto lease1 = mv3::lease_for(p1, mv3::digest('6'));
    w.write_publication("p1", p1, nullptr, &lease1);
    auto p2     = mv3::next_pub(p1, 20);
    p2.commands = {mv3::command_for("run-lease-snap", 1)};
    w.write_publication("p2", p2, &lease1, &lease1);

    PgConnPtr            conn2 = connect_pg(std::getenv("NEOGRAPH_TEST_POSTGRES_URL"));
    PostgresLayoutSource pg_source2(conn2.get());

    bool                                                interleaved = false;
    std::vector<PostgresLayoutSource::RefReadObservation> observed;
    w.pg_source.set_ref_read_observer([&](const PostgresLayoutSource::RefReadObservation& obs) {
        observed.push_back(obs);
        if (!interleaved && obs.kind == PostgresLayoutSource::RefReadKind::Run) {
            interleaved   = true;
            const auto p3 = mv3::next_pub(p2, 30);
            commit_publication_on_connection(w, conn2.get(), pg_source2, "release lease", p3, &lease1, nullptr);
        }
    });

    const mv3::V3Reader          pr(w.pg_codec.env(), w.pg_source);
    std::optional<mv3::CurrentRun> cur;
    EXPECT_NO_THROW(cur = pr.current_run(kOwner, "run-lease-snap", p2.journal_record.id, true));
    w.pg_source.clear_ref_read_observer();

    EXPECT_TRUE(interleaved);
    EXPECT_EQ(PQtransactionStatus(conn()), PQTRANS_IDLE);
    ASSERT_TRUE(cur.has_value());
    EXPECT_EQ(cur->journal_record.sequence, 2u);
    ASSERT_TRUE(cur->lease.has_value());
    EXPECT_EQ(cur->lease->serialize_canonical(), lease1.serialize_canonical());
    // The read takes the run ref once and carries it down; the commit arrives during that read and the result is
    // wholly the state before it (journal 2 with the lease).
    ASSERT_EQ(observed.size(), 1u);
    for (const auto& obs : observed) {
        EXPECT_TRUE(obs.in_transaction);
        EXPECT_EQ(obs.sequence, std::optional<std::uint64_t>{2u});
        EXPECT_EQ(obs.head_id, p2.journal_record.id);
    }

    const auto post = pr.current_run(kOwner, "run-lease-snap", "", true);
    ASSERT_TRUE(post.has_value());
    EXPECT_EQ(post->journal_record.sequence, 3u);
    EXPECT_FALSE(post->lease.has_value());
}

TEST_F(PostgresV3ReadsDbTest, StreamReplayReadSeesSingleSnapshotAcrossConcurrentCommandAppend) {
    mv3::ScopedSimulatedClock clock;
    DualPlannerWorld          w(conn(), 1);
    const auto                p1 = mv3::first_pub("run-cmd-snap", mv3::solo_budget(), 10);
    w.write_publication("p1", p1);

    PgConnPtr            conn2 = connect_pg(std::getenv("NEOGRAPH_TEST_POSTGRES_URL"));
    PostgresLayoutSource pg_source2(conn2.get());

    std::size_t                                         run_ref_reads = 0;
    bool                                                interleaved   = false;
    std::vector<PostgresLayoutSource::RefReadObservation> observed;
    w.pg_source.set_ref_read_observer([&](const PostgresLayoutSource::RefReadObservation& obs) {
        observed.push_back(obs);
        if (obs.kind == PostgresLayoutSource::RefReadKind::Run && ++run_ref_reads == 2 && !interleaved) {
            interleaved = true;
            auto p2     = mv3::next_pub(p1, 20);
            p2.commands = {mv3::command_for("run-cmd-snap", 1)};
            commit_publication_on_connection(w, conn2.get(), pg_source2, "append command", p2);
        }
    });

    const mv3::V3Reader                         pr(w.pg_codec.env(), w.pg_source);
    std::vector<ProgramContextPublication>      contexts;
    EXPECT_NO_THROW(contexts = pr.context_publications(kOwner, "run-cmd-snap", 0));
    w.pg_source.clear_ref_read_observer();

    EXPECT_TRUE(interleaved);
    EXPECT_EQ(PQtransactionStatus(conn()), PQTRANS_IDLE);
    EXPECT_TRUE(contexts.empty());
    // The commit is injected at the second ref read, so the call makes at least two, and every one sees the state before it.
    ASSERT_GE(observed.size(), 2u);
    for (const auto& obs : observed) {
        EXPECT_TRUE(obs.in_transaction);
        EXPECT_EQ(obs.sequence, std::optional<std::uint64_t>{1u});
        EXPECT_EQ(obs.head_id, p1.journal_record.id);
    }

    const auto cmds = pr.javascript_commands(kOwner, "run-cmd-snap", 0);
    ASSERT_EQ(cmds.size(), 1u);
    EXPECT_EQ(cmds[0].sequence(), 1u);
}

TEST_F(PostgresV3ReadsDbTest, ReadInsideActiveWriteTransactionUsesCallerTransactionWithoutCommittingIt) {
    mv3::ScopedSimulatedClock clock;
    DualPlannerWorld          w(conn(), 1);
    PgConnPtr                 conn2 = connect_pg(std::getenv("NEOGRAPH_TEST_POSTGRES_URL"));
    PostgresLayoutSource      pg_source2(conn2.get());

    exec_pg(conn(), schema::kBeginSql);
    const auto p1 = mv3::first_pub("run-in-tx", mv3::solo_budget(), 10);
    const auto bytes =
        transition::prepare_transition(w.owner, "", 1, p1, nullptr, nullptr, nullptr, nullptr);
    ASSERT_TRUE(bytes.has_value());
    mv3::MemoryV3Reads                m_reads(w.mem, w.owner);
    const transition::TransitionRequest req{
        w.owner, "", 1, p1, *bytes, nullptr, nullptr, nullptr, nullptr, true};
    transition::TransitionPlan tx_plan;
    ASSERT_EQ(transition::validate_transition(req, nullptr, nullptr, m_reads, tx_plan),
              transition::TransitionVerdict::Proceed);
    const mv3::PublicationWrite pw{req, tx_plan, std::nullopt, std::nullopt};
    TestPostgresStage           stage(conn());
    const mv3::WritePlan        p_plan = mv3::with_v3_read_scope(w.pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
        return mv3::plan_v3_publication(stage, scoped_layout, w.pg_codec.env(), pw);
    });
    mv3::apply_v3_write_plan(stage, p_plan);
    stage.commit();

    std::vector<PostgresLayoutSource::RefReadObservation> observed;
    w.pg_source.set_ref_read_observer([&](const PostgresLayoutSource::RefReadObservation& obs) { observed.push_back(obs); });
    const mv3::V3Reader pr1(w.pg_codec.env(), w.pg_source);
    const auto          uncommitted = pr1.run(kOwner, "run-in-tx");
    w.pg_source.clear_ref_read_observer();

    ASSERT_TRUE(uncommitted.has_value());
    EXPECT_EQ(uncommitted->run_id(), "run-in-tx");
    EXPECT_EQ(PQtransactionStatus(conn()), PQTRANS_INTRANS);
    ASSERT_FALSE(observed.empty());
    EXPECT_TRUE(observed[0].in_transaction);
    EXPECT_EQ(mv3::V3Reader(w.pg_codec.env(), pg_source2).run(kOwner, "run-in-tx"), std::nullopt);

    exec_pg(conn(), schema::kRollbackSql);
    EXPECT_EQ(pr1.run(kOwner, "run-in-tx"), std::nullopt);
}

TEST_F(PostgresV3ReadsDbTest, EmbeddedZeroByteInLookupIdsNeverTruncatesToStoredPrefix) {
    mv3::ScopedSimulatedClock clock;
    DualPlannerWorld          w(conn(), 1);
    auto                      p1 = mv3::first_pub("run-1", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(p1);
    w.write_publication("seed run-1", p1);
    w.write_relation("seed kid-1", "run-1", true,
                     mv3::child_record("kid-1", mv3::leaf_grant(), "run-1", 1, ProgramChildState::Publishing));

    const std::string_view owner_with_nul("owner-a\0x", 9);
    const std::string_view run_with_nul("run-1\0x", 7);
    const std::string      lin_nul_buf = p1.run_lineage->lineage_id() + std::string("\0x", 2);
    const std::string_view lin_with_nul(lin_nul_buf.data(), lin_nul_buf.size());
    const std::string_view kid_with_nul("kid-1\0x", 7);

    const mv3::MemoryV3Reader mr(w.mem);
    const mv3::V3Reader       pr(w.pg_codec.env(), w.pg_source);

    EXPECT_FALSE(mr.run(kOwner, run_with_nul).has_value());
    EXPECT_FALSE(pr.run(kOwner, run_with_nul).has_value());
    EXPECT_FALSE(pr.run_publication_head(kOwner, run_with_nul).has_value());
    EXPECT_FALSE(pr.command_publication_head(kOwner, run_with_nul).has_value());
    EXPECT_FALSE(pr.latest(kOwner, run_with_nul).has_value());
    EXPECT_TRUE(pr.events(kOwner, run_with_nul, 0).empty());
    EXPECT_TRUE(pr.effects(kOwner, run_with_nul, 0).empty());
    EXPECT_TRUE(pr.javascript_commands(kOwner, run_with_nul, 0).empty());
    EXPECT_FALSE(pr.writer_is_stale(kOwner, run_with_nul, 1));
    EXPECT_FALSE(pr.current_run(kOwner, run_with_nul, "", true).has_value());

    EXPECT_FALSE(pr.run(owner_with_nul, "run-1").has_value());
    EXPECT_FALSE(pr.lineage(kOwner, lin_with_nul).has_value());
    EXPECT_FALSE(pr.child_relation(kOwner, "run-1", kid_with_nul).has_value());

    EXPECT_FALSE(w.pg_source.read_run_by_id(kOwner, run_with_nul).ordinal.has_value());
    EXPECT_FALSE(w.pg_source.read_run_by_id(owner_with_nul, "run-1").ordinal.has_value());
    EXPECT_FALSE(w.pg_source.read_lineage_by_id(kOwner, lin_with_nul).ordinal.has_value());
    EXPECT_FALSE(w.pg_source.read_relation_by_id(kOwner, run_with_nul).parent_run_ordinal.has_value());
    EXPECT_FALSE(w.pg_source.read_child_segment_by_ids(kOwner, "run-1", kid_with_nul).has_value());
}

TEST_F(PostgresV3ReadsDbTest, UnsignedValuesAboveSignedRangeReturnAbsentMatchingMemoryLayout) {
    mv3::ScopedSimulatedClock clock;
    DualPlannerWorld          w(conn(), 1);
    auto                      p1 = mv3::first_pub("run-gen", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(p1);
    w.write_publication("seed run-gen", p1);

    const auto owner_ord = *w.pg_source.find_owner(kOwner);
    const auto run_ord   = *w.pg_source.find_run(owner_ord, "run-gen");
    const auto lin_id    = p1.run_lineage->lineage_id();

    const mv3::MemoryV3Reader mr(w.mem);
    const mv3::V3Reader       pr(w.pg_codec.env(), w.pg_source);

    const std::uint64_t above = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1ULL;
    const std::uint64_t umax  = std::numeric_limits<std::uint64_t>::max();

    EXPECT_FALSE(mr.generation(kOwner, lin_id, above).has_value());
    EXPECT_FALSE(pr.generation(kOwner, lin_id, above).has_value());
    EXPECT_FALSE(mr.generation_initial_publication(kOwner, lin_id, above).has_value());
    EXPECT_FALSE(pr.generation_initial_publication(kOwner, lin_id, above).has_value());
    EXPECT_TRUE(mr.events(kOwner, "run-gen", above).empty());
    EXPECT_TRUE(pr.events(kOwner, "run-gen", above).empty());
    EXPECT_TRUE(mr.effects(kOwner, "run-gen", above).empty());
    EXPECT_TRUE(pr.effects(kOwner, "run-gen", above).empty());
    EXPECT_TRUE(mr.javascript_commands(kOwner, "run-gen", above).empty());
    EXPECT_TRUE(pr.javascript_commands(kOwner, "run-gen", above).empty());
    EXPECT_EQ(pr.writer_is_stale(kOwner, "run-gen", above), mr.writer_is_stale(kOwner, "run-gen", above));

    for (const std::uint64_t big : {above, umax}) {
        EXPECT_FALSE(w.pg_source.has_owner(big));
        EXPECT_FALSE(w.pg_source.find_run(big, "run-gen").has_value());
        EXPECT_FALSE(w.pg_source.find_lineage(big, lin_id).has_value());
        EXPECT_FALSE(w.pg_source.run_owner(big).has_value());
        EXPECT_FALSE(w.pg_source.lineage_owner(big).has_value());
        EXPECT_FALSE(w.pg_source.run_lineage(big).has_value());
        EXPECT_FALSE(w.pg_source.run_ref(big).has_value());
        EXPECT_FALSE(w.pg_source.relation_ref(mv3::RelationSubject{big}).has_value());
        EXPECT_FALSE(w.pg_source.lineage_ref(big).has_value());
        EXPECT_FALSE(w.pg_source.effect_id_segment(big, 1, sha256_raw("e")).has_value());
        EXPECT_FALSE(w.pg_source.effect_id_segment(1, big, sha256_raw("e")).has_value());
        EXPECT_FALSE(w.pg_source.capsule_segment(big, 1, sha256_raw("c")).has_value());
        EXPECT_FALSE(w.pg_source.capsule_segment(1, big, sha256_raw("c")).has_value());
        EXPECT_FALSE(w.pg_source.synthesis_head_segment(big, 1, sha256_raw("s")).has_value());
        EXPECT_FALSE(w.pg_source.synthesis_head_segment(1, big, sha256_raw("s")).has_value());
        EXPECT_FALSE(w.pg_source.generation(big, 1, 1).has_value());
        EXPECT_FALSE(w.pg_source.generation(1, big, 1).has_value());
        EXPECT_FALSE(w.pg_source.generation(1, 1, big).has_value());
        EXPECT_FALSE(w.pg_source.child_segment(big, mv3::RelationSubject{1}, 1).has_value());
        EXPECT_FALSE(w.pg_source.child_segment(1, mv3::RelationSubject{big}, 1).has_value());
        EXPECT_FALSE(w.pg_source.child_segment(1, mv3::RelationSubject{1}, big).has_value());
        EXPECT_FALSE(w.pg_source.has_child_row(big, mv3::RelationSubject{1}, 1, 1));
        EXPECT_FALSE(w.pg_source.has_child_row(1, mv3::RelationSubject{big}, 1, 1));
        EXPECT_FALSE(w.pg_source.has_child_row(1, mv3::RelationSubject{1}, big, 1));
        EXPECT_FALSE(w.pg_source.has_child_row(1, mv3::RelationSubject{1}, 1, big));
        EXPECT_TRUE(w.pg_source.children_of(big, mv3::RelationSubject{1}).empty());
        EXPECT_TRUE(w.pg_source.children_of(1, mv3::RelationSubject{big}).empty());
        EXPECT_FALSE(w.pg_source.segment_header({rv3::StreamKind::Run, big, 1}).has_value());
        EXPECT_FALSE(w.pg_source.segment_header({rv3::StreamKind::Run, run_ord, big}).has_value());
        EXPECT_FALSE(w.pg_source.segment_columns({rv3::StreamKind::Run, big, 1}).has_value());
        EXPECT_FALSE(w.pg_source.segment_columns({rv3::StreamKind::Run, run_ord, big}).has_value());
        EXPECT_FALSE(w.pg_source.head_sequence(rv3::StreamKind::Run, big).has_value());
        EXPECT_FALSE(w.pg_source.head(rv3::StreamKind::Run, big).has_value());

        const auto pt1 = w.pg_source.open_point_read_source({rv3::StreamKind::Run, big, 1});
        ASSERT_NE(pt1, nullptr);
        const auto r1 = pt1->fetch(std::array<rv3::SegmentKey, 1>{rv3::SegmentKey{rv3::StreamKind::Run, big, 1}});
        ASSERT_EQ(r1.size(), 1u);
        EXPECT_FALSE(r1[0].has_value());

        const auto pt2 = w.pg_source.open_point_read_source({rv3::StreamKind::Run, run_ord, big});
        ASSERT_NE(pt2, nullptr);
        const auto r2 = pt2->fetch(std::array<rv3::SegmentKey, 1>{rv3::SegmentKey{rv3::StreamKind::Run, run_ord, big}});
        ASSERT_EQ(r2.size(), 1u);
        EXPECT_FALSE(r2[0].has_value());
    }

    for (const std::string bad_digest : {std::string{}, std::string("bad"), std::string(64, 'a')}) {
        EXPECT_FALSE(w.pg_source.effect_id_segment(owner_ord, run_ord, bad_digest).has_value());
        EXPECT_FALSE(w.pg_source.capsule_segment(owner_ord, run_ord, bad_digest).has_value());
        EXPECT_FALSE(w.pg_source.synthesis_head_segment(owner_ord, run_ord, bad_digest).has_value());
    }
}

TEST_F(PostgresV3ReadsDbTest, OlderFormatStoreOpenedBeforeV3TablesExistReadsEmptyOnLaterV3Stream) {
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    ASSERT_NE(url, nullptr);

    PostgreSQLProgramTransitionStore::Options v2_opts;
    v2_opts.write_format = schema::kV2WriteFormat;
    PostgreSQLProgramTransitionStore older_before_v3(url, v2_opts);
    EXPECT_FALSE(detail::PostgresStoreTestAccess::has_v3_bootstrap(older_before_v3));

    PostgreSQLProgramTransitionStore::Options v3_opts;
    v3_opts.write_format = schema::kV3WriteFormat;
    PostgreSQLProgramTransitionStore v3_writer_open(url, v3_opts);
    EXPECT_TRUE(detail::PostgresStoreTestAccess::has_v3_bootstrap(v3_writer_open));

    mv3::ScopedSimulatedClock clock;
    DualPlannerWorld          w(conn(), 1);
    auto                      p1 = mv3::first_pub("run-v3-after-open", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(p1);
    w.write_publication("seed v3 run after older open", p1);
    w.write_relation("seed v3 child", "run-v3-after-open", true,
                     mv3::child_record("child-v3", mv3::leaf_grant(), "run-v3-after-open", 1,
                                       ProgramChildState::Publishing));
    const std::string wf3 = std::to_string(schema::kV3WriteFormat);
    exec_pg_params(conn(), schema::kRaiseStoreHeaderWriteFormatSql,
                   std::array<detail::PgParam, 1>{detail::PgParam::text(wf3)});

    const mv3::V3Reader v3_reader(w.pg_codec.env(), w.pg_source);
    ASSERT_TRUE(v3_reader.run(kOwner, "run-v3-after-open").has_value());
    ASSERT_TRUE(v3_reader.latest(kOwner, "run-v3-after-open").has_value());
    ASSERT_TRUE(v3_reader.lineage(kOwner, p1.run_lineage->lineage_id()).has_value());
    ASSERT_EQ(v3_reader.child_relations(kOwner, "run-v3-after-open", true).size(), 1u);

    EXPECT_FALSE(detail::PostgresStoreTestAccess::has_v3_bootstrap(older_before_v3));
    EXPECT_FALSE(older_before_v3.load_sync(kOwner, "run-v3-after-open").has_value());
    EXPECT_FALSE(older_before_v3.latest_sync(kOwner, "run-v3-after-open").has_value());
    EXPECT_FALSE(older_before_v3.load_run_publication_head_sync(kOwner, "run-v3-after-open").has_value());
    EXPECT_TRUE(older_before_v3.load_events_sync(kOwner, "run-v3-after-open", 0).empty());
    EXPECT_FALSE(older_before_v3.load_lineage_sync(kOwner, p1.run_lineage->lineage_id()).has_value());
    EXPECT_FALSE(older_before_v3.load_run_lineage_sync(kOwner, "run-v3-after-open").has_value());
    EXPECT_TRUE(older_before_v3.load_child_relations_sync(kOwner, "run-v3-after-open", true).empty());
    EXPECT_NO_THROW(older_before_v3.verify_stored_history_sync(kOwner, "run-v3-after-open"));
}

TEST_F(PostgresV3ReadsDbTest, WriteTransactionMultiStatementReadsSeeOneSnapshotAcrossConcurrentCommit) {
    mv3::ScopedSimulatedClock clock;
    DualPlannerWorld          w(conn(), 1);
    w.write_publication("parent", mv3::first_pub("par-snap", mv3::parent_budget(), 10));

    const auto kid1 = mv3::child_record("kid-1", mv3::leaf_grant(), "par-snap", 1, ProgramChildState::Publishing);
    w.write_relation("ins kid1", "par-snap", true, kid1);
    auto kid1_disp  = kid1;
    kid1_disp.state = ProgramChildState::Dispatched;
    w.write_relation("disp kid1", "par-snap", false, kid1_disp);
    w.write_relation("ins kid2", "par-snap", true,
                     mv3::child_record("kid-2", mv3::leaf_grant(), "par-snap", 1, ProgramChildState::Publishing));

    const auto p1 = mv3::first_pub("run-cmd-snap", mv3::solo_budget(), 10);
    w.write_publication("p1", p1);

    const mv3::V3Reader pr(w.pg_codec.env(), w.pg_source);
    const auto          head_before = pr.child_relation_head(kOwner, "par-snap");
    ASSERT_TRUE(head_before.has_value());
    ASSERT_EQ(head_before->epoch(), 3u);

    PgConnPtr            conn2 = connect_pg(std::getenv("NEOGRAPH_TEST_POSTGRES_URL"));
    PostgresLayoutSource pg_source2(conn2.get());

    detail::PostgresStoreTestAccess::StoreTransaction tx(conn());
    {
        const auto uncommitted_pub = mv3::first_pub("run-uncommitted-in-store-tx", mv3::solo_budget(), 10);
        const auto uncommitted_bytes =
            transition::prepare_transition(w.owner, "", 1, uncommitted_pub, nullptr, nullptr, nullptr, nullptr);
        ASSERT_TRUE(uncommitted_bytes.has_value());
        mv3::MemoryV3Reads                m_reads(w.mem, w.owner);
        const transition::TransitionRequest req{
            w.owner, "", 1, uncommitted_pub, *uncommitted_bytes, nullptr, nullptr, nullptr, nullptr, true};
        transition::TransitionPlan tx_plan;
        ASSERT_EQ(transition::validate_transition(req, nullptr, nullptr, m_reads, tx_plan),
                  transition::TransitionVerdict::Proceed);
        const mv3::PublicationWrite pw{req, tx_plan, std::nullopt, std::nullopt};
        TestPostgresStage           stage(conn());
        const mv3::WritePlan        p_plan = mv3::with_v3_read_scope(w.pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
            return mv3::plan_v3_publication(stage, scoped_layout, w.pg_codec.env(), pw);
        });
        mv3::apply_v3_write_plan(stage, p_plan);
        stage.commit();
    }

    bool                                                interleaved_rel = false;
    std::vector<PostgresLayoutSource::RefReadObservation> observed_rel;
    w.pg_source.set_ref_read_observer([&](const PostgresLayoutSource::RefReadObservation& obs) {
        observed_rel.push_back(obs);
        if (!interleaved_rel && obs.kind == PostgresLayoutSource::RefReadKind::RelationParent) {
            interleaved_rel  = true;
            auto kid1_closed = kid1_disp;
            kid1_closed.state = ProgramChildState::Cancelled;
            kid1_closed.terminal_result =
                record_v3_cases::relation_child_result("kid-1", ProgramTerminalStatus::Cancelled);
            commit_relation_on_connection(w, conn2.get(), pg_source2, "close kid1", "par-snap", false, kid1_closed);
            commit_relation_on_connection(
                w, conn2.get(), pg_source2, "spawn kid3", "par-snap", true,
                mv3::child_record("kid-3", mv3::leaf_grant(), "par-snap", 1, ProgramChildState::Publishing));
        }
    });

    const auto open_rows = pr.child_relations(kOwner, "par-snap", true);
    w.pg_source.clear_ref_read_observer();

    EXPECT_TRUE(interleaved_rel);
    EXPECT_EQ(PQtransactionStatus(conn()), PQTRANS_INTRANS);
    ASSERT_EQ(observed_rel.size(), 1u);
    for (const auto& obs : observed_rel) {
        EXPECT_TRUE(obs.in_transaction);
        EXPECT_EQ(obs.sequence, std::optional<std::uint64_t>{3u});
        EXPECT_EQ(obs.head_id, head_before->id());
    }
    ASSERT_EQ(open_rows.size(), 2u);
    EXPECT_EQ(open_rows[0].child_run_id(), "kid-1");
    EXPECT_EQ(open_rows[0].child().state, ProgramChildState::Dispatched);
    EXPECT_EQ(open_rows[1].child_run_id(), "kid-2");
    EXPECT_EQ(open_rows[1].child().state, ProgramChildState::Publishing);

    std::size_t                                         run_ref_reads = 0;
    bool                                                interleaved_cmd = false;
    std::vector<PostgresLayoutSource::RefReadObservation> observed_cmd;
    w.pg_source.set_ref_read_observer([&](const PostgresLayoutSource::RefReadObservation& obs) {
        observed_cmd.push_back(obs);
        if (obs.kind == PostgresLayoutSource::RefReadKind::Run && ++run_ref_reads == 2 && !interleaved_cmd) {
            interleaved_cmd = true;
            auto p2         = mv3::next_pub(p1, 20);
            p2.commands     = {mv3::command_for("run-cmd-snap", 1)};
            commit_publication_on_connection(w, conn2.get(), pg_source2, "append command in conn2", p2);
        }
    });

    std::vector<ProgramContextPublication> contexts;
    EXPECT_NO_THROW(contexts = pr.context_publications(kOwner, "run-cmd-snap", 0));
    w.pg_source.clear_ref_read_observer();

    EXPECT_TRUE(interleaved_cmd);
    EXPECT_EQ(PQtransactionStatus(conn()), PQTRANS_INTRANS);
    EXPECT_TRUE(contexts.empty());
    ASSERT_GE(observed_cmd.size(), 2u);
    for (const auto& obs : observed_cmd) {
        EXPECT_TRUE(obs.in_transaction);
        EXPECT_EQ(obs.sequence, std::optional<std::uint64_t>{1u});
        EXPECT_EQ(obs.head_id, p1.journal_record.id);
    }

    EXPECT_TRUE(pr.run(kOwner, "run-uncommitted-in-store-tx").has_value());
    EXPECT_FALSE(mv3::V3Reader(w.pg_codec.env(), pg_source2).run(kOwner, "run-uncommitted-in-store-tx").has_value());
    tx.commit();
    EXPECT_TRUE(mv3::V3Reader(w.pg_codec.env(), pg_source2).run(kOwner, "run-uncommitted-in-store-tx").has_value());
}

TEST_F(PostgresV3ReadsDbTest, DirectStreamReplayAndSegmentReadsSeeOneSnapshotAcrossConcurrentCommit) {
    mv3::ScopedSimulatedClock clock;
    DualPlannerWorld          w(conn(), 1);
    const auto                p1 = mv3::first_pub("run-direct-replay", mv3::solo_budget(), 10);
    w.write_publication("p1", p1);

    const auto owner_ord = w.pg_source.find_owner(kOwner);
    ASSERT_TRUE(owner_ord.has_value());
    const auto run_ord = w.pg_source.find_run(*owner_ord, "run-direct-replay");
    ASSERT_TRUE(run_ord.has_value());

    PgConnPtr            conn2 = connect_pg(std::getenv("NEOGRAPH_TEST_POSTGRES_URL"));
    PostgresLayoutSource pg_source2(conn2.get());

    bool                                                interleaved = false;
    std::vector<PostgresLayoutSource::RefReadObservation> observed;
    w.pg_source.set_ref_read_observer([&](const PostgresLayoutSource::RefReadObservation& obs) {
        observed.push_back(obs);
        if (!interleaved && obs.kind == PostgresLayoutSource::RefReadKind::Run) {
            interleaved = true;
            auto p2     = mv3::next_pub(p1, 20);
            p2.commands = {mv3::command_for("run-direct-replay", 1)};
            commit_publication_on_connection(w, conn2.get(), pg_source2, "append command", p2);
        }
    });

    std::vector<mv3::RunSegmentContent> replayed;
    EXPECT_NO_THROW(replayed = mv3::with_v3_read_scope(w.pg_source, [&](mv3::V3ScopedLayout scoped_layout) {
        return mv3::replay_v3_run_stream(scoped_layout, w.pg_codec.env(), *run_ord);
    }));
    w.pg_source.clear_ref_read_observer();

    EXPECT_TRUE(interleaved);
    EXPECT_EQ(PQtransactionStatus(conn()), PQTRANS_IDLE);
    ASSERT_EQ(replayed.size(), 1u);
    EXPECT_EQ(replayed[0].sequence, 1u);
    // The commit arrives at the first ref read; the call makes at least one more, and it still sees the state before it.
    ASSERT_GE(observed.size(), 2u);
    for (const auto& obs : observed) {
        EXPECT_TRUE(obs.in_transaction);
        EXPECT_EQ(obs.sequence, std::optional<std::uint64_t>{1u});
        EXPECT_EQ(obs.head_id, p1.journal_record.id);
    }

    EXPECT_EQ(mv3::V3Reader(w.pg_codec.env(), w.pg_source).javascript_commands(kOwner, "run-direct-replay", 0).size(),
              1u);

    {
        const auto wire_start = detail::wire_counters_of(conn());
        const auto ref        = w.pg_source.run_ref(*run_ord);
        const auto no_obs_counters = detail::wire_counters_of(conn()) - wire_start;
        EXPECT_TRUE(ref.has_value());
        EXPECT_EQ(no_obs_counters.statements, 1u);
        EXPECT_EQ(no_obs_counters.round_trips, 1u);
    }
    {
        std::size_t obs_calls = 0;
        w.pg_source.set_ref_read_observer([&](const PostgresLayoutSource::RefReadObservation&) { ++obs_calls; });
        const auto wire_start = detail::wire_counters_of(conn());
        const auto ref        = w.pg_source.run_ref(*run_ord);
        const auto obs_counters = detail::wire_counters_of(conn()) - wire_start;
        w.pg_source.clear_ref_read_observer();
        EXPECT_TRUE(ref.has_value());
        EXPECT_EQ(obs_calls, 1u);
        EXPECT_EQ(obs_counters.statements, 1u);
        EXPECT_EQ(obs_counters.round_trips, 1u);
    }
}

}  // namespace
}  // namespace neograph::program::detail::postgres_v3

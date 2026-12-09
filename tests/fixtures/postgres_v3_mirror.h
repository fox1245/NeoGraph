#pragma once

// The fixture of the PostgreSQL v3 tests: every transaction a script's pair of in-memory stores commits is planned again
// against the PostgreSQL layout and written by the PostgreSQL writer, and planned against an SQLite layout and written by
// the SQLite writer; the two databases are compared after every write through what each ordinal stands for.

#include "fixtures/memory_store_shadow.h"
#include "fixtures/memory_v3_reads_fixtures.h"

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "postgres_pipeline.h"
#include "postgres_v3_error.h"
#include "postgres_v3_source.h"
#include "postgres_v3_writer.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_writer.h"

#include <gtest/gtest.h>
#include <libpq-fe.h>
#include <postgres_v3_schema_generated.h>
#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#ifndef _WIN32
#include <sys/socket.h>
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif

namespace neograph::program::detail::postgres_v3 {
namespace {

namespace mv3 = neograph::program::detail::memory_v3;
namespace rv3 = neograph::program::detail::record_v3;
namespace sv3 = neograph::program::detail::sqlite_v3;

// ---------------------------------------------------------------------------------------------------------------------
// Connections.
// ---------------------------------------------------------------------------------------------------------------------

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

detail::PipelineResult exec_pg_params(PGconn* conn, std::string_view sql, std::span<const detail::PgParam> params) {
    auto res = detail::exec_params_formatted(conn, sql, params);
    if (!res) throw std::runtime_error(PQerrorMessage(conn));
    const auto status = PQresultStatus(res.get());
    if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
        throw std::runtime_error(PQresultErrorMessage(res.get()));
    }
    return res;
}

void require_test_database(PGconn* conn) {
    const auto        db_res = exec_pg(conn, "SELECT current_database()");
    const std::string db_name(PQgetvalue(db_res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(db_res.get(), 0, 0)));
    if (db_name != "neograph_test") {
        throw std::runtime_error("PostgreSQL v3 writer tests require neograph_test; got " + db_name);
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

std::string pg_table(std::string_view logical) { return std::string(schema::kTablePrefix) + std::string(logical); }

// An owner and a run inserted and rolled back: the identity sequences move on, so the PostgreSQL ordinals of the
// script's subjects differ from the SQLite ones, which count from 1.
void create_identity_gap(PGconn* conn) {
    exec_pg(conn, schema::kBeginSql);
    const std::string scope("identity-gap-owner");
    const auto        own = exec_pg_params(conn, schema::kInsertOwnerSql, std::array{detail::PgParam::text(scope)});
    const std::string own_s(PQgetvalue(own.get(), 0, 0), static_cast<std::size_t>(PQgetlength(own.get(), 0, 0)));
    const std::string run_id("identity-gap-run");
    (void)exec_pg_params(conn, schema::kInsertRunSql,
                         std::array{detail::PgParam::text(own_s), detail::PgParam::text(run_id), detail::PgParam::null()});
    exec_pg(conn, schema::kRollbackSql);
}

// ---------------------------------------------------------------------------------------------------------------------
// The rows of a v3 layout in a SQL database, as text, with every ordinal replaced by what it stands for.
// ---------------------------------------------------------------------------------------------------------------------

using Row   = std::vector<std::optional<std::string>>;
using Query = std::function<std::vector<Row>(const std::string&)>;

struct Dialect {
    Query                                        query;
    std::function<std::string(std::string_view)> table;  // the SQL name of a logical table
    std::function<std::string(std::string_view)> hex;    // a column's bytes as lower-case hex text, NULL as NULL
};

std::string from_hex(std::string_view hex) {
    const auto nibble = [](char c) -> unsigned {
        if (c >= '0' && c <= '9') return static_cast<unsigned>(c - '0');
        if (c >= 'a' && c <= 'f') return static_cast<unsigned>(c - 'a' + 10);
        throw std::invalid_argument("hex text holds a character that is not a lower-case hex digit");
    };
    if (hex.size() % 2 != 0) throw std::invalid_argument("hex text of odd length");
    std::string out;
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        out.push_back(static_cast<char>((nibble(hex[i]) << 4U) | nibble(hex[i + 1])));
    }
    return out;
}

std::string text_or_dash(const std::optional<std::string>& value) { return value ? *value : std::string("-"); }

std::string logical_layout(const Dialect& d) {
    std::map<std::string, std::string> owner_of;    // owner ordinal -> scope
    std::map<std::string, std::string> run_of;      // run ordinal -> scope/run id
    std::map<std::string, std::string> lineage_of;  // lineage ordinal -> scope/lineage id
    const auto name = [](const std::map<std::string, std::string>& names, const std::optional<std::string>& ordinal) {
        if (!ordinal) return std::string("-");
        const auto found = names.find(*ordinal);
        return found == names.end() ? "?" + *ordinal : found->second;
    };
    std::set<std::string> lines;
    for (const Row& r : d.query("SELECT ordinal, owner_scope FROM " + d.table("owner"))) {
        owner_of[*r[0]] = *r[1];
        lines.insert("owner " + *r[1]);
    }
    for (const Row& r : d.query("SELECT ordinal, owner_ordinal, lineage_id FROM " + d.table("lineage"))) {
        lineage_of[*r[0]] = name(owner_of, r[1]) + "/" + *r[2];
        lines.insert("lineage " + lineage_of[*r[0]]);
    }
    const auto runs = d.query("SELECT ordinal, owner_ordinal, run_id, lineage_ordinal FROM " + d.table("run"));
    for (const Row& r : runs) run_of[*r[0]] = name(owner_of, r[1]) + "/" + *r[2];
    for (const Row& r : runs) lines.insert("run " + run_of[*r[0]] + " lineage=" + name(lineage_of, r[3]));

    for (const Row& r : d.query("SELECT run_ordinal, sequence, fence, head_id, lease_id, lease_segment_sequence, "
                                "latest_command_sequence, from_v2 FROM " + d.table("run_ref"))) {
        lines.insert("run_ref " + name(run_of, r[0]) + " " + *r[1] + " " + *r[2] + " " + *r[3] + " " + text_or_dash(r[4]) +
                     " " + text_or_dash(r[5]) + " " + text_or_dash(r[6]) + " " + *r[7]);
    }
    for (const Row& r : d.query("SELECT lineage_ordinal, sequence, head_id, from_v2 FROM " + d.table("lineage_ref"))) {
        lines.insert("lineage_ref " + name(lineage_of, r[0]) + " " + *r[1] + " " + *r[2] + " " + *r[3]);
    }
    for (const Row& r : d.query("SELECT parent_run_ordinal, sequence, head_id, from_v2 FROM " + d.table("relation_ref"))) {
        lines.insert("relation_ref " + name(run_of, r[0]) + " " + *r[1] + " " + *r[2] + " " + *r[3]);
    }

    const auto peers_text = [&](const std::optional<std::string>& hex) {
        if (!hex) return std::string("-");
        std::string out;
        for (const rv3::TransactionPeer& peer : rv3::decode_transaction_peers(from_hex(*hex))) {
            const std::string ordinal = std::to_string(peer.subject);
            out += std::string(rv3::find_stream_kind(peer.kind)->name) + ":" +
                   (peer.kind == rv3::StreamKind::Lineage ? name(lineage_of, ordinal) : name(run_of, ordinal)) + ":" +
                   std::to_string(peer.sequence) + ",";
        }
        return out;
    };
    for (const Row& r : d.query("SELECT run_ordinal, sequence, " + d.hex("header") + ", " + d.hex("body") + ", " +
                                d.hex("peers") + " FROM " + d.table("run_segment"))) {
        lines.insert("segment Run " + name(run_of, r[0]) + " " + *r[1] + " " + *r[2] + " " + *r[3] + " " +
                     peers_text(r[4]));
    }
    for (const Row& r : d.query("SELECT lineage_ordinal, sequence, " + d.hex("header") + ", " + d.hex("body") + ", " +
                                d.hex("peers") + ", generation_ordinal FROM " + d.table("lineage_segment"))) {
        lines.insert("segment Lineage " + name(lineage_of, r[0]) + " " + *r[1] + " " + *r[2] + " " + *r[3] + " " +
                     peers_text(r[4]) + " generation=" + text_or_dash(r[5]));
    }
    for (const Row& r : d.query("SELECT parent_run_ordinal, sequence, " + d.hex("header") + ", " + d.hex("body") + ", " +
                                d.hex("peers") + ", child_run_ordinal FROM " + d.table("relation_segment"))) {
        lines.insert("segment Relation " + name(run_of, r[0]) + " " + *r[1] + " " + *r[2] + " " + *r[3] + " " +
                     peers_text(r[4]) + " child=" + name(run_of, r[5]));
    }
    for (const std::string_view index : {"effect_id_index", "capsule_index", "synthesis_head_index"}) {
        for (const Row& r : d.query("SELECT owner_ordinal, run_ordinal, " + d.hex("digest") + ", sequence FROM " +
                                    d.table(index))) {
            lines.insert(std::string(index) + " " + name(owner_of, r[0]) + " " + name(run_of, r[1]) + " " + *r[2] + " " +
                         *r[3]);
        }
    }
    for (const Row& r : d.query("SELECT owner_ordinal, lineage_ordinal, generation_ordinal, lineage_segment_sequence, "
                                "run_ordinal, run_segment_sequence FROM " + d.table("generation_index"))) {
        lines.insert("generation_index " + name(owner_of, r[0]) + " " + name(lineage_of, r[1]) + " " + *r[2] + " " +
                     *r[3] + " " + name(run_of, r[4]) + " " + *r[5]);
    }
    for (const Row& r : d.query("SELECT owner_ordinal, parent_run_ordinal, child_run_ordinal, sequence FROM " +
                                d.table("child_index"))) {
        lines.insert("child_index " + name(owner_of, r[0]) + " " + name(run_of, r[1]) + " " + name(run_of, r[2]) + " " +
                     *r[3]);
    }
    for (const Row& r : d.query("SELECT owner_ordinal, " + d.hex("digest") + ", codec, raw_bytes_len, max_rel_depth, " +
                                d.hex("body") + " FROM " + d.table("shared_blob"))) {
        lines.insert("shared_blob " + name(owner_of, r[0]) + " " + *r[1] + " codec=" + *r[2] + " len=" + *r[3] +
                     " depth=" + *r[4] + " body=" + *r[5]);
    }
    for (const Row& r : d.query("SELECT owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, " +
                                d.hex("blob_digest") + " FROM " + d.table("segment_blob_edge"))) {
        const auto*       kind_info = rv3::find_stream_kind_code(static_cast<std::uint32_t>(std::stoull(*r[1])));
        const std::string kind_name = kind_info ? std::string(kind_info->name) : ("kind:" + *r[1]);
        const std::string subj_name =
            (kind_info && kind_info->kind == rv3::StreamKind::Lineage) ? name(lineage_of, r[2]) : name(run_of, r[2]);
        lines.insert("segment_blob_edge " + name(owner_of, r[0]) + " " + kind_name + " " + subj_name + " " + *r[3] +
                     " " + *r[4]);
    }
    std::string out;
    for (const std::string& line : lines) out += line + "\n";
    return out;
}

Dialect postgres_dialect(PGconn* conn) {
    return Dialect{
        [conn](const std::string& sql) {
            const auto       res = exec_pg(conn, sql);
            std::vector<Row> rows;
            for (int r = 0; r < PQntuples(res.get()); ++r) {
                Row row;
                for (int c = 0; c < PQnfields(res.get()); ++c) {
                    if (PQgetisnull(res.get(), r, c)) {
                        row.emplace_back(std::nullopt);
                    } else {
                        row.emplace_back(std::string(PQgetvalue(res.get(), r, c),
                                                     static_cast<std::size_t>(PQgetlength(res.get(), r, c))));
                    }
                }
                rows.push_back(std::move(row));
            }
            return rows;
        },
        [](std::string_view logical) { return pg_table(logical); },
        [](std::string_view column) { return "encode(" + std::string(column) + ", 'hex')"; },
    };
}

Dialect sqlite_dialect(sqlite3* db) {
    return Dialect{
        [db](const std::string& sql) {
            sqlite3_stmt* stmt = nullptr;
            if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
                throw std::runtime_error(sqlite3_errmsg(db));
            }
            std::vector<Row> rows;
            int              rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                Row row;
                for (int c = 0; c < sqlite3_column_count(stmt); ++c) {
                    if (sqlite3_column_type(stmt, c) == SQLITE_NULL) {
                        row.emplace_back(std::nullopt);
                    } else {
                        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt, c));
                        row.emplace_back(std::string(text, static_cast<std::size_t>(sqlite3_column_bytes(stmt, c))));
                    }
                }
                rows.push_back(std::move(row));
            }
            sqlite3_finalize(stmt);
            if (rc != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(db));
            return rows;
        },
        [](std::string_view logical) { return "main." + std::string(logical); },
        [](std::string_view column) {
            const std::string c(column);
            return "CASE WHEN " + c + " IS NULL THEN NULL ELSE lower(hex(" + c + ")) END";
        },
    };
}

// What the kept table holds, as text: an entry that was replaced or advanced reads differently.
std::string kept_text(const std::vector<mv3::KeptStream>& entries) {
    std::ostringstream out;
    for (const mv3::KeptStream& e : entries) {
        out << static_cast<int>(e.stream.kind) << ":" << e.stream.subject << "@" << e.head_sequence << "/" << e.head_id
            << "/" << e.profile_id << "/" << e.index_in_frame << "/" << e.frame_digests.size() << "/"
            << static_cast<const void*>(e.frame.get()) << ";";
    }
    return out.str();
}

// The statements the writer sends for `plan`, computed from its shape: one per distinct set-once lineage ordinal, per
// segment, per index row, one batched statement when segment edges are present, per moved ref and per read ref the
// plan does not move, and the COMMIT.
std::uint64_t expected_write_statements(const mv3::WritePlan& plan, bool raise_write_format) {
    const std::set<std::pair<std::uint64_t, std::uint64_t>> lineage_sets(plan.run_lineages.begin(),
                                                                         plan.run_lineages.end());
    std::set<std::pair<rv3::StreamKind, std::uint64_t>> moved;
    for (const auto& m : plan.run_moves) moved.emplace(rv3::StreamKind::Run, m.run);
    for (const auto& m : plan.relation_moves) moved.emplace(rv3::StreamKind::Relation, m.subject.ordinal);
    for (const auto& m : plan.lineage_moves) moved.emplace(rv3::StreamKind::Lineage, m.lineage);
    const auto unmoved_reads = static_cast<std::uint64_t>(std::count_if(
        plan.read_refs.begin(), plan.read_refs.end(),
        [&](const mv3::PlannedReadRef& read) { return moved.count({read.kind, read.subject}) == 0; }));
    return lineage_sets.size() + plan.segments.size() + plan.effect_rows.size() + plan.capsule_rows.size() +
           plan.synthesis_rows.size() + plan.generation_rows.size() + plan.child_rows.size() +
           (plan.shared_blobs.empty() ? 0U : 1U) + (plan.segment_blob_edges.empty() ? 0U : 1U) +
           (plan.edges.empty() ? 0U : 1U) + plan.run_moves.size() + plan.relation_moves.size() +
           plan.lineage_moves.size() + unmoved_reads + (raise_write_format ? 1U : 0U) + 1U;
}

std::string plan_shape(const mv3::WritePlan& plan) {
    std::ostringstream out;
    out << "segments=" << plan.segments.size()
        << " index_rows=" << (plan.effect_rows.size() + plan.capsule_rows.size() + plan.synthesis_rows.size() +
                              plan.generation_rows.size() + plan.child_rows.size())
        << " edges=" << plan.edges.size()
        << " lineage_sets=" << plan.run_lineages.size()
        << " moves=" << (plan.run_moves.size() + plan.relation_moves.size() + plan.lineage_moves.size())
        << " read_refs=" << plan.read_refs.size();
    return out.str();
}

// ---------------------------------------------------------------------------------------------------------------------
// The SQLite twin: the same transaction planned against an SQLite layout and written by the SQLite writer.
// ---------------------------------------------------------------------------------------------------------------------

struct SqliteTwin {
    sqlite3*                            db = nullptr;
    std::unique_ptr<sv3::SqliteV3Codec> codec;

    explicit SqliteTwin(const rv3::Configuration& configuration) {
        if (sqlite3_open_v2(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
            throw std::runtime_error("sqlite3_open_v2 failed");
        }
        exec(sv3::schema::kEnableForeignKeysSql);
        for (const auto stmt : sv3::schema::kCreateTableStatements) exec(stmt);
        for (const auto stmt : sv3::schema::kCreateIndexStatements) exec(stmt);
        codec = std::make_unique<sv3::SqliteV3Codec>(db, configuration);
    }
    ~SqliteTwin() {
        codec.reset();
        if (db) sqlite3_close(db);
    }
    SqliteTwin(const SqliteTwin&)            = delete;
    SqliteTwin& operator=(const SqliteTwin&) = delete;

    void exec(std::string_view sql) const {
        char*             err = nullptr;
        const std::string copy(sql);
        if (sqlite3_exec(db, copy.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
            const std::string msg = err ? err : "sqlite3_exec failed";
            sqlite3_free(err);
            throw std::runtime_error(msg);
        }
    }

    template <class MakePlan>
    void write(MakePlan&& make_plan) {
        const sv3::SqliteLayoutSource layout(db);
        sv3::SqliteStage              stage(db);
        const mv3::WritePlan          plan = mv3::with_v3_read_scope(
            layout, [&](mv3::V3ScopedLayout scoped) { return make_plan(stage, scoped, codec->write_env()); });
        mv3::apply_v3_write_plan(stage, plan);
        const auto result = sv3::commit_sqlite_stage(db, stage);
        ASSERT_TRUE(result.ok()) << "the SQLite writer refused: " << result.verdict.detail;
    }
};

// ---------------------------------------------------------------------------------------------------------------------
// The mirror: every v3 transaction a pair commits, written to PostgreSQL and to SQLite, then the two compared.
// ---------------------------------------------------------------------------------------------------------------------

enum class AttemptOutcome : std::uint8_t { Refused, Throws, RefusedOrThrows, OutcomeUnknown };

// A write made before the one that goes through. It must not commit, and it must leave the tables and the kept frames
// as they were (a lost COMMIT answer may commit the whole write: then nothing else is written).
struct Attempt {
    std::string                      label;
    PostgresWriteOptions             options;
    std::function<void()>            before_plan;    // runs before the stage is made
    std::function<void()>            before_commit;  // runs after planning, before the writer
    std::function<void()>            after;          // undoes what before_plan and before_commit did
    AttemptOutcome                   expect = AttemptOutcome::Refused;
    std::optional<mv3::VerdictKind>  verdict;        // the refusal expected, for Refused
    std::function<void(const mv3::ScopeStats& before, const mv3::ScopeStats& after)> check_stats;
};

struct WriteRecord {
    std::string        label;
    mv3::WritePlan     plan;
    detail::PgWireCounters spent;
};

class PgMirror {
public:
    PgMirror(PGconn* conn, std::optional<mv3::KeptScopeOptions> scopes) : conn_(conn), scopes_(scopes) {
        saved_ = mv3::both_hooks();
        auto& hooks             = mv3::both_hooks();
        hooks.on_v3_publication = [this](mv3::Both& b, const mv3::PublicationWrite& write) {
            ensure_world(b);
            const ProgramTransitionPublication& pub = write.request.publication;
            written.runs.insert(pub.run_record.run_id());
            for (const auto* lineage : {&pub.run_lineage, &pub.fork_source_lineage, &pub.recorded_replay_source_lineage}) {
                if (!*lineage) continue;
                written.lineages.insert((*lineage)->lineage_id());
                written.lineage_heads[(*lineage)->lineage_id()].insert((*lineage)->id());
            }
            mirror(b, "publication " + write.request.publication.run_record.run_id(),
                   [&](mv3::V3OrdinalStage& stage, mv3::V3ScopedLayout layout, const mv3::V3CodecEnv& env) {
                       return mv3::plan_v3_publication(stage, layout, env, write);
                   });
        };
        hooks.on_v3_takeover = [this](mv3::Both& b, const mv3::TakeoverWrite& write) {
            ensure_world(b);
            written.runs.insert(write.takeover.run_record.run_id());
            if (write.takeover.run_lineage) {
                written.lineage_heads[write.takeover.run_lineage->lineage_id()].insert(write.takeover.run_lineage->id());
            }
            mirror(b, "takeover " + write.takeover.run_record.run_id(),
                   [&](mv3::V3OrdinalStage& stage, mv3::V3ScopedLayout layout, const mv3::V3CodecEnv& env) {
                       return mv3::plan_v3_takeover(stage, layout, env, write);
                   });
        };
        hooks.on_pair_end = [this](const mv3::Both& b) {
            if (&b == active_) active_ = nullptr;
        };
        hooks.on_v3_relation = [this](mv3::Both& b, const mv3::RelationWrite& write) {
            ensure_world(b);
            written.runs.insert(write.row.parent_run_id());
            written.runs.insert(write.row.child_run_id());
            mirror(b, "relation " + write.row.child_run_id(),
                   [&](mv3::V3OrdinalStage& stage, mv3::V3ScopedLayout layout, const mv3::V3CodecEnv& env) {
                       return mv3::plan_v3_relation(stage, layout, env, write);
                   });
        };
    }
    ~PgMirror() { mv3::both_hooks() = std::move(saved_); }
    PgMirror(const PgMirror&)            = delete;
    PgMirror& operator=(const PgMirror&) = delete;

    /// Attempts made before the next mirrored write.
    std::vector<Attempt> attempts;
    std::vector<WriteRecord> records;
    /// The options of the write that goes through.
    PostgresWriteOptions write_options;
    /// For each lost COMMIT answer: whether the write turned out committed.
    std::vector<bool> lost_commits_committed;
    /// Called after every mirrored write, once both databases hold it.
    std::function<void(mv3::Both&, const std::string&)> after_write;
    /// What the writes of the current pair named: read back by tests that compare reads.
    struct Written {
        std::set<std::string>                        runs;
        std::set<std::string>                        lineages;
        std::map<std::string, std::set<std::string>> lineage_heads;
    } written;
    /// The pairs mirrored so far: each starts a database of its own.
    [[nodiscard]] std::uint64_t pairs() const noexcept { return pairs_; }

    /// The writes planned from a kept frame, over every pair so far.
    [[nodiscard]] std::uint64_t kept_uses() const { return kept_uses_ + (codec_ ? codec_->scope_stats().kept : 0U); }

    [[nodiscard]] PostgresV3Codec& codec() const { return *codec_; }
    [[nodiscard]] PGconn*          conn() const noexcept { return conn_; }
    [[nodiscard]] std::uint64_t    mirrored() const noexcept { return mirrored_; }
    [[nodiscard]] std::string      pg_dump() const { return logical_layout(postgres_dialect(conn_)); }
    [[nodiscard]] std::string      sqlite_dump() const { return logical_layout(sqlite_dialect(sqlite_->db)); }

private:
    void ensure_world(const mv3::Both& b) {
        if (&b == active_) return;
        active_ = &b;
        if (codec_) kept_uses_ += codec_->scope_stats().kept;
        ++pairs_;
        written = Written{};
        codec_.reset();
        layout_.reset();
        // A database of its own for each pair: its profile table holds the pair's write profile alone, as the SQLite
        // twin's does, so the profile ids in the segment headers agree.
        reset_all_program_tables(conn_);
        const auto k             = *b.v3.codec().write_profile().restart_frame_k;
        const auto configuration = mv3::config_with_k(k);
        codec_  = scopes_ ? std::make_unique<PostgresV3Codec>(conn_, configuration, *scopes_, true)
                          : std::make_unique<PostgresV3Codec>(conn_, configuration);
        create_identity_gap(conn_);
        layout_ = std::make_unique<PostgresLayoutSource>(conn_, codec_->layout_serial(), true);
        sqlite_ = std::make_unique<SqliteTwin>(configuration);
    }

    template <class MakePlan>
    mv3::WritePlan plan_on_postgres(PostgresStage& stage, MakePlan& make_plan) {
        return mv3::with_v3_read_scope(
            *layout_, [&](mv3::V3ScopedLayout scoped) { return make_plan(stage, scoped, codec_->write_env()); });
    }

    template <class MakePlan>
    void mirror(mv3::Both& b, const std::string& label, MakePlan&& make_plan) {
        SCOPED_TRACE("mirrored write: " + label);
        ensure_world(b);
        bool written = false;
        for (Attempt& attempt : std::exchange(attempts, {})) {
            SCOPED_TRACE("attempt: " + attempt.label);
            const std::string tables_before = pg_dump();
            const std::string kept_before   = kept_text(codec_->kept_streams());
            const auto        stats_before  = codec_->scope_stats();
            bool              threw         = false;
            bool              unknown       = false;
            std::optional<PostgresCommitResult> result;
            const int backend = PQbackendPID(conn_);
            if (attempt.before_plan) attempt.before_plan();
            try {
                PostgresStage        stage(conn_, *codec_);
                const mv3::WritePlan plan = plan_on_postgres(stage, make_plan);
                if (attempt.before_commit) attempt.before_commit();
                result = apply_postgres_write_plan(stage, plan, attempt.options);
            } catch (const PostgresV3Error& error) {
                threw   = true;
                unknown = error.reason() == PostgresV3ErrorReason::CommitOutcomeUnknown;
            } catch (const std::exception&) {
                threw = true;
            }
            const auto stats_after = codec_->scope_stats();
            if (attempt.after) attempt.after();
            switch (attempt.expect) {
                case AttemptOutcome::Refused:
                    EXPECT_FALSE(threw) << "the attempt threw instead of being refused";
                    ASSERT_TRUE(result.has_value());
                    EXPECT_FALSE(result->ok()) << "the attempt was not refused";
                    if (attempt.verdict) EXPECT_EQ(result->verdict.kind, *attempt.verdict) << result->verdict.detail;
                    break;
                case AttemptOutcome::Throws:
                    EXPECT_TRUE(threw) << "the attempt did not throw";
                    EXPECT_FALSE(unknown);
                    break;
                case AttemptOutcome::RefusedOrThrows:
                    EXPECT_FALSE(unknown);
                    EXPECT_TRUE(threw || (result.has_value() && !result->ok())) << "the attempt committed";
                    break;
                case AttemptOutcome::OutcomeUnknown:
                    EXPECT_TRUE(unknown) << "a lost COMMIT answer is not reported as an unknown outcome";
                    break;
            }
            EXPECT_EQ(PQstatus(conn_), CONNECTION_OK);
            EXPECT_EQ(PQtransactionStatus(conn_), PQTRANS_IDLE) << "the attempt left a transaction open";
            EXPECT_EQ(kept_text(codec_->kept_streams()), kept_before) << "an attempt that did not commit changed the kept frames";
            if (attempt.check_stats) attempt.check_stats(stats_before, stats_after);
            // The session that lost the answer may still be at work on the server: its end decides the outcome.
            if (attempt.expect == AttemptOutcome::OutcomeUnknown) wait_for_backend_end(backend);
            const std::string tables_after = pg_dump();
            if (attempt.expect == AttemptOutcome::OutcomeUnknown) lost_commits_committed.push_back(tables_after != tables_before);
            if (attempt.expect == AttemptOutcome::OutcomeUnknown && tables_after != tables_before) {
                written = true;  // the COMMIT went through: the write is in the tables whole, as the SQLite twin will show
            } else {
                EXPECT_EQ(tables_after, tables_before) << "an attempt that did not commit left rows behind";
            }
        }
        if (!written) {
            PostgresStage        stage(conn_, *codec_);
            const mv3::WritePlan plan   = plan_on_postgres(stage, make_plan);
            const auto           before = detail::wire_counters_of(conn_);
            const auto           result = apply_postgres_write_plan(stage, plan, write_options);
            const auto           spent  = detail::wire_counters_of(conn_) - before;
            ASSERT_TRUE(result.ok()) << "the PostgreSQL writer refused: " << result.verdict.detail;
            EXPECT_TRUE(stage.committed());
            const bool pipelined = write_options.use_pipeline && detail::pipeline_mode_supported();
            EXPECT_EQ(spent.statements, expected_write_statements(plan, write_options.raise_store_write_format))
                << plan_shape(plan);
            EXPECT_EQ(spent.pipeline_syncs, pipelined ? 1U : 0U);
            EXPECT_EQ(spent.round_trips, pipelined ? 1U : spent.statements);
            records.push_back(WriteRecord{label, plan, spent});
        }
        sqlite_->write(make_plan);
        EXPECT_EQ(pg_dump(), sqlite_dump()) << "after " << label;
        ++mirrored_;
        if (after_write) after_write(b, label);
    }

    // Ends the server session `pid` (one that lost its connection) and waits until the server no longer lists it.
    void wait_for_backend_end(int pid) const {
        const std::string pid_text = std::to_string(pid);
        const std::array  params{detail::PgParam::text(pid_text)};
        (void)exec_pg_params(conn_, "SELECT pg_terminate_backend($1::int4)", params);
        for (;;) {
            const auto res = exec_pg_params(conn_, "SELECT 1 FROM pg_stat_activity WHERE pid = $1::int4", params);
            if (PQntuples(res.get()) == 0) return;
        }
    }

    PGconn*                               conn_;
    std::optional<mv3::KeptScopeOptions>  scopes_;
    mv3::BothHooks                        saved_;
    const mv3::Both*                      active_ = nullptr;
    std::unique_ptr<PostgresV3Codec>      codec_;
    std::unique_ptr<PostgresLayoutSource> layout_;
    std::unique_ptr<SqliteTwin>           sqlite_;
    std::uint64_t                         mirrored_  = 0;
    std::uint64_t                         kept_uses_ = 0;
    std::uint64_t                         pairs_     = 0;
};

class PostgresV3WriterDbTest : public ::testing::Test {
protected:
    void SetUp() override {
        const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
        if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL is not set";
        url_  = url;
        conn_ = connect_pg(url);
        reset_all_program_tables(conn_.get());
    }
    void TearDown() override {
        if (conn_ && PQstatus(conn_.get()) == CONNECTION_OK) reset_all_program_tables(conn_.get());
    }
    [[nodiscard]] PGconn* conn() const noexcept { return conn_.get(); }

    std::string url_;
    PgConnPtr   conn_;
};

// A publication that starts a parent run with a lineage, an increment of it, the spawn of a child, and the child's end.
struct ParentAndChild {
    ProgramTransitionPublication parent;
    ProgramTransitionPublication increment;
    ProgramTransitionPublication child;
    ProgramTransitionPublication child_end;
};

ParentAndChild parent_and_child() {
    auto parent = mv3::first_pub("parent", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(parent);
    auto increment = mv3::next_pub(parent, 15);
    mv3::attach_same_generation_lineage(increment, *parent.run_lineage);
    auto       child          = mv3::first_pub("child-1", mv3::child_grant(), 20, "parent", 1);
    const auto row            = mv3::child_record("child-1", mv3::child_grant(), "parent", 1, ProgramChildState::Dispatched);
    child.child_relations     = ProgramChildRelationPart{};
    child.child_relations->spawn = ProgramChildRelationSpawn{"parent", 1, row};
    auto child_end            = mv3::terminal_pub(child, 40);
    auto completed            = row;
    completed.state           = ProgramChildState::Completed;
    completed.terminal_result = child_end.run_record.terminal_result();
    child_end.child_relations = ProgramChildRelationPart{};
    child_end.child_relations->completion = ProgramChildRelationCompletion{"parent", 1, std::nullopt, completed};
    return ParentAndChild{std::move(parent), std::move(increment), std::move(child), std::move(child_end)};
}

// A statement of another connection that changes one row of a v3 table, for the races and the restores below.
void exec_other(PGconn* other, const std::string& sql) { (void)exec_pg(other, sql); }

}  // namespace
}  // namespace neograph::program::detail::postgres_v3

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

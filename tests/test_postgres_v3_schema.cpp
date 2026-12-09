#include <neograph/json.h>
#include <neograph/program/postgres_transition_store.h>
#include <neograph/program/transition_store.h>

#include "fixtures/program_store_backends.h"
#include "memory_v3_codec.h"
#include "postgres_pipeline.h"
#include "postgres_v3_error.h"
#include "postgres_v3_open_internal.h"
#include "postgres_v3_source.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "transition_validator.h"

#include <gtest/gtest.h>
#include <libpq-fe.h>
#include <postgres_v3_schema_generated.h>
#include <postgres_v3_schema_test_generated.h>

#include <algorithm>
#include <array>
#include <barrier>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace neograph::program::detail::postgres_v3 {
namespace {

namespace fs  = std::filesystem;
namespace mv3 = neograph::program::detail::memory_v3;
namespace rv3 = neograph::program::detail::record_v3;

constexpr std::string_view kOwner = "owner-pg-v3-schema";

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

std::string read_file_text(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("Failed to open file: " + path.string());
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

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

PgResultPtr exec_pg_params(PGconn* conn, std::string_view sql, const std::vector<std::string>& params) {
    std::vector<const char*> ptrs;
    ptrs.reserve(params.size());
    for (const auto& p : params) ptrs.push_back(p.c_str());
    const std::string copy(sql);
    PgResultPtr       res(PQexecParams(conn, copy.c_str(), static_cast<int>(ptrs.size()), nullptr,
                                       ptrs.empty() ? nullptr : ptrs.data(), nullptr, nullptr, 0));
    if (!res) throw std::runtime_error(PQerrorMessage(conn));
    const auto status = PQresultStatus(res.get());
    if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
        throw std::runtime_error(PQresultErrorMessage(res.get()));
    }
    return res;
}

int current_process_id() {
#ifdef _WIN32
    return ::_getpid();
#else
    return ::getpid();
#endif
}

std::string pg_scalar_text(PGconn* conn, std::string_view sql) {
    const auto res = exec_pg(conn, sql);
    if (PQntuples(res.get()) != 1 || PQnfields(res.get()) != 1) {
        throw std::runtime_error("PostgreSQL scalar query did not return one value");
    }
    return std::string(PQgetvalue(res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(res.get(), 0, 0)));
}

/// True when the connecting user may create and drop roles: a superuser, or a user with CREATEROLE.
bool connecting_user_may_manage_roles(PGconn* conn) {
    return pg_scalar_text(conn,
                          "SELECT (rolcreaterole OR rolsuper)::text FROM pg_catalog.pg_roles "
                          "WHERE rolname = current_user") == "true";
}

/// A role or schema name that belongs to this process, this database and this connecting user. Role names are global
/// to a server, so test slots that share a server with their own users must never share a name, and a role that only
/// its creator may drop must never be named by another user's run. The name is the stem, the process id and a digest
/// of the database name and user; it holds only lower-case letters, digits and underscores and is checked against the
/// server's identifier limit.
std::string process_unique_identifier(PGconn* conn, std::string_view stem) {
    const std::string database = pg_scalar_text(conn, "SELECT current_database()::text");
    const std::string user     = pg_scalar_text(conn, "SELECT current_user::text");
    const std::size_t digest   = std::hash<std::string>{}(database + std::string(1, '\0') + user);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string          hex;
    for (std::size_t shift = 0; shift < sizeof(digest) * 8; shift += 4) {
        hex.push_back(kHex[(digest >> shift) & 0xFU]);
    }
    std::string name(stem);
    name += "_" + std::to_string(current_process_id()) + "_" + hex;
    const auto limit = static_cast<std::size_t>(std::stoul(pg_scalar_text(conn, "SHOW max_identifier_length")));
    if (name.size() > limit) {
        throw std::runtime_error("test identifier exceeds the server's identifier limit: " + name);
    }
    return name;
}

/// The identifier quoted by libpq for use in SQL text.
std::string quoted_identifier(PGconn* conn, std::string_view name) {
    const std::string copy(name);
    char*             escaped = PQescapeIdentifier(conn, copy.c_str(), copy.size());
    if (!escaped) throw std::runtime_error(PQerrorMessage(conn));
    std::string out(escaped);
    PQfreemem(escaped);
    return out;
}

void require_test_database(PGconn* conn) {
    const auto db_res = exec_pg(conn, "SELECT current_database()");
    ASSERT_EQ(PQntuples(db_res.get()), 1);
    const std::string db_name(PQgetvalue(db_res.get(), 0, 0),
                              static_cast<std::size_t>(PQgetlength(db_res.get(), 0, 0)));
    if (db_name != "neograph_test") {
        throw std::runtime_error("PostgreSQL v3 schema tests require neograph_test; got " + db_name);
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

bool pg_table_exists(PGconn* conn, std::string_view table_name) {
    const auto res = exec_pg_params(conn, schema::kSelectTableExistsSql, {std::string(table_name)});
    if (PQntuples(res.get()) != 1) throw std::runtime_error("Unexpected kSelectTableExistsSql row count");
    return std::string_view(PQgetvalue(res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(res.get(), 0, 0))) ==
           "t";
}

std::vector<std::string> list_existing_program_tables(PGconn* conn) {
    const auto res = exec_pg(
        conn,
        "SELECT c.relname FROM pg_catalog.pg_class c "
        "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = current_schema() AND c.relkind = 'r' "
        "AND c.relname LIKE 'neograph_program_%' "
        "ORDER BY c.relname ASC");
    std::vector<std::string> names;
    for (int i = 0; i < PQntuples(res.get()); ++i) {
        names.emplace_back(PQgetvalue(res.get(), i, 0), static_cast<std::size_t>(PQgetlength(res.get(), i, 0)));
    }
    return names;
}

using TableRowMap = std::map<std::string, std::vector<std::string>>;

std::vector<std::string> snapshot_table_rows(PGconn* conn, std::string_view table_name) {
    const auto res = exec_pg(conn, "SELECT t::text FROM " + std::string(table_name) + " t ORDER BY t::text");
    std::vector<std::string> rows;
    rows.reserve(static_cast<std::size_t>(PQntuples(res.get())));
    for (int i = 0; i < PQntuples(res.get()); ++i) {
        rows.emplace_back(PQgetvalue(res.get(), i, 0), static_cast<std::size_t>(PQgetlength(res.get(), i, 0)));
    }
    return rows;
}

TableRowMap snapshot_all_program_tables(PGconn* conn) {
    TableRowMap out;
    for (const auto& table_name : list_existing_program_tables(conn)) {
        out.emplace(table_name, snapshot_table_rows(conn, table_name));
    }
    return out;
}

std::string digest_str(char fill) {
    return "sha256:" + std::string(64, fill);
}

RunBudget parent_budget() {
    return {100000, 1000, 1000, 4, 100, 100, 4, 3, 8};
}

RunBudget child_grant() {
    return {100, 10, 10, 1, 5, 5, 0, 0, 0};
}

ProgramEvent make_event(const std::string& run_id, std::uint64_t sequence, ProgramEventKind kind,
                        ProgramEventPayload payload, std::int64_t time) {
    ProgramEvent ev;
    ev.sequence           = sequence;
    ev.timestamp_ms       = time;
    ev.run_id             = run_id;
    ev.program_version_id = digest_str('1');
    ev.bundle_id          = digest_str('2');
    ev.operation_id       = "root";
    ev.core_generation_id = digest_str('4');
    ev.core_run_id        = program_root_core_thread_id(run_id, digest_str('4'));
    ev.trace_id           = "trace-" + run_id;
    ev.kind               = kind;
    ev.payload            = std::move(payload);
    ev.attempt            = 1;
    return ProgramEvent::create(std::move(ev));
}

ProgramTransitionPublication first_pub(const std::string& run_id, const RunBudget& granted, std::int64_t time) {
    auto journal = ProgramJournalRecord::create(
        {{}, run_id, digest_str('1'), digest_str('2'), 1, {"root", ContinuationState::Running, 1}, granted, {},
         std::nullopt, time});
    RunInvocation invocation;
    invocation.owner_scope        = std::string(kOwner);
    invocation.agent_id           = "agent-a";
    invocation.program_version_id = digest_str('1');
    invocation.run_id             = run_id;
    invocation.budget             = granted;
    invocation.input              = json{{"input", 1}};
    invocation.message_sequence   = 1;
    invocation.idempotency_key    = "idem-" + run_id;
    invocation.correlation_id     = "trace-" + run_id;

    ProgramRunRecordData data;
    data.owner_scope         = std::string(kOwner);
    data.run_id              = run_id;
    data.program_version_id  = digest_str('1');
    data.bundle_id           = digest_str('2');
    data.binding_fingerprint = digest_str('3');
    data.invocation          = std::move(invocation);
    data.continuation        = journal.continuation;
    data.remaining_budget    = granted;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = time;
    data.updated_at_ms       = time;
    auto run                 = ProgramRunRecord::create(std::move(data));
    return {std::move(run),
            std::move(journal),
            {make_event(run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{granted}, time)},
            {}};
}

ProgramRunRecordData copy_run_data(const ProgramRunRecord& prev) {
    ProgramRunRecordData data;
    data.owner_scope         = prev.owner_scope();
    data.run_id              = prev.run_id();
    data.program_version_id  = prev.program_version_id();
    data.bundle_id           = prev.bundle_id();
    data.binding_fingerprint = prev.binding_fingerprint();
    data.invocation          = prev.invocation();
    data.child_depth         = prev.child_depth();
    data.continuation        = prev.continuation();
    data.remaining_budget    = prev.remaining_budget();
    data.journal_head        = prev.journal_head();
    data.event_sequence      = prev.event_sequence();
    data.effect_sequence     = prev.effect_sequence();
    data.created_at_ms       = prev.created_at_ms();
    data.updated_at_ms       = prev.updated_at_ms();
    return data;
}

void attach_initial_lineage(ProgramTransitionPublication& publication) {
    const auto& run        = publication.run_record;
    const auto  lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto        generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms()});
    auto        lineage    = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(), run.journal_head(),
        publication.journal_record.remaining_budget, publication.journal_record.inflight_reservation, std::nullopt,
        run.created_at_ms(), run.updated_at_ms()});
    publication.run_generation = std::move(generation);
    publication.run_lineage    = std::move(lineage);
}

void attach_same_generation_lineage(ProgramTransitionPublication& publication, const ProgramRunLineage& previous) {
    const auto& run = publication.run_record;
    publication.run_generation.reset();
    publication.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        previous.owner_scope(), previous.lineage_id(), previous.root_run_id(), previous.active_generation(),
        previous.active_generation_id(), run.id(), run.journal_head(), publication.journal_record.remaining_budget,
        publication.journal_record.inflight_reservation, previous.id(), previous.created_at_ms(),
        run.updated_at_ms()});
}

ProgramTransitionPublication command_pub(const ProgramTransitionPublication& prev_pub, std::int64_t time) {
    const auto& prev    = prev_pub.run_record;
    auto        journal = ProgramJournalRecord::create({prev_pub.journal_record.id,
                                                 prev.run_id(),
                                                 digest_str('1'),
                                                 digest_str('2'),
                                                 prev_pub.journal_record.sequence + 1,
                                                 prev.continuation(),
                                                 prev.remaining_budget(),
                                                 prev_pub.journal_record.inflight_reservation,
                                                 prev_pub.journal_record.core_checkpoint,
                                                 time});
    auto        data    = copy_run_data(prev);
    data.journal_head   = journal.id;
    data.updated_at_ms  = time;
    ProgramTransitionPublication out{ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
    out.commands = {ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        1, digest_str('2'), 1, JavaScriptCommand::call_core("journal:v2", "main", json{{"step", 1}}),
        digest_str('8'), std::nullopt})};
    return out;
}

ProgramTransitionPublication interrupted_effect_pub(const ProgramTransitionPublication& prev_pub, std::int64_t time) {
    const auto& prev = prev_pub.run_record;
    const auto  kept = prev.remaining_budget();

    ProgramPendingEffectData effect_data;
    effect_data.operation_id         = "root";
    effect_data.call_id              = "effect-call";
    effect_data.effect_id            = "effect-v2-1";
    effect_data.result_schema        = {{"type", "object"}, {"additionalProperties", true}};
    effect_data.payload              = {{"kind", "publish"}};
    effect_data.expires_at_unix_ms   = 5000;
    effect_data.effect_mode          = EffectMode::Brokered;
    effect_data.idempotency          = ProgramEffectIdempotency::NonIdempotent;
    effect_data.core_node            = "main";
    effect_data.core_interrupt_value = {{"value", "effect"}};
    ProgramPendingEffect pending(std::move(effect_data));

    CoreCheckpointIdentity cp{
        "main", digest_str('4'), program_root_core_thread_id(prev.run_id(), digest_str('4')), "checkpoint-1", 1};
    auto journal = ProgramJournalRecord::create({prev_pub.journal_record.id,
                                                 prev.run_id(),
                                                 digest_str('1'),
                                                 digest_str('2'),
                                                 prev_pub.journal_record.sequence + 1,
                                                 {"root", ContinuationState::Interrupted, 1},
                                                 kept,
                                                 {},
                                                 cp,
                                                 time});

    ProgramResultData result_data;
    result_data.status             = ProgramTerminalStatus::Interrupted;
    result_data.run_id             = prev.run_id();
    result_data.program_version_id = digest_str('1');
    result_data.bundle_id          = digest_str('2');
    result_data.attempt            = 1;
    result_data.output             = json::object();
    result_data.remaining_budget   = kept;
    result_data.checkpoint         = cp;
    result_data.interrupt          = ProgramInterrupt{"main", pending.core_interrupt_value(), std::nullopt, pending};

    auto data             = copy_run_data(prev);
    data.continuation     = journal.continuation;
    data.exact_checkpoint = cp;
    data.pending_effect   = pending;
    data.terminal_result  = ProgramResult::create(std::move(result_data));
    data.journal_head     = journal.id;
    data.event_sequence   = prev.event_sequence() + 1;
    data.effect_sequence  = prev.effect_sequence() + 1;
    data.updated_at_ms    = time;

    return {ProgramRunRecord::create(std::move(data)),
            std::move(journal),
            {make_event(prev.run_id(), prev.event_sequence() + 1, ProgramEventKind::Terminal,
                        ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, time)},
            {{prev.effect_sequence() + 1, std::move(pending)}}};
}

ProgramExecutionLease make_lease(const ProgramTransitionPublication& pub, std::string holder_id) {
    const auto& run = pub.run_record;
    return ProgramExecutionLease(ProgramExecutionLeaseData{
        run.owner_scope(), run.run_id(), run.continuation().attempt, run.program_version_id(), run.bundle_id(),
        "main", digest_str('4'), program_root_core_thread_id(run.run_id(), digest_str('4')), std::move(holder_id),
        run.updated_at_ms(), run.updated_at_ms() + static_cast<std::int64_t>(run.remaining_budget().wall_time_ms)});
}

ProgramChildRecord make_child_record(const std::string& id, const RunBudget& grant, const std::string& parent,
                                     std::uint32_t depth, ProgramChildState state) {
    return ProgramChildRecord{
        id, digest_str('7'), "link-receipt",
        ProgramPersistedInvocation{{{"child", true}}, grant, "trace-" + id, parent, depth}, state};
}

class PostgresV3SchemaDbTest : public ::testing::Test {
protected:
    void SetUp() override {
        url_ = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
        if (!url_ || !*url_) {
            url_ = nullptr;
            GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set; skipping PostgreSQL v3 schema test.";
        }
        auto conn = connect_pg(url_);
        reset_all_program_tables(conn.get());
    }

    void TearDown() override {
        if (!url_) return;
        auto conn = connect_pg(url_);
        reset_all_program_tables(conn.get());
    }

    const char* url_ = nullptr;
};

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
                encoded.push_back(kHex[(ch >> 4) & 0x0F]);
                encoded.push_back(kHex[ch & 0x0F]);
            }
        }
        std::string out(base_url);
        out.append(base_url.find('?') == std::string_view::npos ? "?options=" : "&options=");
        out.append(encoded);
        return out;
    }

    std::string escaped;
    escaped.reserve(pg_options.size());
    for (const char ch : pg_options) {
        if (ch == '\\' || ch == '\'') escaped.push_back('\\');
        escaped.push_back(ch);
    }
    std::string out(base_url);
    out.append(" options='");
    out.append(escaped);
    out.push_back('\'');
    return out;
}

PostgreSQLProgramTransitionStore::Options v2_store_options() {
    PostgreSQLProgramTransitionStore::Options opts;
    opts.write_format = schema::kV2WriteFormat;
    return opts;
}

PostgreSQLProgramTransitionStore::Options v3_store_options() {
    PostgreSQLProgramTransitionStore::Options opts;
    opts.write_format = schema::kV3WriteFormat;
    return opts;
}

std::string map_logical_type(std::string_view sqlite_type) {
    if (sqlite_type == "INTEGER") return "BIGINT";
    if (sqlite_type == "TEXT") return "TEXT";
    if (sqlite_type == "BLOB") return "BYTEA";
    throw std::runtime_error("Unexpected SQLite column type: " + std::string(sqlite_type));
}

bool is_ident_char(char ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
}

std::string map_logical_blob_check(std::string_view sqlite_check, const std::vector<std::string>& blob_columns) {
    std::string out(sqlite_check);
    for (const std::string& col : blob_columns) {
        const std::string needle      = "length(" + col + ")";
        const std::string replacement = "octet_length(" + col + ")";
        std::size_t       pos         = 0;
        while ((pos = out.find(needle, pos)) != std::string::npos) {
            if (pos > 0 && is_ident_char(out[pos - 1])) {
                pos += needle.size();
                continue;
            }
            out.replace(pos, needle.size(), replacement);
            pos += replacement.size();
        }
    }
    return out;
}

std::vector<std::vector<std::string>> read_string_lists(const json& arr) {
    std::vector<std::vector<std::string>> out;
    for (std::size_t i = 0; i < arr.size(); ++i) {
        out.push_back(arr[i].get<std::vector<std::string>>());
    }
    return out;
}

TEST(PostgresV3Schema, LogicalStructureAndChecksMatchSqliteDeclaration) {
    const fs::path src_dir(NEOGRAPH_SOURCE_DIR);
    const json sq = json::parse(read_file_text(src_dir / "src/program/sqlite_v3_schema/sqlite_v3_schema.json"));
    const json pg = json::parse(read_file_text(src_dir / "src/program/postgres_v3_schema/postgres_v3_schema.json"));
    const json cfg = json::parse(read_file_text(src_dir / "src/program/record_schema/configuration.json"));

    EXPECT_EQ(pg.at("store_header_defaults").at("row_id").get<std::int64_t>(),
              sq.at("store_header_defaults").at("row_id").get<std::int64_t>());
    EXPECT_EQ(pg.at("store_header_defaults").at("format_version").get<std::int64_t>(),
              sq.at("store_header_defaults").at("format_version").get<std::int64_t>());
    EXPECT_EQ(pg.at("store_header_defaults").at("metadata_version").get<std::int64_t>(),
              sq.at("store_header_defaults").at("metadata_version").get<std::int64_t>());

    EXPECT_EQ(pg.at("write_formats").at("v2").get<std::int64_t>(),
              sq.at("write_formats").at("v2").get<std::int64_t>());
    EXPECT_EQ(pg.at("write_formats").at("v3").get<std::int64_t>(),
              sq.at("write_formats").at("v3").get<std::int64_t>());

    bool found_wf_cfg = false;
    const auto& settings = cfg.at("settings");
    for (std::size_t i = 0; i < settings.size(); ++i) {
        if (settings[i].at("name").get<std::string>() == "write_format") {
            found_wf_cfg = true;
            EXPECT_EQ(settings[i].at("default").get<std::int64_t>(),
                      pg.at("write_formats").at("v3").get<std::int64_t>());
            ASSERT_EQ(settings[i].at("allowed").size(), 2u);
            EXPECT_EQ(settings[i].at("allowed")[0].get<std::int64_t>(),
                      pg.at("write_formats").at("v2").get<std::int64_t>());
            EXPECT_EQ(settings[i].at("allowed")[1].get<std::int64_t>(),
                      pg.at("write_formats").at("v3").get<std::int64_t>());
        }
    }
    EXPECT_TRUE(found_wf_cfg);

    EXPECT_EQ(pg.at("excluded_tables").get<std::vector<std::string>>(),
              sq.at("excluded_tables").get<std::vector<std::string>>());

    const auto& sq_segs = sq.at("stream_segments");
    const auto& pg_segs = pg.at("stream_segments");
    ASSERT_EQ(pg_segs.size(), sq_segs.size());
    for (std::size_t i = 0; i < sq_segs.size(); ++i) {
        EXPECT_EQ(pg_segs[i].at("kind").get<std::string>(), sq_segs[i].at("kind").get<std::string>());
        EXPECT_EQ(pg_segs[i].at("code").get<std::int64_t>(), sq_segs[i].at("code").get<std::int64_t>());
        EXPECT_EQ(pg_segs[i].at("table").get<std::string>(), sq_segs[i].at("table").get<std::string>());
        EXPECT_EQ(pg_segs[i].at("subject_column").get<std::string>(),
                  sq_segs[i].at("subject_column").get<std::string>());
    }

    const std::string legacy_prefix = pg.at("legacy_table_prefix").get<std::string>();
    const auto sq_legacy = sq.at("legacy_v2_tables").get<std::vector<std::string>>();
    const auto pg_legacy = pg.at("legacy_v2_tables").get<std::vector<std::string>>();
    ASSERT_EQ(pg_legacy.size(), sq_legacy.size());
    for (std::size_t i = 0; i < sq_legacy.size(); ++i) {
        EXPECT_EQ(pg_legacy[i], legacy_prefix + sq_legacy[i]);
    }
    EXPECT_EQ(pg.at("writer_generation").get<std::int64_t>(),
              sq.at("writer_generation").get<std::int64_t>());
    EXPECT_EQ(pg.at("older_binary_guard_error_message").get<std::string>(),
              sq.at("older_binary_guard_error_message").get<std::string>());
    const auto sq_guarded = sq.at("legacy_v2_guarded_tables").get<std::vector<std::string>>();
    const auto pg_guarded = pg.at("legacy_v2_guarded_tables").get<std::vector<std::string>>();
    ASSERT_EQ(pg_guarded.size(), sq_guarded.size());
    for (std::size_t i = 0; i < sq_guarded.size(); ++i) {
        EXPECT_EQ(pg_guarded[i], legacy_prefix + sq_guarded[i]);
    }

    const auto& sq_heads = sq.at("legacy_v2_head_tables");
    const auto& pg_heads = pg.at("legacy_v2_head_tables");
    ASSERT_EQ(pg_heads.size(), sq_heads.size());
    for (std::size_t i = 0; i < sq_heads.size(); ++i) {
        EXPECT_EQ(pg_heads[i].at("name").get<std::string>(),
                  legacy_prefix + sq_heads[i].at("name").get<std::string>());
        EXPECT_EQ(pg_heads[i].at("primary_key").get<std::vector<std::string>>(),
                  sq_heads[i].at("primary_key").get<std::vector<std::string>>());
        const auto& sq_hcols = sq_heads[i].at("columns");
        const auto& pg_hcols = pg_heads[i].at("columns");
        ASSERT_EQ(pg_hcols.size(), sq_hcols.size());
        for (std::size_t c = 0; c < sq_hcols.size(); ++c) {
            EXPECT_EQ(pg_hcols[c].at("name").get<std::string>(), sq_hcols[c].at("name").get<std::string>());
            EXPECT_EQ(pg_hcols[c].value("not_null", false), sq_hcols[c].value("not_null", false));
        }
    }

    std::vector<std::pair<std::string, std::string>> pg_only_checks;
    const auto& sq_tables = sq.at("tables");
    const auto& pg_tables = pg.at("tables");
    ASSERT_EQ(pg_tables.size(), sq_tables.size());

    for (std::size_t t = 0; t < sq_tables.size(); ++t) {
        const auto& st = sq_tables[t];
        const auto& pt = pg_tables[t];
        const std::string tname = st.at("name").get<std::string>();
        EXPECT_EQ(pt.at("name").get<std::string>(), tname);
        EXPECT_EQ(pt.at("primary_key").get<std::vector<std::string>>(),
                  st.at("primary_key").get<std::vector<std::string>>())
            << tname;
        EXPECT_EQ(read_string_lists(pt.at("unique")), read_string_lists(st.at("unique"))) << tname;
        std::vector<std::string> blob_columns;
        const auto&              scols_for_blobs = st.at("columns");
        for (std::size_t c = 0; c < scols_for_blobs.size(); ++c) {
            if (scols_for_blobs[c].at("type").get<std::string>() == "BLOB") {
                blob_columns.push_back(scols_for_blobs[c].at("name").get<std::string>());
            }
        }

        const auto               sq_table_checks = st.at("table_checks").get<std::vector<std::string>>();
        std::vector<std::string> mapped_table_checks;
        mapped_table_checks.reserve(sq_table_checks.size());
        for (const std::string& chk : sq_table_checks) {
            mapped_table_checks.push_back(map_logical_blob_check(chk, blob_columns));
        }
        EXPECT_EQ(pt.at("table_checks").get<std::vector<std::string>>(), mapped_table_checks) << tname;

        const auto& sfks = st.at("foreign_keys");
        const auto& pfks = pt.at("foreign_keys");
        ASSERT_EQ(pfks.size(), sfks.size()) << tname;
        for (std::size_t f = 0; f < sfks.size(); ++f) {
            EXPECT_EQ(pfks[f].at("columns").get<std::vector<std::string>>(),
                      sfks[f].at("columns").get<std::vector<std::string>>())
                << tname;
            EXPECT_EQ(pfks[f].at("ref_table").get<std::string>(), sfks[f].at("ref_table").get<std::string>())
                << tname;
            EXPECT_EQ(pfks[f].at("ref_columns").get<std::vector<std::string>>(),
                      sfks[f].at("ref_columns").get<std::vector<std::string>>())
                << tname;
        }

        const auto& scols = st.at("columns");
        const auto& pcols = pt.at("columns");
        ASSERT_EQ(pcols.size(), scols.size()) << tname;
        for (std::size_t c = 0; c < scols.size(); ++c) {
            const auto& sc = scols[c];
            const auto& pc = pcols[c];
            const std::string cname = sc.at("name").get<std::string>();
            EXPECT_EQ(pc.at("name").get<std::string>(), cname) << tname;
            EXPECT_EQ(pc.at("type").get<std::string>(), map_logical_type(sc.at("type").get<std::string>()))
                << tname << "." << cname;
            const bool sq_pk = sc.value("primary_key", false);
            const bool pg_pk = pc.value("primary_key", false);
            EXPECT_EQ(pg_pk, sq_pk) << tname << "." << cname;
            const bool sq_nn = sc.value("not_null", false) || sq_pk;
            const bool pg_nn = pc.value("not_null", false) || pg_pk;
            EXPECT_EQ(pg_nn, sq_nn) << tname << "." << cname;
            EXPECT_EQ(pc.value("unique", false), sc.value("unique", false)) << tname << "." << cname;
            EXPECT_EQ(pc.value("default", std::string()), sc.value("default", std::string()))
                << tname << "." << cname;

            const bool expect_identity =
                (tname == "owner" || tname == "lineage" || tname == "run") && cname == "ordinal";
            EXPECT_EQ(pc.value("identity", false), expect_identity) << tname << "." << cname;

            const bool sq_has_check = sc.contains("check") && !sc["check"].is_null();
            const bool pg_has_check = pc.contains("check") && !pc["check"].is_null();
            if (sq_has_check) {
                ASSERT_TRUE(pg_has_check) << "Missing SQLite CHECK in PostgreSQL: " << tname << "." << cname;
                const std::string sq_check = sc.at("check").get<std::string>();
                const std::string expected_check =
                    sc.at("type").get<std::string>() == "BLOB" ? map_logical_blob_check(sq_check, blob_columns)
                                                               : sq_check;
                EXPECT_EQ(pc.at("check").get<std::string>(), expected_check) << tname << "." << cname;
            } else if (pg_has_check) {
                pg_only_checks.emplace_back(tname + "." + cname, pc.at("check").get<std::string>());
            }
        }
    }

    const std::vector<std::pair<std::string, std::string>> expected_pg_only_checks{
        // PostgreSQL only, to be added to SQLite
        {"codec_profile.profile_id", "profile_id >= 0"},
        {"codec_profile.container_version", "container_version >= 1"},
        {"codec_profile.field_table_version", "field_table_version >= 1"},
        {"codec_profile.codec_id", "codec_id >= 0"},
        {"codec_profile.restart_frame_k", "restart_frame_k IS NULL OR restart_frame_k >= 1"},
        {"store_header.format_version", "format_version >= 1"},
        {"store_header.metadata_version", "metadata_version >= 1"},
        {"owner.ordinal", "ordinal >= 1"},
        {"lineage.ordinal", "ordinal >= 1"},
        {"lineage.owner_ordinal", "owner_ordinal >= 1"},
        {"run.ordinal", "ordinal >= 1"},
        {"run.owner_ordinal", "owner_ordinal >= 1"},
        {"run.lineage_ordinal", "lineage_ordinal IS NULL OR lineage_ordinal >= 1"},
        {"run_segment.owner_ordinal", "owner_ordinal >= 1"},
        {"run_segment.run_ordinal", "run_ordinal >= 1"},
        {"run_segment.header", "octet_length(header) > 0"},
        {"lineage_segment.owner_ordinal", "owner_ordinal >= 1"},
        {"lineage_segment.lineage_ordinal", "lineage_ordinal >= 1"},
        {"lineage_segment.generation_ordinal", "generation_ordinal IS NULL OR generation_ordinal >= 1"},
        {"lineage_segment.header", "octet_length(header) > 0"},
        {"relation_segment.owner_ordinal", "owner_ordinal >= 1"},
        {"relation_segment.parent_run_ordinal", "parent_run_ordinal >= 1"},
        {"relation_segment.child_run_ordinal", "child_run_ordinal IS NULL OR child_run_ordinal >= 1"},
        {"relation_segment.header", "octet_length(header) > 0"},
        {"run_ref.owner_ordinal", "owner_ordinal >= 1"},
        {"run_ref.run_ordinal", "run_ordinal >= 1"},
        {"run_ref.fence", "fence >= 1"},
        {"run_ref.lease_segment_sequence", "lease_segment_sequence IS NULL OR lease_segment_sequence >= 1"},
        {"run_ref.latest_command_sequence", "latest_command_sequence IS NULL OR latest_command_sequence >= 1"},
        {"lineage_ref.owner_ordinal", "owner_ordinal >= 1"},
        {"lineage_ref.lineage_ordinal", "lineage_ordinal >= 1"},
        {"relation_ref.owner_ordinal", "owner_ordinal >= 1"},
        {"relation_ref.parent_run_ordinal", "parent_run_ordinal >= 1"},
        {"effect_id_index.owner_ordinal", "owner_ordinal >= 1"},
        {"effect_id_index.run_ordinal", "run_ordinal >= 1"},
        {"effect_id_index.digest", "octet_length(digest) = 32"},
        {"effect_id_index.sequence", "sequence >= 1"},
        {"capsule_index.owner_ordinal", "owner_ordinal >= 1"},
        {"capsule_index.run_ordinal", "run_ordinal >= 1"},
        {"capsule_index.digest", "octet_length(digest) = 32"},
        {"capsule_index.sequence", "sequence >= 1"},
        {"synthesis_head_index.owner_ordinal", "owner_ordinal >= 1"},
        {"synthesis_head_index.run_ordinal", "run_ordinal >= 1"},
        {"synthesis_head_index.digest", "octet_length(digest) = 32"},
        {"synthesis_head_index.sequence", "sequence >= 1"},
        {"generation_index.owner_ordinal", "owner_ordinal >= 1"},
        {"generation_index.lineage_ordinal", "lineage_ordinal >= 1"},
        {"generation_index.generation_ordinal", "generation_ordinal >= 1"},
        {"generation_index.lineage_segment_sequence", "lineage_segment_sequence >= 1"},
        {"generation_index.run_ordinal", "run_ordinal >= 1"},
        {"generation_index.run_segment_sequence", "run_segment_sequence >= 1"},
        {"child_index.owner_ordinal", "owner_ordinal >= 1"},
        {"child_index.parent_run_ordinal", "parent_run_ordinal >= 1"},
        {"child_index.child_run_ordinal", "child_run_ordinal >= 1"},
        {"child_index.sequence", "sequence >= 1"},
        {"gc_state.owner_ordinal", "owner_ordinal >= 1"},
        {"segment_edge.owner_ordinal", "owner_ordinal >= 1"},
        {"segment_edge.src_subject_ordinal", "src_subject_ordinal >= 1"},
        {"segment_edge.dst_subject_ordinal", "dst_subject_ordinal >= 1"},
        {"segment_edge.dst_run_ordinal", "dst_run_ordinal IS NULL OR dst_run_ordinal >= 1"},
        {"segment_edge.dst_run_sequence", "dst_run_sequence IS NULL OR dst_run_sequence >= 1"},
        {"segment_edge.dst_relation_parent_ordinal", "dst_relation_parent_ordinal IS NULL OR dst_relation_parent_ordinal >= 1"},
        {"segment_edge.dst_relation_sequence", "dst_relation_sequence IS NULL OR dst_relation_sequence >= 1"},
        {"segment_edge.dst_lineage_ordinal", "dst_lineage_ordinal IS NULL OR dst_lineage_ordinal >= 1"},
        {"segment_edge.dst_lineage_sequence", "dst_lineage_sequence IS NULL OR dst_lineage_sequence >= 1"},
        {"reencoded_stream.owner_ordinal", "owner_ordinal >= 1"},
        {"reencoded_stream.subject_ordinal", "subject_ordinal >= 1"},
    };
    EXPECT_EQ(pg_only_checks, expected_pg_only_checks) << "PostgreSQL only, to be added to SQLite";
}

TEST_F(PostgresV3SchemaDbTest, FreshOpenCreatesAllSixteenTablesHeaderProfilesAndPreparesGeneratedSql) {
    {
        PostgreSQLProgramTransitionStore store(url_);
        EXPECT_TRUE(detail::PostgresStoreTestAccess::has_v3_bootstrap(store));
    }

    auto conn = connect_pg(url_);
    EXPECT_TRUE(pg_table_exists(conn.get(), schema::kCasGuardTableName));

    for (const auto& excluded : schema::kExcludedTables) {
        EXPECT_FALSE(pg_table_exists(conn.get(), excluded)) << excluded;
        EXPECT_FALSE(pg_table_exists(conn.get(), std::string(schema::kTablePrefix) + std::string(excluded)))
            << excluded;
    }

    for (const auto& tbl : schema::kTables) {
        ASSERT_TRUE(pg_table_exists(conn.get(), tbl.sql_name)) << tbl.sql_name;

        // Verify column names, order, identity, and TEXT collation.
        const auto col_res = exec_pg_params(
            conn.get(),
            "SELECT a.attname, t.typname, a.attnotnull, a.attidentity::text, COALESCE(co.collname, '') "
            "FROM pg_catalog.pg_attribute a "
            "JOIN pg_catalog.pg_class c ON c.oid = a.attrelid "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "JOIN pg_catalog.pg_type t ON t.oid = a.atttypid "
            "LEFT JOIN pg_catalog.pg_collation co ON co.oid = a.attcollation "
            "WHERE n.nspname = current_schema() AND c.relname = $1::text AND a.attnum > 0 AND NOT a.attisdropped "
            "ORDER BY a.attnum ASC",
            {std::string(tbl.sql_name)});

        ASSERT_EQ(static_cast<std::size_t>(PQntuples(col_res.get())), tbl.columns.size()) << tbl.sql_name;
        for (std::size_t c = 0; c < tbl.columns.size(); ++c) {
            const int row = static_cast<int>(c);
            const std::string col_name(PQgetvalue(col_res.get(), row, 0),
                                       static_cast<std::size_t>(PQgetlength(col_res.get(), row, 0)));
            const std::string typ_name(PQgetvalue(col_res.get(), row, 1),
                                       static_cast<std::size_t>(PQgetlength(col_res.get(), row, 1)));
            const std::string identity(PQgetvalue(col_res.get(), row, 3),
                                       static_cast<std::size_t>(PQgetlength(col_res.get(), row, 3)));
            const std::string collname(PQgetvalue(col_res.get(), row, 4),
                                       static_cast<std::size_t>(PQgetlength(col_res.get(), row, 4)));
            EXPECT_EQ(col_name, tbl.columns[c]) << tbl.sql_name;
            const bool expect_id =
                (tbl.logical_name == "owner" || tbl.logical_name == "lineage" || tbl.logical_name == "run") &&
                col_name == "ordinal";
            EXPECT_EQ(identity, expect_id ? "d" : "") << tbl.sql_name << "." << col_name;
            if (typ_name == "text") {
                EXPECT_EQ(collname, schema::kTextCollation) << tbl.sql_name << "." << col_name;
            }
        }

        // Verify PRIMARY KEY columns.
        const auto pk_res = exec_pg_params(
            conn.get(),
            "SELECT a.attname "
            "FROM pg_catalog.pg_constraint con "
            "JOIN pg_catalog.pg_class c ON c.oid = con.conrelid "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "JOIN unnest(con.conkey) WITH ORDINALITY AS k(attnum, ord) ON true "
            "JOIN pg_catalog.pg_attribute a ON a.attrelid = c.oid AND a.attnum = k.attnum "
            "WHERE n.nspname = current_schema() AND c.relname = $1::text AND con.contype = 'p' "
            "ORDER BY k.ord ASC",
            {std::string(tbl.sql_name)});
        std::vector<std::string> actual_pk_storage;
        for (int i = 0; i < PQntuples(pk_res.get()); ++i) {
            actual_pk_storage.emplace_back(PQgetvalue(pk_res.get(), i, 0),
                                           static_cast<std::size_t>(PQgetlength(pk_res.get(), i, 0)));
        }
        ASSERT_EQ(actual_pk_storage.size(), tbl.primary_key.size()) << tbl.sql_name;
        for (std::size_t i = 0; i < tbl.primary_key.size(); ++i) {
            EXPECT_EQ(actual_pk_storage[i], tbl.primary_key[i]) << tbl.sql_name;
        }

        // Verify FOREIGN KEY targets and columns.
        const auto fk_res = exec_pg_params(
            conn.get(),
            "SELECT rc.relname, "
            "array_to_string(ARRAY(SELECT a.attname FROM unnest(con.conkey) WITH ORDINALITY AS k(attnum, ord) "
            "JOIN pg_catalog.pg_attribute a ON a.attrelid = con.conrelid AND a.attnum = k.attnum ORDER BY k.ord), ','), "
            "array_to_string(ARRAY(SELECT ra.attname FROM unnest(con.confkey) WITH ORDINALITY AS rk(attnum, ord) "
            "JOIN pg_catalog.pg_attribute ra ON ra.attrelid = con.confrelid AND ra.attnum = rk.attnum ORDER BY rk.ord), ',') "
            "FROM pg_catalog.pg_constraint con "
            "JOIN pg_catalog.pg_class c ON c.oid = con.conrelid "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "JOIN pg_catalog.pg_class rc ON rc.oid = con.confrelid "
            "WHERE n.nspname = current_schema() AND c.relname = $1::text AND con.contype = 'f'",
            {std::string(tbl.sql_name)});
        using FkTuple = std::tuple<std::string, std::string, std::string>;
        std::set<FkTuple> actual_fks;
        for (int i = 0; i < PQntuples(fk_res.get()); ++i) {
            actual_fks.emplace(
                std::string(PQgetvalue(fk_res.get(), i, 0), static_cast<std::size_t>(PQgetlength(fk_res.get(), i, 0))),
                std::string(PQgetvalue(fk_res.get(), i, 1), static_cast<std::size_t>(PQgetlength(fk_res.get(), i, 1))),
                std::string(PQgetvalue(fk_res.get(), i, 2),
                            static_cast<std::size_t>(PQgetlength(fk_res.get(), i, 2))));
        }
        std::set<FkTuple> expected_fks;
        for (const auto& fk : tbl.foreign_keys) {
            auto join_sv = [](std::span<const std::string_view> items) {
                std::string s;
                for (std::size_t idx = 0; idx < items.size(); ++idx) {
                    if (idx > 0) s.push_back(',');
                    s.append(items[idx]);
                }
                return s;
            };
            expected_fks.emplace(std::string(fk.ref_table), join_sv(fk.columns), join_sv(fk.ref_columns));
        }
        EXPECT_EQ(actual_fks, expected_fks) << tbl.sql_name;
    }

    // Verify store_header initial row and codec_profile row 0.
    const auto hdr_res = exec_pg(conn.get(), schema::kSelectStoreHeaderSql);
    ASSERT_EQ(PQntuples(hdr_res.get()), 1);
    EXPECT_EQ(std::stoll(PQgetvalue(hdr_res.get(), 0, 0)), schema::kStoreHeaderRowId);
    EXPECT_EQ(std::stoll(PQgetvalue(hdr_res.get(), 0, 1)), schema::kFormatVersion);
    EXPECT_EQ(std::stoll(PQgetvalue(hdr_res.get(), 0, 2)), schema::kV3WriteFormat);
    EXPECT_EQ(std::stoll(PQgetvalue(hdr_res.get(), 0, 3)), schema::kMetadataVersion);

    const auto prof_res = exec_pg(conn.get(), schema::kSelectCodecProfilesSql);
    ASSERT_EQ(PQntuples(prof_res.get()), 1);
    const mv3::MemoryV3Codec default_codec(rv3::schema_data().configuration, mv3::KeptScopeOptions{0});
    const auto&              wp = default_codec.write_profile();
    EXPECT_EQ(std::stoull(PQgetvalue(prof_res.get(), 0, 0)), 0ULL);
    EXPECT_EQ(std::stoull(PQgetvalue(prof_res.get(), 0, 1)), wp.container_version);
    EXPECT_EQ(std::stoull(PQgetvalue(prof_res.get(), 0, 2)), wp.field_table_version);
    EXPECT_EQ(std::stoull(PQgetvalue(prof_res.get(), 0, 3)), wp.codec_id);
    EXPECT_EQ(PQgetisnull(prof_res.get(), 0, 4) == 1, !wp.dictionary_id.has_value());
    EXPECT_EQ(PQgetisnull(prof_res.get(), 0, 5) == 1, !wp.window_log.has_value());
    EXPECT_EQ(PQgetisnull(prof_res.get(), 0, 6) == 1, !wp.level.has_value());
    ASSERT_EQ(PQgetisnull(prof_res.get(), 0, 7) == 1, !wp.restart_frame_k.has_value());
    if (wp.restart_frame_k) {
        EXPECT_EQ(std::stoull(PQgetvalue(prof_res.get(), 0, 7)), *wp.restart_frame_k);
    }

    // Reopening with the same configuration registers nothing new.
    {
        PostgreSQLProgramTransitionStore store2(url_, v3_store_options());
        (void)store2;
    }
    EXPECT_EQ(PQntuples(exec_pg(conn.get(), schema::kSelectStoreHeaderSql).get()), 1);
    EXPECT_EQ(PQntuples(exec_pg(conn.get(), schema::kSelectCodecProfilesSql).get()), 1);

    // Registering a second restart_frame_k appends dense profile_id 1; reader-only check leaves count unchanged.
    auto cfg_k1            = rv3::schema_data().configuration;
    cfg_k1.restart_frame_k = 1;
    const auto b1          = ensure_v3_schema(conn.get(), cfg_k1, true);
    EXPECT_EQ(b1.stored_write_format, schema::kV3WriteFormat);
    EXPECT_EQ(b1.write_profile_id, std::optional<std::uint64_t>{1ULL});
    EXPECT_EQ(b1.profiles.profiles().size(), 2u);
    const auto b1_again = ensure_v3_schema(conn.get(), cfg_k1, true);
    EXPECT_EQ(b1_again.write_profile_id, std::optional<std::uint64_t>{1ULL});
    EXPECT_EQ(b1_again.profiles.profiles().size(), 2u);

    auto cfg_k2            = rv3::schema_data().configuration;
    cfg_k2.restart_frame_k = 2;
    const auto b2          = ensure_v3_schema(conn.get(), cfg_k2, false);
    EXPECT_FALSE(b2.write_profile_id.has_value());
    EXPECT_EQ(b2.profiles.profiles().size(), 2u);

    // Every generated preparable SQL statement must prepare cleanly against the bootstrapped schema.
    for (std::size_t idx = 0; idx < schema::kPreparableStatements.size(); ++idx) {
        const auto&       entry = schema::kPreparableStatements[idx];
        const std::string stmt_name("ng_schema_prep_" + std::to_string(idx));
        const std::string sql(entry.sql);
        PgResultPtr       prep(PQprepare(conn.get(), stmt_name.c_str(), sql.c_str(), 0, nullptr));
        ASSERT_NE(prep.get(), nullptr) << entry.name;
        EXPECT_EQ(PQresultStatus(prep.get()), PGRES_COMMAND_OK)
            << entry.name << ": " << PQresultErrorMessage(prep.get()) << "\nSQL: " << sql;
    }
}

TEST_F(PostgresV3SchemaDbTest, ExistingV2DatabaseOpenPreservesEveryV2RowByteIdentical) {
    auto pub1 = first_pub("run-v2-pg", parent_budget(), 10);
    attach_initial_lineage(pub1);
    auto pub2 = command_pub(pub1, 15);
    attach_same_generation_lineage(pub2, *pub1.run_lineage);
    auto pub3 = interrupted_effect_pub(pub2, 20);
    attach_same_generation_lineage(pub3, *pub2.run_lineage);
    auto       pub_leased = first_pub("run-v2-leased", parent_budget(), 30);
    const auto lease1     = make_lease(pub_leased, digest_str('5'));
    const auto child =
        make_child_record("run-v2-child", child_grant(), "run-v2-pg", 1, ProgramChildState::Dispatched);

    {
        PostgreSQLProgramTransitionStore store(url_, v2_store_options());
        ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, pub1), ProgramTransitionPublishResult::Published);
        const auto rel = store.insert_child_relation_sync(kOwner, "run-v2-pg", 1, child);
        ASSERT_EQ(rel.status, ProgramChildRelationStatus::Applied);
        ASSERT_EQ(store.compare_publish_sync(kOwner, pub1.journal_record.id, 1, pub2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(kOwner, pub2.journal_record.id, 1, pub3),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_execution_sync(kOwner, "", 1, pub_leased, std::nullopt, lease1),
                  ProgramTransitionPublishResult::Published);
    }

    TableRowMap before_v2;
    {
        auto conn = connect_pg(url_);
        for (const auto drop_sql : schema::kDropTableStatements) {
            exec_pg(conn.get(), drop_sql);
        }
        for (const auto& tbl : schema::kTables) {
            ASSERT_FALSE(pg_table_exists(conn.get(), tbl.sql_name)) << tbl.sql_name;
        }
        for (const auto v2_tbl : schema::kLegacyV2Tables) {
            ASSERT_TRUE(pg_table_exists(conn.get(), v2_tbl)) << v2_tbl;
            before_v2.emplace(std::string(v2_tbl), snapshot_table_rows(conn.get(), v2_tbl));
        }
    }

    EXPECT_FALSE(before_v2.at("neograph_program_transition_run_heads_v2").empty());
    EXPECT_FALSE(before_v2.at("neograph_program_transition_event_log_v2").empty());
    EXPECT_FALSE(before_v2.at("neograph_program_transition_effect_log_v2").empty());
    EXPECT_FALSE(before_v2.at("neograph_program_transition_javascript_command_log_v2").empty());
    EXPECT_FALSE(before_v2.at("neograph_program_run_lineage_heads_v1").empty());
    EXPECT_FALSE(before_v2.at("neograph_program_execution_leases_v1").empty());
    EXPECT_FALSE(before_v2.at("neograph_program_child_relations_v1").empty());

    {
        PostgreSQLProgramTransitionStore older_reopened(url_, v2_store_options());
        auto                             conn = connect_pg(url_);
        for (const auto& tbl : schema::kTables) {
            EXPECT_FALSE(pg_table_exists(conn.get(), tbl.sql_name)) << tbl.sql_name;
        }
        const auto loaded_run = older_reopened.load_sync(kOwner, "run-v2-pg");
        ASSERT_TRUE(loaded_run.has_value());
        EXPECT_EQ(loaded_run->id(), pub3.run_record.id());
    }

    {
        PostgreSQLProgramTransitionStore reopened(url_, v3_store_options());

        auto conn = connect_pg(url_);
        for (const auto& tbl : schema::kTables) {
            EXPECT_TRUE(pg_table_exists(conn.get(), tbl.sql_name)) << tbl.sql_name;
        }
        EXPECT_EQ(PQntuples(exec_pg(conn.get(), schema::kSelectStoreHeaderSql).get()), 1);
        EXPECT_EQ(PQntuples(exec_pg(conn.get(), schema::kSelectCodecProfilesSql).get()), 1);

        const auto loaded_run = reopened.load_sync(kOwner, "run-v2-pg");
        ASSERT_TRUE(loaded_run.has_value());
        EXPECT_EQ(loaded_run->id(), pub3.run_record.id());

        const auto latest_j = reopened.latest_sync(kOwner, "run-v2-pg");
        ASSERT_TRUE(latest_j.has_value());
        EXPECT_EQ(latest_j->id, pub3.journal_record.id);

        EXPECT_EQ(reopened.load_events_sync(kOwner, "run-v2-pg", 0).size(), 2u);
        const auto effects = reopened.load_effects_sync(kOwner, "run-v2-pg", 0);
        ASSERT_EQ(effects.size(), 1u);
        EXPECT_EQ(effects[0].effect().effect_id(), "effect-v2-1");
        EXPECT_EQ(reopened.load_javascript_commands_sync(kOwner, "run-v2-pg", 0).size(), 1u);
        const auto lineage = reopened.load_run_lineage_sync(kOwner, "run-v2-pg");
        ASSERT_TRUE(lineage.has_value());
        EXPECT_EQ(lineage->id(), pub3.run_lineage->id());
        const auto lease = reopened.load_execution_lease_sync(kOwner, "run-v2-leased");
        ASSERT_TRUE(lease.has_value());
        EXPECT_EQ(lease->id(), lease1.id());
        const auto children = reopened.load_child_relations_sync(kOwner, "run-v2-pg", true);
        ASSERT_EQ(children.size(), 1u);
        EXPECT_EQ(children[0].child_run_id(), "run-v2-child");
    }

    {
        auto conn = connect_pg(url_);
        for (const auto v2_tbl : schema::kLegacyV2Tables) {
            EXPECT_EQ(snapshot_table_rows(conn.get(), v2_tbl), before_v2.at(std::string(v2_tbl))) << v2_tbl;
        }
    }
}

TEST_F(PostgresV3SchemaDbTest, UnknownOrCorruptStoreHeaderAndCodecProfileRefuseOpenLeavingDatabaseUnchanged) {
    const auto expect_open_refused = [&](PostgresV3ErrorReason expected_reason, auto mutate_db) {
        auto conn = connect_pg(url_);
        reset_all_program_tables(conn.get());
        {
            PostgreSQLProgramTransitionStore seed(url_, v3_store_options());
            (void)seed;
        }
        mutate_db(conn.get());
        const auto before_tables = list_existing_program_tables(conn.get());
        const auto before_rows   = snapshot_all_program_tables(conn.get());
        for (const auto& opts : {v2_store_options(), v3_store_options()}) {
            try {
                PostgreSQLProgramTransitionStore store(url_, opts);
                FAIL() << "Expected PostgresV3Error(" << to_string(expected_reason) << ")";
            } catch (const PostgresV3Error& err) {
                EXPECT_EQ(err.reason(), expected_reason) << err.what();
            }
            EXPECT_EQ(list_existing_program_tables(conn.get()), before_tables);
            EXPECT_EQ(snapshot_all_program_tables(conn.get()), before_rows);
        }
    };

    const std::string hdr_tbl(schema::kStoreHeaderTableName);
    const std::string prof_tbl(schema::kCodecProfileTableName);

    expect_open_refused(PostgresV3ErrorReason::UnknownFormatVersion, [&](PGconn* conn) {
        exec_pg(conn, "UPDATE " + hdr_tbl + " SET format_version = 99;");
    });
    expect_open_refused(PostgresV3ErrorReason::UnknownFormatVersion, [&](PGconn* conn) {
        exec_pg(conn, "ALTER TABLE " + hdr_tbl + " DROP CONSTRAINT IF EXISTS " + hdr_tbl + "_format_version_check;");
        exec_pg(conn, "UPDATE " + hdr_tbl + " SET format_version = 0;");
    });
    expect_open_refused(PostgresV3ErrorReason::UnknownMetadataVersion, [&](PGconn* conn) {
        exec_pg(conn, "UPDATE " + hdr_tbl + " SET metadata_version = 99;");
    });
    expect_open_refused(PostgresV3ErrorReason::UnknownMetadataVersion, [&](PGconn* conn) {
        exec_pg(conn, "ALTER TABLE " + hdr_tbl + " DROP CONSTRAINT IF EXISTS " + hdr_tbl + "_metadata_version_check;");
        exec_pg(conn, "UPDATE " + hdr_tbl + " SET metadata_version = 0;");
    });
    expect_open_refused(PostgresV3ErrorReason::CorruptStoreHeader, [&](PGconn* conn) {
        exec_pg(conn, "DELETE FROM " + hdr_tbl + ";");
    });
    expect_open_refused(PostgresV3ErrorReason::CorruptStoreHeader, [&](PGconn* conn) {
        exec_pg(conn, "DROP TABLE " + prof_tbl + ";");
    });
    expect_open_refused(PostgresV3ErrorReason::CorruptStoreHeader, [&](PGconn* conn) {
        exec_pg(conn, "ALTER TABLE " + hdr_tbl + " DROP CONSTRAINT " + hdr_tbl + "_id_check;");
        exec_pg(conn, "UPDATE " + hdr_tbl + " SET id = 2;");
    });
    expect_open_refused(PostgresV3ErrorReason::CorruptStoreHeader, [&](PGconn* conn) {
        exec_pg(conn, "ALTER TABLE " + hdr_tbl + " DROP CONSTRAINT " + hdr_tbl + "_write_format_check;");
        exec_pg(conn, "UPDATE " + hdr_tbl + " SET write_format = 99;");
    });
    expect_open_refused(PostgresV3ErrorReason::CorruptStoreHeader, [&](PGconn* conn) {
        exec_pg(conn, "ALTER TABLE " + hdr_tbl + " DROP CONSTRAINT " + hdr_tbl + "_pkey;");
        exec_pg(conn, "INSERT INTO " + hdr_tbl + " SELECT id, format_version, write_format, metadata_version FROM " +
                          hdr_tbl + ";");
    });

    expect_open_refused(PostgresV3ErrorReason::CodecProfileMismatch, [&](PGconn* conn) {
        exec_pg(conn, "UPDATE " + prof_tbl + " SET profile_id = 1;");
    });
    expect_open_refused(PostgresV3ErrorReason::CodecProfileMismatch, [&](PGconn* conn) {
        exec_pg(conn,
                "ALTER TABLE " + prof_tbl + " DROP CONSTRAINT IF EXISTS " + prof_tbl + "_container_version_check;");
        exec_pg(conn, "UPDATE " + prof_tbl + " SET container_version = -1;");
    });
    expect_open_refused(PostgresV3ErrorReason::CodecProfileMismatch, [&](PGconn* conn) {
        exec_pg(conn, "UPDATE " + prof_tbl + " SET codec_id = 99999;");
    });
    expect_open_refused(PostgresV3ErrorReason::CodecProfileMismatch, [&](PGconn* conn) {
        exec_pg(conn,
                "INSERT INTO " + prof_tbl +
                    "(profile_id, container_version, field_table_version, codec_id, dictionary_id, window_log, level, "
                    "restart_frame_k) "
                    "SELECT 1, container_version, field_table_version, codec_id, dictionary_id, window_log, level, "
                    "restart_frame_k FROM " +
                    prof_tbl + " WHERE profile_id = 0;");
    });

    {
        auto conn = connect_pg(url_);
        reset_all_program_tables(conn.get());
        {
            PostgreSQLProgramTransitionStore seed(url_, v3_store_options());
            (void)seed;
        }
        const auto before_rows = snapshot_all_program_tables(conn.get());
        auto       bad_cfg     = rv3::schema_data().configuration;
        bad_cfg.write_format   = 99;
        try {
            (void)ensure_v3_schema(conn.get(), bad_cfg, true);
            FAIL() << "Expected PostgresV3Error(InvalidWriteFormat)";
        } catch (const PostgresV3Error& err) {
            EXPECT_EQ(err.reason(), PostgresV3ErrorReason::InvalidWriteFormat);
        }
        EXPECT_EQ(PQtransactionStatus(conn.get()), PQTRANS_IDLE);
        EXPECT_EQ(snapshot_all_program_tables(conn.get()), before_rows);
    }
}

TEST_F(PostgresV3SchemaDbTest, EveryOrdinalFenceAndSequenceCheckRejectsZeroAndNegativeValues) {
    {
        PostgreSQLProgramTransitionStore store(url_, v3_store_options());
        (void)store;
    }

    auto conn = connect_pg(url_);
    const std::string pfx(schema::kTablePrefix);

    auto insert_returning_i64 = [&](const std::string& sql) -> std::string {
        const auto res = exec_pg(conn.get(), sql);
        if (PQntuples(res.get()) != 1) throw std::runtime_error("Expected 1 row returning ordinal");
        return std::string(PQgetvalue(res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(res.get(), 0, 0)));
    };

    const std::string own1 =
        insert_returning_i64("INSERT INTO " + pfx + "owner(owner_scope) VALUES('chk-owner') RETURNING ordinal");
    const std::string lin1 = insert_returning_i64("INSERT INTO " + pfx + "lineage(owner_ordinal, lineage_id) VALUES(" +
                                                  own1 + ", 'chk-lin') RETURNING ordinal");
    const std::string run1 =
        insert_returning_i64("INSERT INTO " + pfx + "run(owner_ordinal, run_id, lineage_ordinal) VALUES(" + own1 +
                             ", 'chk-run', " + lin1 + ") RETURNING ordinal");
    const std::string child1 =
        insert_returning_i64("INSERT INTO " + pfx + "run(owner_ordinal, run_id, lineage_ordinal) VALUES(" + own1 +
                             ", 'chk-child', NULL) RETURNING ordinal");

    exec_pg(conn.get(), "INSERT INTO " + pfx + "run_segment(owner_ordinal, run_ordinal, sequence, header, body, peers) "
                        "VALUES(" + own1 + ", " + run1 + ", 1, '\\x01'::bytea, '\\x02'::bytea, NULL), "
                        "(" + own1 + ", " + run1 + ", 5, '\\x01'::bytea, '\\x02'::bytea, NULL)");
    exec_pg(conn.get(),
            "INSERT INTO " + pfx +
                "lineage_segment(owner_ordinal, lineage_ordinal, sequence, generation_ordinal, header, body, peers) "
                "VALUES(" +
                own1 + ", " + lin1 + ", 1, 1, '\\x01'::bytea, '\\x02'::bytea, NULL)");
    exec_pg(conn.get(),
            "INSERT INTO " + pfx +
                "relation_segment(owner_ordinal, parent_run_ordinal, sequence, child_run_ordinal, header, body, peers) "
                "VALUES(" +
                own1 + ", " + run1 + ", 1, " + child1 + ", '\\x01'::bytea, '\\x02'::bytea, NULL)");

    exec_pg(conn.get(), "BEGIN");
    const auto check_sqlstate = [&](const std::string& sql, std::string_view expected_sqlstate) {
        exec_pg(conn.get(), "SAVEPOINT ng_chk_sp");
        PgResultPtr res(PQexec(conn.get(), sql.c_str()));
        ASSERT_NE(res.get(), nullptr) << sql;
        const auto status = PQresultStatus(res.get());
        if (expected_sqlstate.empty()) {
            EXPECT_EQ(status, PGRES_COMMAND_OK) << sql << " err=" << PQresultErrorMessage(res.get());
        } else {
            EXPECT_EQ(status, PGRES_FATAL_ERROR) << sql;
            const char* code = PQresultErrorField(res.get(), PG_DIAG_SQLSTATE);
            EXPECT_EQ(std::string_view(code ? code : ""), expected_sqlstate)
                << sql << " msg=" << PQresultErrorMessage(res.get());
        }
        exec_pg(conn.get(), "ROLLBACK TO SAVEPOINT ng_chk_sp");
        exec_pg(conn.get(), "RELEASE SAVEPOINT ng_chk_sp");
    };

    const auto check_ge_one = [&](const std::string& label, const auto& make_sql, bool nullable = false) {
        SCOPED_TRACE(label);
        check_sqlstate(make_sql("1"), "");
        if (nullable) {
            check_sqlstate(make_sql("NULL"), "");
        }
        check_sqlstate(make_sql("0"), "23514");
        check_sqlstate(make_sql("-1"), "23514");
    };

    // owner (1 column)
    check_ge_one("owner.ordinal", [&](const std::string& v) {
        const std::string ord = (v == "1") ? "100" : v;
        return "INSERT INTO " + pfx + "owner(ordinal, owner_scope) VALUES(" + ord + ", 'chk-own-" + v + "')";
    });

    // lineage (2 columns)
    check_ge_one("lineage.ordinal", [&](const std::string& v) {
        const std::string ord = (v == "1") ? "100" : v;
        return "INSERT INTO " + pfx + "lineage(ordinal, owner_ordinal, lineage_id) VALUES(" + ord + ", " + own1 +
               ", 'chk-lin-" + v + "')";
    });
    check_ge_one("lineage.owner_ordinal", [&](const std::string& v) {
        const std::string own = (v == "1") ? own1 : v;
        return "INSERT INTO " + pfx + "lineage(owner_ordinal, lineage_id) VALUES(" + own + ", 'chk-lin-own-" + v +
               "')";
    });

    // run (3 columns)
    check_ge_one("run.ordinal", [&](const std::string& v) {
        const std::string ord = (v == "1") ? "100" : v;
        return "INSERT INTO " + pfx + "run(ordinal, owner_ordinal, run_id, lineage_ordinal) VALUES(" + ord + ", " +
               own1 + ", 'chk-run-" + v + "', NULL)";
    });
    check_ge_one("run.owner_ordinal", [&](const std::string& v) {
        const std::string own = (v == "1") ? own1 : v;
        return "INSERT INTO " + pfx + "run(owner_ordinal, run_id, lineage_ordinal) VALUES(" + own +
               ", 'chk-run-own-" + v + "', NULL)";
    });
    check_ge_one(
        "run.lineage_ordinal",
        [&](const std::string& v) {
            const std::string target = (v == "1") ? lin1 : v;
            return "INSERT INTO " + pfx + "run(owner_ordinal, run_id, lineage_ordinal) VALUES(" + own1 +
                   ", 'chk-run-lin-" + v + "', " + target + ")";
        },
        true);

    // run_ref (6 >= 1 columns)
    check_ge_one("run_ref.owner_ordinal", [&](const std::string& v) {
        const std::string own = (v == "1") ? own1 : v;
        return "INSERT INTO " + pfx + "run_ref(owner_ordinal, run_ordinal, sequence, fence, head_id) VALUES(" + own +
               ", " + run1 + ", 1, 1, 'h1')";
    });
    check_ge_one("run_ref.run_ordinal", [&](const std::string& v) {
        const std::string r = (v == "1") ? run1 : v;
        return "INSERT INTO " + pfx + "run_ref(owner_ordinal, run_ordinal, sequence, fence, head_id) VALUES(" + own1 +
               ", " + r + ", 1, 1, 'h1')";
    });
    check_ge_one("run_ref.sequence", [&](const std::string& v) {
        return "INSERT INTO " + pfx + "run_ref(owner_ordinal, run_ordinal, sequence, fence, head_id) VALUES(" + own1 +
               ", " + run1 + ", " + v + ", 1, 'h1')";
    });
    check_ge_one("run_ref.fence", [&](const std::string& v) {
        return "INSERT INTO " + pfx + "run_ref(owner_ordinal, run_ordinal, sequence, fence, head_id) VALUES(" + own1 +
               ", " + run1 + ", 1, " + v + ", 'h1')";
    });
    check_ge_one("run_ref.lease_segment_sequence", [&](const std::string& v) {
        return "INSERT INTO " + pfx +
               "run_ref(owner_ordinal, run_ordinal, sequence, fence, head_id, lease_id, lease_segment_sequence) "
               "VALUES(" +
               own1 + ", " + run1 + ", 5, 1, 'h1', 'lease-1', " + v + ")";
    });
    check_ge_one(
        "run_ref.latest_command_sequence",
        [&](const std::string& v) {
            return "INSERT INTO " + pfx +
                   "run_ref(owner_ordinal, run_ordinal, sequence, fence, head_id, latest_command_sequence) VALUES(" +
                   own1 + ", " + run1 + ", 5, 1, 'h1', " + v + ")";
        },
        true);

    // lineage_ref (3 columns)
    check_ge_one("lineage_ref.owner_ordinal", [&](const std::string& v) {
        const std::string own = (v == "1") ? own1 : v;
        return "INSERT INTO " + pfx + "lineage_ref(owner_ordinal, lineage_ordinal, sequence, head_id) VALUES(" + own +
               ", " + lin1 + ", 1, 'h1')";
    });
    check_ge_one("lineage_ref.lineage_ordinal", [&](const std::string& v) {
        const std::string lin = (v == "1") ? lin1 : v;
        return "INSERT INTO " + pfx + "lineage_ref(owner_ordinal, lineage_ordinal, sequence, head_id) VALUES(" + own1 +
               ", " + lin + ", 1, 'h1')";
    });
    check_ge_one("lineage_ref.sequence", [&](const std::string& v) {
        return "INSERT INTO " + pfx + "lineage_ref(owner_ordinal, lineage_ordinal, sequence, head_id) VALUES(" + own1 +
               ", " + lin1 + ", " + v + ", 'h1')";
    });

    // relation_ref (3 columns)
    check_ge_one("relation_ref.owner_ordinal", [&](const std::string& v) {
        const std::string own = (v == "1") ? own1 : v;
        return "INSERT INTO " + pfx + "relation_ref(owner_ordinal, parent_run_ordinal, sequence, head_id) VALUES(" +
               own + ", " + run1 + ", 1, 'h1')";
    });
    check_ge_one("relation_ref.parent_run_ordinal", [&](const std::string& v) {
        const std::string r = (v == "1") ? run1 : v;
        return "INSERT INTO " + pfx + "relation_ref(owner_ordinal, parent_run_ordinal, sequence, head_id) VALUES(" +
               own1 + ", " + r + ", 1, 'h1')";
    });
    check_ge_one("relation_ref.sequence", [&](const std::string& v) {
        return "INSERT INTO " + pfx + "relation_ref(owner_ordinal, parent_run_ordinal, sequence, head_id) VALUES(" +
               own1 + ", " + run1 + ", " + v + ", 'h1')";
    });

    // run_segment (3 columns)
    check_ge_one("run_segment.owner_ordinal", [&](const std::string& v) {
        const std::string own = (v == "1") ? own1 : v;
        return "INSERT INTO " + pfx + "run_segment(owner_ordinal, run_ordinal, sequence, header, body) VALUES(" + own +
               ", " + run1 + ", 2, '\\x01'::bytea, '\\x02'::bytea)";
    });
    check_ge_one("run_segment.run_ordinal", [&](const std::string& v) {
        const std::string r = (v == "1") ? run1 : v;
        return "INSERT INTO " + pfx + "run_segment(owner_ordinal, run_ordinal, sequence, header, body) VALUES(" + own1 +
               ", " + r + ", 2, '\\x01'::bytea, '\\x02'::bytea)";
    });
    check_ge_one("run_segment.sequence", [&](const std::string& v) {
        const std::string seq = (v == "1") ? "2" : v;
        return "INSERT INTO " + pfx + "run_segment(owner_ordinal, run_ordinal, sequence, header, body) VALUES(" + own1 +
               ", " + run1 + ", " + seq + ", '\\x01'::bytea, '\\x02'::bytea)";
    });

    // lineage_segment (4 columns)
    check_ge_one("lineage_segment.owner_ordinal", [&](const std::string& v) {
        const std::string own = (v == "1") ? own1 : v;
        return "INSERT INTO " + pfx +
               "lineage_segment(owner_ordinal, lineage_ordinal, sequence, header, body) VALUES(" + own + ", " + lin1 +
               ", 2, '\\x01'::bytea, '\\x02'::bytea)";
    });
    check_ge_one("lineage_segment.lineage_ordinal", [&](const std::string& v) {
        const std::string lin = (v == "1") ? lin1 : v;
        return "INSERT INTO " + pfx +
               "lineage_segment(owner_ordinal, lineage_ordinal, sequence, header, body) VALUES(" + own1 + ", " + lin +
               ", 2, '\\x01'::bytea, '\\x02'::bytea)";
    });
    check_ge_one("lineage_segment.sequence", [&](const std::string& v) {
        const std::string seq = (v == "1") ? "2" : v;
        return "INSERT INTO " + pfx + "lineage_segment(owner_ordinal, lineage_ordinal, sequence, header, body) VALUES(" +
               own1 + ", " + lin1 + ", " + seq + ", '\\x01'::bytea, '\\x02'::bytea)";
    });
    check_ge_one(
        "lineage_segment.generation_ordinal",
        [&](const std::string& v) {
            return "INSERT INTO " + pfx +
                   "lineage_segment(owner_ordinal, lineage_ordinal, sequence, generation_ordinal, header, body) VALUES(" +
                   own1 + ", " + lin1 + ", 2, " + v + ", '\\x01'::bytea, '\\x02'::bytea)";
        },
        true);

    // relation_segment (4 columns)
    check_ge_one("relation_segment.owner_ordinal", [&](const std::string& v) {
        const std::string own = (v == "1") ? own1 : v;
        return "INSERT INTO " + pfx +
               "relation_segment(owner_ordinal, parent_run_ordinal, sequence, header, body) VALUES(" + own + ", " +
               run1 + ", 2, '\\x01'::bytea, '\\x02'::bytea)";
    });
    check_ge_one("relation_segment.parent_run_ordinal", [&](const std::string& v) {
        const std::string r = (v == "1") ? run1 : v;
        return "INSERT INTO " + pfx +
               "relation_segment(owner_ordinal, parent_run_ordinal, sequence, header, body) VALUES(" + own1 + ", " + r +
               ", 2, '\\x01'::bytea, '\\x02'::bytea)";
    });
    check_ge_one("relation_segment.sequence", [&](const std::string& v) {
        const std::string seq = (v == "1") ? "2" : v;
        return "INSERT INTO " + pfx +
               "relation_segment(owner_ordinal, parent_run_ordinal, sequence, header, body) VALUES(" + own1 + ", " +
               run1 + ", " + seq + ", '\\x01'::bytea, '\\x02'::bytea)";
    });
    check_ge_one(
        "relation_segment.child_run_ordinal",
        [&](const std::string& v) {
            const std::string target = (v == "1") ? child1 : v;
            return "INSERT INTO " + pfx +
                   "relation_segment(owner_ordinal, parent_run_ordinal, sequence, child_run_ordinal, header, body) "
                   "VALUES(" +
                   own1 + ", " + run1 + ", 2, " + target + ", '\\x01'::bytea, '\\x02'::bytea)";
        },
        true);

    // effect_id_index, capsule_index, synthesis_head_index (3 columns each)
    for (const std::string idx_tbl : {"effect_id_index", "capsule_index", "synthesis_head_index"}) {
        check_ge_one(idx_tbl + ".owner_ordinal", [&](const std::string& v) {
            const std::string own = (v == "1") ? own1 : v;
            return "INSERT INTO " + pfx + idx_tbl + "(owner_ordinal, run_ordinal, digest, sequence) VALUES(" + own +
                   ", " + run1 + ", decode(repeat('01', 32), 'hex'), 1)";
        });
        check_ge_one(idx_tbl + ".run_ordinal", [&](const std::string& v) {
            const std::string r = (v == "1") ? run1 : v;
            return "INSERT INTO " + pfx + idx_tbl + "(owner_ordinal, run_ordinal, digest, sequence) VALUES(" + own1 +
                   ", " + r + ", decode(repeat('01', 32), 'hex'), 1)";
        });
        check_ge_one(idx_tbl + ".sequence", [&](const std::string& v) {
            return "INSERT INTO " + pfx + idx_tbl + "(owner_ordinal, run_ordinal, digest, sequence) VALUES(" + own1 +
                   ", " + run1 + ", decode(repeat('01', 32), 'hex'), " + v + ")";
        });
    }

    // generation_index (6 columns)
    check_ge_one("generation_index.owner_ordinal", [&](const std::string& v) {
        const std::string own = (v == "1") ? own1 : v;
        return "INSERT INTO " + pfx +
               "generation_index(owner_ordinal, lineage_ordinal, generation_ordinal, lineage_segment_sequence, "
               "run_ordinal, run_segment_sequence) VALUES(" +
               own + ", " + lin1 + ", 1, 1, " + run1 + ", 1)";
    });
    check_ge_one("generation_index.lineage_ordinal", [&](const std::string& v) {
        const std::string lin = (v == "1") ? lin1 : v;
        return "INSERT INTO " + pfx +
               "generation_index(owner_ordinal, lineage_ordinal, generation_ordinal, lineage_segment_sequence, "
               "run_ordinal, run_segment_sequence) VALUES(" +
               own1 + ", " + lin + ", 1, 1, " + run1 + ", 1)";
    });
    check_ge_one("generation_index.generation_ordinal", [&](const std::string& v) {
        return "INSERT INTO " + pfx +
               "generation_index(owner_ordinal, lineage_ordinal, generation_ordinal, lineage_segment_sequence, "
               "run_ordinal, run_segment_sequence) VALUES(" +
               own1 + ", " + lin1 + ", " + v + ", 1, " + run1 + ", 1)";
    });
    check_ge_one("generation_index.lineage_segment_sequence", [&](const std::string& v) {
        return "INSERT INTO " + pfx +
               "generation_index(owner_ordinal, lineage_ordinal, generation_ordinal, lineage_segment_sequence, "
               "run_ordinal, run_segment_sequence) VALUES(" +
               own1 + ", " + lin1 + ", 1, " + v + ", " + run1 + ", 1)";
    });
    check_ge_one("generation_index.run_ordinal", [&](const std::string& v) {
        const std::string r = (v == "1") ? run1 : v;
        return "INSERT INTO " + pfx +
               "generation_index(owner_ordinal, lineage_ordinal, generation_ordinal, lineage_segment_sequence, "
               "run_ordinal, run_segment_sequence) VALUES(" +
               own1 + ", " + lin1 + ", 1, 1, " + r + ", 1)";
    });
    check_ge_one("generation_index.run_segment_sequence", [&](const std::string& v) {
        return "INSERT INTO " + pfx +
               "generation_index(owner_ordinal, lineage_ordinal, generation_ordinal, lineage_segment_sequence, "
               "run_ordinal, run_segment_sequence) VALUES(" +
               own1 + ", " + lin1 + ", 1, 1, " + run1 + ", " + v + ")";
    });

    // child_index (4 columns)
    check_ge_one("child_index.owner_ordinal", [&](const std::string& v) {
        const std::string own = (v == "1") ? own1 : v;
        return "INSERT INTO " + pfx +
               "child_index(owner_ordinal, parent_run_ordinal, child_run_ordinal, sequence) VALUES(" + own + ", " +
               run1 + ", " + child1 + ", 1)";
    });
    check_ge_one("child_index.parent_run_ordinal", [&](const std::string& v) {
        const std::string r = (v == "1") ? run1 : v;
        return "INSERT INTO " + pfx +
               "child_index(owner_ordinal, parent_run_ordinal, child_run_ordinal, sequence) VALUES(" + own1 + ", " +
               r + ", " + child1 + ", 1)";
    });
    check_ge_one("child_index.child_run_ordinal", [&](const std::string& v) {
        const std::string c = (v == "1") ? child1 : v;
        return "INSERT INTO " + pfx +
               "child_index(owner_ordinal, parent_run_ordinal, child_run_ordinal, sequence) VALUES(" + own1 + ", " +
               run1 + ", " + c + ", 1)";
    });
    check_ge_one("child_index.sequence", [&](const std::string& v) {
        return "INSERT INTO " + pfx +
               "child_index(owner_ordinal, parent_run_ordinal, child_run_ordinal, sequence) VALUES(" + own1 + ", " +
               run1 + ", " + child1 + ", " + v + ")";
    });

    // Additional CHECK and FK checks.
    check_sqlstate("INSERT INTO " + pfx + "store_header(id, format_version, write_format, metadata_version) VALUES(2, 3, 2, 1)",
                   "23514");
    check_sqlstate("UPDATE " + pfx + "store_header SET write_format = 9 WHERE id = 1", "23514");
    check_sqlstate(
        "INSERT INTO " + pfx + "run_ref(owner_ordinal, run_ordinal, sequence, fence, head_id, from_v2) VALUES(" +
            own1 + ", " + run1 + ", 1, 1, 'h1', 2)",
        "23514");
    check_sqlstate(
        "INSERT INTO " + pfx + "lineage_ref(owner_ordinal, lineage_ordinal, sequence, head_id, from_v2) VALUES(" +
            own1 + ", " + lin1 + ", 1, 'h1', 2)",
        "23514");
    check_sqlstate(
        "INSERT INTO " + pfx + "relation_ref(owner_ordinal, parent_run_ordinal, sequence, head_id, from_v2) VALUES(" +
            own1 + ", " + run1 + ", 1, 'h1', 2)",
        "23514");
    check_sqlstate(
        "INSERT INTO " + pfx + "run_ref(owner_ordinal, run_ordinal, sequence, fence, head_id, lease_id, lease_segment_sequence) "
        "VALUES(" +
            own1 + ", " + run1 + ", 1, 1, 'h1', 'lease-only', NULL)",
        "23514");
    check_sqlstate(
        "INSERT INTO " + pfx + "run_ref(owner_ordinal, run_ordinal, sequence, fence, head_id, lease_id, lease_segment_sequence) "
        "VALUES(" +
            own1 + ", " + run1 + ", 1, 1, 'h1', NULL, 1)",
        "23514");
    check_sqlstate(
        "INSERT INTO " + pfx + "run_ref(owner_ordinal, run_ordinal, sequence, fence, head_id, lease_id, lease_segment_sequence) "
        "VALUES(" +
            own1 + ", " + run1 + ", 1, 1, 'h1', 'lease-1', 2)",
        "23514");
    check_sqlstate(
        "INSERT INTO " + pfx + "run_ref(owner_ordinal, run_ordinal, sequence, fence, head_id, latest_command_sequence) "
        "VALUES(" +
            own1 + ", " + run1 + ", 1, 1, 'h1', 2)",
        "23514");
    check_sqlstate("INSERT INTO " + pfx + "run_ref(owner_ordinal, run_ordinal, sequence, fence, head_id) VALUES(99999, " +
                       run1 + ", 1, 1, 'h1')",
                   "23503");

    exec_pg(conn.get(), "ROLLBACK");

    // IDENTITY ordinal allocation across rolled-back and concurrent owner insertions.
    auto conn2 = connect_pg(url_);
    exec_pg(conn.get(), "BEGIN");
    const auto rb_ord = std::stoll(
        insert_returning_i64("INSERT INTO " + pfx + "owner(owner_scope) VALUES('rb-owner') RETURNING ordinal"));
    EXPECT_GE(rb_ord, 1);
    exec_pg(conn.get(), "ROLLBACK");

    exec_pg(conn.get(), "BEGIN");
    exec_pg(conn2.get(), "BEGIN");
    const auto ord_c1 = std::stoll(
        insert_returning_i64("INSERT INTO " + pfx + "owner(owner_scope) VALUES('owner-c1') RETURNING ordinal"));
    const auto ord_c2 = std::stoll(std::string(PQgetvalue(
        exec_pg(conn2.get(), "INSERT INTO " + pfx + "owner(owner_scope) VALUES('owner-c2') RETURNING ordinal").get(),
        0, 0)));
    exec_pg(conn2.get(), "COMMIT");
    exec_pg(conn.get(), "COMMIT");
    EXPECT_GE(ord_c1, 1);
    EXPECT_GE(ord_c2, 1);
    EXPECT_NE(ord_c1, ord_c2);
}

TEST_F(PostgresV3SchemaDbTest, RoleWithoutCreatePrivilegeOpensOlderWriteFormatStore) {
    auto admin = connect_pg(url_);
    require_test_database(admin.get());
    if (!connecting_user_may_manage_roles(admin.get())) {
        GTEST_SKIP() << "the connecting PostgreSQL user has neither CREATEROLE nor superuser; "
                        "this test creates and drops a role.";
    }
    const std::string role_name   = process_unique_identifier(admin.get(), "ng_v2_dml_only_role");
    const std::string schema_name = process_unique_identifier(admin.get(), "ng_v2_dml_only_schema");
    const std::string role_sql    = quoted_identifier(admin.get(), role_name);
    const std::string schema_sql  = quoted_identifier(admin.get(), schema_name);

    struct RoleAndSchemaCleanup {
        PGconn*     conn = nullptr;
        std::string schema_sql;
        std::string role_sql;
        ~RoleAndSchemaCleanup() {
            if (!conn || PQstatus(conn) != CONNECTION_OK) return;
            PQclear(PQexec(conn, ("DROP SCHEMA IF EXISTS " + schema_sql + " CASCADE;").c_str()));
            PQclear(PQexec(conn, ("DROP ROLE IF EXISTS " + role_sql + ";").c_str()));
        }
    } cleanup{admin.get(), schema_sql, role_sql};

    exec_pg(admin.get(), "DROP SCHEMA IF EXISTS " + schema_sql + " CASCADE;");
    exec_pg(admin.get(), "DROP ROLE IF EXISTS " + role_sql + ";");
    exec_pg(admin.get(), "CREATE SCHEMA " + schema_sql + ";");

    const std::string admin_schema_url = append_pg_options(url_, "-c search_path=" + schema_name);
    {
        PostgreSQLProgramTransitionStore seed_v2(admin_schema_url, v2_store_options());
        (void)seed_v2;
    }
    {
        auto schema_conn = connect_pg(admin_schema_url.c_str());
        for (const auto drop_sql : schema::kDropTableStatements) {
            exec_pg(schema_conn.get(), drop_sql);
        }
    }

    exec_pg(admin.get(), "CREATE ROLE " + role_sql + " NOLOGIN NOSUPERUSER NOCREATEDB NOCREATEROLE;");
    exec_pg(admin.get(), "GRANT " + role_sql + " TO CURRENT_USER;");
    exec_pg(admin.get(), "GRANT USAGE ON SCHEMA " + schema_sql + " TO " + role_sql + ";");
    exec_pg(admin.get(),
            "GRANT SELECT, INSERT, UPDATE, DELETE ON ALL TABLES IN SCHEMA " + schema_sql + " TO " + role_sql + ";");
    exec_pg(admin.get(),
            "GRANT USAGE, SELECT ON ALL SEQUENCES IN SCHEMA " + schema_sql + " TO " + role_sql + ";");

    const std::string dml_url =
        append_pg_options(url_, "-c search_path=" + schema_name + " -c role=" + role_name);
    {
        auto probe = connect_pg(dml_url.c_str());
        const auto res = exec_pg(
            probe.get(),
            "SELECT current_user::text, current_schema()::text, "
            "has_schema_privilege(current_user, current_schema(), 'CREATE')");
        ASSERT_EQ(PQntuples(res.get()), 1);
        EXPECT_EQ(std::string_view(PQgetvalue(res.get(), 0, 0),
                                   static_cast<std::size_t>(PQgetlength(res.get(), 0, 0))),
                  role_name);
        EXPECT_EQ(std::string_view(PQgetvalue(res.get(), 0, 1),
                                   static_cast<std::size_t>(PQgetlength(res.get(), 0, 1))),
                  schema_name);
        EXPECT_EQ(std::string_view(PQgetvalue(res.get(), 0, 2),
                                   static_cast<std::size_t>(PQgetlength(res.get(), 0, 2))),
                  "f");
        PgResultPtr create_res(PQexec(probe.get(), "CREATE TABLE forbidden_probe (id BIGINT)"));
        ASSERT_NE(create_res.get(), nullptr);
        EXPECT_EQ(PQresultStatus(create_res.get()), PGRES_FATAL_ERROR);
        const char* code = PQresultErrorField(create_res.get(), PG_DIAG_SQLSTATE);
        EXPECT_EQ(std::string_view(code ? code : ""), "42501");
    }

    EXPECT_THROW((void)PostgreSQLProgramTransitionStore(dml_url, v3_store_options()), std::runtime_error);

    PostgreSQLProgramTransitionStore dml_store(dml_url, v2_store_options());
    const auto pub = first_pub("run-dml-v2", parent_budget(), 10);
    ASSERT_EQ(dml_store.compare_publish_sync(kOwner, {}, 1, pub), ProgramTransitionPublishResult::Published);
    const auto loaded = dml_store.load_sync(kOwner, "run-dml-v2");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->id(), pub.run_record.id());
}

TEST_F(PostgresV3SchemaDbTest, OlderFormatOpenNamesTheMissingPrivilegeWhenTheV3HeaderTablesAreUnreadable) {
    auto admin = connect_pg(url_);
    require_test_database(admin.get());
    if (!connecting_user_may_manage_roles(admin.get())) {
        GTEST_SKIP() << "the connecting PostgreSQL user has neither CREATEROLE nor superuser; "
                        "this test creates and drops a role.";
    }
    const std::string role_name   = process_unique_identifier(admin.get(), "ng_v3_unreadable_role");
    const std::string schema_name = process_unique_identifier(admin.get(), "ng_v3_unreadable_schema");
    const std::string role_sql    = quoted_identifier(admin.get(), role_name);
    const std::string schema_sql  = quoted_identifier(admin.get(), schema_name);

    struct RoleAndSchemaCleanup {
        PGconn*     conn = nullptr;
        std::string schema_sql;
        std::string role_sql;
        ~RoleAndSchemaCleanup() {
            if (!conn || PQstatus(conn) != CONNECTION_OK) return;
            PQclear(PQexec(conn, ("DROP SCHEMA IF EXISTS " + schema_sql + " CASCADE;").c_str()));
            PQclear(PQexec(conn, ("DROP ROLE IF EXISTS " + role_sql + ";").c_str()));
        }
    } cleanup{admin.get(), schema_sql, role_sql};

    exec_pg(admin.get(), "DROP SCHEMA IF EXISTS " + schema_sql + " CASCADE;");
    exec_pg(admin.get(), "DROP ROLE IF EXISTS " + role_sql + ";");
    exec_pg(admin.get(), "CREATE SCHEMA " + schema_sql + ";");

    const std::string admin_schema_url = append_pg_options(url_, "-c search_path=" + schema_name);
    {
        PostgreSQLProgramTransitionStore seed_v3(admin_schema_url, v3_store_options());
        (void)seed_v3;
    }

    exec_pg(admin.get(), "CREATE ROLE " + role_sql + " NOLOGIN NOSUPERUSER NOCREATEDB NOCREATEROLE;");
    exec_pg(admin.get(), "GRANT " + role_sql + " TO CURRENT_USER;");
    exec_pg(admin.get(), "GRANT USAGE ON SCHEMA " + schema_sql + " TO " + role_sql + ";");
    exec_pg(admin.get(),
            "GRANT SELECT, INSERT, UPDATE, DELETE ON ALL TABLES IN SCHEMA " + schema_sql + " TO " + role_sql + ";");
    exec_pg(admin.get(),
            "GRANT USAGE, SELECT ON ALL SEQUENCES IN SCHEMA " + schema_sql + " TO " + role_sql + ";");
    for (const auto table : {schema::kStoreHeaderTableName, schema::kCodecProfileTableName}) {
        exec_pg(admin.get(), "REVOKE ALL ON " + schema_sql + "." + std::string(table) + " FROM " + role_sql + ";");
    }

    const std::string role_url =
        append_pg_options(url_, "-c search_path=" + schema_name + " -c role=" + role_name);
    for (const bool pipelined : {true, false}) {
        auto options         = v2_store_options();
        options.use_pipeline = pipelined;
        try {
            PostgreSQLProgramTransitionStore refused(role_url, options);
            FAIL() << "Expected PostgresV3Error(MissingPrivilege), pipelined=" << pipelined;
        } catch (const PostgresV3Error& err) {
            EXPECT_EQ(err.reason(), PostgresV3ErrorReason::MissingPrivilege) << "pipelined=" << pipelined;
            const std::string what = err.what();
            EXPECT_NE(what.find("SELECT"), std::string::npos) << what;
            EXPECT_NE(what.find(std::string(schema::kStoreHeaderTableName)), std::string::npos) << what;
            EXPECT_NE(what.find(std::string(schema::kCodecProfileTableName)), std::string::npos) << what;
        }
    }

    // With the privilege granted the same role opens the store.
    for (const auto table : {schema::kStoreHeaderTableName, schema::kCodecProfileTableName}) {
        exec_pg(admin.get(), "GRANT SELECT ON " + schema_sql + "." + std::string(table) + " TO " + role_sql + ";");
    }
    PostgreSQLProgramTransitionStore granted(role_url, v2_store_options());
    EXPECT_EQ(granted.statements_sent(), 0u);
}

TEST_F(PostgresV3SchemaDbTest, LegacyRelationMigrationLockIsOutsideTheOwnerLockKeySpace) {
    // An owner whose scope equals the migration's key holds the owner lock for that text. Opening a store must not wait
    // for it: the migration takes its lock in the two-integer key space, which an owner lock never occupies.
    const std::string locked_timeout_url = append_pg_options(url_, "-c lock_timeout=2000");
    for (const bool v3_format : {false, true}) {
        {
            auto reset_conn = connect_pg(url_);
            reset_all_program_tables(reset_conn.get());
        }
        auto owner_conn = connect_pg(url_);
        exec_pg(owner_conn.get(), "BEGIN");
        exec_pg_params(owner_conn.get(), "SELECT pg_advisory_xact_lock(hashtextextended($1, 0))",
                       {std::string(schema::kLegacyRelationMigrationLockKey)});
        if (v3_format) {
            PostgreSQLProgramTransitionStore opened(locked_timeout_url, v3_store_options());
            EXPECT_EQ(opened.statements_sent(), 0u);
        } else {
            PostgreSQLProgramTransitionStore opened(locked_timeout_url, v2_store_options());
            EXPECT_EQ(opened.statements_sent(), 0u);
        }
        exec_pg(owner_conn.get(), "ROLLBACK");
    }
}

TEST_F(PostgresV3SchemaDbTest, PostgreSqlProgramTableResetDropsAllV3Tables) {
    {
        auto conn = connect_pg(url_);
        (void)ensure_v3_schema(conn.get());
        exec_pg(conn.get(), "UPDATE " + std::string(schema::kStoreHeaderTableName) + " SET format_version = 99;");
    }

    neograph::program::test_support::detail::reset_postgres_program_tables(url_);

    {
        auto conn = connect_pg(url_);
        for (const auto& tbl : schema::kTables) {
            EXPECT_FALSE(pg_table_exists(conn.get(), tbl.sql_name)) << tbl.sql_name;
        }
    }

    PostgreSQLProgramTransitionStore reopened(url_, v3_store_options());
    (void)reopened;
}

TEST_F(PostgresV3SchemaDbTest, ConcurrentFirstV3OpensSucceedUnderRepeatableReadDefaultIsolation) {
    const std::string rr_url = append_pg_options(url_, "-c default_transaction_isolation=repeatable\\ read");
    {
        auto probe = connect_pg(rr_url.c_str());
        const auto iso = exec_pg(probe.get(), "SHOW default_transaction_isolation");
        ASSERT_EQ(PQntuples(iso.get()), 1);
        EXPECT_EQ(std::string_view(PQgetvalue(iso.get(), 0, 0),
                                   static_cast<std::size_t>(PQgetlength(iso.get(), 0, 0))),
                  "repeatable read");
    }

    {
        auto tx_conn = connect_pg(rr_url.c_str());
        exec_pg(tx_conn.get(), "BEGIN");
        try {
            (void)ensure_v3_schema(tx_conn.get());
            FAIL() << "Expected PostgresV3Error(TransactionAlreadyActive)";
        } catch (const PostgresV3Error& err) {
            EXPECT_EQ(err.reason(), PostgresV3ErrorReason::TransactionAlreadyActive);
        }
        try {
            (void)inspect_v3_schema_if_present(tx_conn.get());
            FAIL() << "Expected PostgresV3Error(TransactionAlreadyActive)";
        } catch (const PostgresV3Error& err) {
            EXPECT_EQ(err.reason(), PostgresV3ErrorReason::TransactionAlreadyActive);
        }
        exec_pg(tx_conn.get(), "ROLLBACK");
    }

    {
        auto c1 = connect_pg(rr_url.c_str());
        auto c2 = connect_pg(rr_url.c_str());
        std::barrier sync(2);
        std::optional<std::string> err1;
        std::optional<std::string> err2;

        std::thread t1([&] {
            try {
                sync.arrive_and_wait();
                (void)ensure_v3_schema(c1.get());
            } catch (const std::exception& e) {
                err1 = e.what();
            }
        });
        std::thread t2([&] {
            try {
                sync.arrive_and_wait();
                (void)ensure_v3_schema(c2.get());
            } catch (const std::exception& e) {
                err2 = e.what();
            }
        });
        t1.join();
        t2.join();
        EXPECT_FALSE(err1.has_value()) << *err1;
        EXPECT_FALSE(err2.has_value()) << *err2;
    }

    {
        auto admin = connect_pg(url_);
        reset_all_program_tables(admin.get());
        auto c1 = connect_pg(rr_url.c_str());
        auto c2 = connect_pg(rr_url.c_str());
        auto cfg_k1 = rv3::schema_data().configuration;
        cfg_k1.restart_frame_k = 1;
        std::barrier sync(2);
        std::optional<std::string> err1;
        std::optional<std::string> err2;

        std::thread t1([&] {
            try {
                sync.arrive_and_wait();
                (void)ensure_v3_schema(c1.get(), cfg_k1, true);
            } catch (const std::exception& e) {
                err1 = e.what();
            }
        });
        std::thread t2([&] {
            try {
                sync.arrive_and_wait();
                (void)ensure_v3_schema(c2.get());
            } catch (const std::exception& e) {
                err2 = e.what();
            }
        });
        t1.join();
        t2.join();
        EXPECT_FALSE(err1.has_value()) << *err1;
        EXPECT_FALSE(err2.has_value()) << *err2;
    }

    {
        auto admin = connect_pg(url_);
        reset_all_program_tables(admin.get());
        std::barrier sync(2);
        std::optional<std::string> err1;
        std::optional<std::string> err2;

        std::thread t1([&] {
            try {
                sync.arrive_and_wait();
                PostgreSQLProgramTransitionStore s1(rr_url, v3_store_options());
                (void)s1;
            } catch (const std::exception& e) {
                err1 = e.what();
            }
        });
        std::thread t2([&] {
            try {
                sync.arrive_and_wait();
                PostgreSQLProgramTransitionStore s2(rr_url, v3_store_options());
                (void)s2;
            } catch (const std::exception& e) {
                err2 = e.what();
            }
        });
        t1.join();
        t2.join();
        EXPECT_FALSE(err1.has_value()) << *err1;
        EXPECT_FALSE(err2.has_value()) << *err2;
    }
}

TEST_F(PostgresV3SchemaDbTest, OlderWriteFormatOpenSendsOneExistenceProbeAndNoDdlOrSchemaLock) {
    EXPECT_EQ(PostgreSQLProgramTransitionStore::default_write_format(), schema::kV3WriteFormat);
    EXPECT_EQ(PostgreSQLProgramTransitionStore::Options{}.write_format,
              PostgreSQLProgramTransitionStore::default_write_format());

    for (const std::int64_t bad_format :
         {schema::kV2WriteFormat - 2, schema::kV2WriteFormat - 1, schema::kV3WriteFormat + 1, -schema::kV2WriteFormat}) {
        PostgreSQLProgramTransitionStore::Options bad_opts;
        bad_opts.write_format = bad_format;
        try {
            PostgreSQLProgramTransitionStore bad_store("host=127.0.0.1 port=1 dbname=invalid", bad_opts);
            FAIL() << "Expected PostgresV3Error(InvalidWriteFormat) for write_format=" << bad_format;
        } catch (const PostgresV3Error& err) {
            EXPECT_EQ(err.reason(), PostgresV3ErrorReason::InvalidWriteFormat);
        }
    }

    auto baseline_conn = connect_pg(url_);
    const auto empty_baseline = run_legacy_v2_open_sequence(baseline_conn.get());
    EXPECT_GT(empty_baseline.statements, 0u);
    EXPECT_GT(empty_baseline.round_trips, 0u);

    reset_all_program_tables(baseline_conn.get());
    {
        PostgreSQLProgramTransitionStore older_empty(url_, v2_store_options());
        const auto older_empty_open = store_open_wire_counters(older_empty);
        EXPECT_EQ(older_empty_open.statements, empty_baseline.statements + 1u);
        EXPECT_EQ(older_empty_open.round_trips, empty_baseline.round_trips + 1u);
        EXPECT_EQ(older_empty_open.pipeline_syncs, 0u);
        EXPECT_EQ(older_empty.statements_sent(), 0u);
        EXPECT_EQ(older_empty.pipeline_syncs_sent(), 0u);
        for (const auto& tbl : schema::kTables) {
            EXPECT_FALSE(pg_table_exists(baseline_conn.get(), tbl.sql_name)) << tbl.sql_name;
        }
    }

    const auto seeded_unconditional_ddl = run_legacy_v2_open_sequence(baseline_conn.get());
    const auto seeded_existing_baseline = run_legacy_v2_existing_open_sequence(baseline_conn.get());
    EXPECT_GT(seeded_existing_baseline.statements, 0u);
    EXPECT_GT(seeded_existing_baseline.round_trips, 0u);
    {
        PostgreSQLProgramTransitionStore older_seeded(url_, v2_store_options());
        const auto older_seeded_open = store_open_wire_counters(older_seeded);
        EXPECT_EQ(older_seeded_open.statements, seeded_existing_baseline.statements + 1u);
        EXPECT_EQ(older_seeded_open.round_trips, seeded_existing_baseline.round_trips + 1u);
        EXPECT_LT(older_seeded_open.statements, seeded_unconditional_ddl.statements);
        EXPECT_EQ(older_seeded_open.pipeline_syncs, 0u);
        for (const auto& tbl : schema::kTables) {
            EXPECT_FALSE(pg_table_exists(baseline_conn.get(), tbl.sql_name)) << tbl.sql_name;
        }
    }

    {
        PostgreSQLProgramTransitionStore v3_store(url_, v3_store_options());
        const auto v3_open = store_open_wire_counters(v3_store);
        // The first open of the newer layout is two pipelines, not one: the writes of the second (the header row, the
        // profile rows, COMMIT) depend on what the first one read (which rows exist). The first holds BEGIN, the lock,
        // the presence probe, the guard table, one statement per declared table, the stream guard installer and the two
        // reads; the second holds at least one write and COMMIT. Every statement of both saves its round trip.
        constexpr std::size_t kFirstPipelineFixedStatements = 7;  // BEGIN, lock, probe, guard table, stream guard, two reads
        constexpr std::size_t kSecondPipelineLeastStatements = 3;  // header row, one profile row, COMMIT
        EXPECT_EQ(v3_open.pipeline_syncs, 2u);
        EXPECT_GE(v3_open.statements - v3_open.round_trips,
                  kFirstPipelineFixedStatements + schema::kCreateTableStatements.size() +
                      schema::kCreateIndexStatements.size() + kSecondPipelineLeastStatements -
                      v3_open.pipeline_syncs);
        for (const auto& tbl : schema::kTables) {
            EXPECT_TRUE(pg_table_exists(baseline_conn.get(), tbl.sql_name)) << tbl.sql_name;
        }
    }

    auto cfg_k1            = rv3::schema_data().configuration;
    cfg_k1.restart_frame_k = 1;
    const auto inspected   = inspect_v3_schema_if_present(baseline_conn.get(), cfg_k1);
    ASSERT_TRUE(inspected.has_value());
    EXPECT_EQ(inspected->stored_write_format, schema::kV3WriteFormat);
    EXPECT_FALSE(inspected->write_profile_id.has_value());
    EXPECT_EQ(PQntuples(exec_pg(baseline_conn.get(), schema::kSelectCodecProfilesSql).get()), 1);

    PostgreSQLProgramTransitionStore older_on_v3(url_, v2_store_options());
    EXPECT_EQ(PQntuples(exec_pg(baseline_conn.get(), schema::kSelectCodecProfilesSql).get()), 1);
}

TEST_F(PostgresV3SchemaDbTest, SchemaAdvisoryLockKeySpaceIsDisjointFromOwnerLocks) {
    auto owner_conn = connect_pg(url_);
    exec_pg(owner_conn.get(), "BEGIN");
    exec_pg_params(owner_conn.get(), "SELECT pg_advisory_xact_lock(hashtextextended($1, 0))",
                   {std::string(schema::kSchemaLockKey)});

    const int owner_pid = PQbackendPID(owner_conn.get());
    const auto owner_lock_rows = exec_pg_params(
        owner_conn.get(),
        "SELECT objsubid FROM pg_locks WHERE pid = $1::int4 AND locktype = 'advisory'",
        {std::to_string(owner_pid)});
    ASSERT_EQ(PQntuples(owner_lock_rows.get()), 1);
    EXPECT_EQ(std::stoll(PQgetvalue(owner_lock_rows.get(), 0, 0)), 1);

    const std::string locked_timeout_url = append_pg_options(url_, "-c lock_timeout=2000");
    PostgreSQLProgramTransitionStore v3_store(locked_timeout_url, v3_store_options());
    {
        auto verify_conn = connect_pg(url_);
        for (const auto& tbl : schema::kTables) {
            EXPECT_TRUE(pg_table_exists(verify_conn.get(), tbl.sql_name)) << tbl.sql_name;
        }
    }

    auto schema_conn = connect_pg(url_);
    exec_pg(schema_conn.get(), "BEGIN");
    exec_pg_params(schema_conn.get(), schema::kAcquireSchemaLockSql,
                   {std::string(schema::kTablePrefix), std::string(schema::kSchemaLockKey)});
    const int schema_pid = PQbackendPID(schema_conn.get());
    const auto schema_lock_rows = exec_pg_params(
        schema_conn.get(),
        "SELECT objsubid FROM pg_locks WHERE pid = $1::int4 AND locktype = 'advisory'",
        {std::to_string(schema_pid)});
    ASSERT_EQ(PQntuples(schema_lock_rows.get()), 1);
    EXPECT_EQ(std::stoll(PQgetvalue(schema_lock_rows.get(), 0, 0)), 2);

    const auto owner_still_locked = exec_pg_params(
        owner_conn.get(),
        "SELECT objsubid FROM pg_locks WHERE pid = $1::int4 AND locktype = 'advisory'",
        {std::to_string(owner_pid)});
    ASSERT_EQ(PQntuples(owner_still_locked.get()), 1);
    EXPECT_EQ(std::stoll(PQgetvalue(owner_still_locked.get(), 0, 0)), 1);

    exec_pg(schema_conn.get(), "ROLLBACK");
    exec_pg(owner_conn.get(), "ROLLBACK");
}

TEST(PostgresV3Schema, ProductStatementsNeverNameAnOrdinalOrReadASequence) {
    // The statements the product sends: no insert that names its own ordinal, no read of an identity sequence.
    const std::set<std::string_view> forbidden{"kInsertOwnerExplicitSql",    "kInsertLineageExplicitSql",
                                               "kInsertRunExplicitSql",      "kSelectNextOwnerOrdinalSql",
                                               "kSelectNextLineageOrdinalSql", "kSelectNextRunOrdinalSql"};
    for (const auto& entry : schema::kPreparableStatements) {
        EXPECT_EQ(forbidden.count(entry.name), 0u) << entry.name;
        EXPECT_EQ(entry.sql.find("pg_sequences"), std::string_view::npos) << entry.name;
        EXPECT_EQ(entry.sql.find("setval"), std::string_view::npos) << entry.name;
    }
}

TEST_F(PostgresV3SchemaDbTest, ExplicitIdentityInsertsAdvanceSequencesAndTheInsertReturnsTheAssignedOrdinal) {
    auto conn = connect_pg(url_);
    (void)ensure_v3_schema(conn.get());

    const auto insert_opt_params = [&](std::string_view sql,
                                       const std::vector<std::optional<std::string>>& params) -> std::optional<std::string> {
        std::vector<const char*> ptrs;
        ptrs.reserve(params.size());
        for (const auto& p : params) ptrs.push_back(p ? p->c_str() : nullptr);
        const std::string copy(sql);
        PgResultPtr       res(PQexecParams(conn.get(), copy.c_str(), static_cast<int>(ptrs.size()), nullptr,
                                           ptrs.empty() ? nullptr : ptrs.data(), nullptr, nullptr, 0));
        if (!res) throw std::runtime_error(PQerrorMessage(conn.get()));
        const auto status = PQresultStatus(res.get());
        if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
            throw std::runtime_error(PQresultErrorMessage(res.get()));
        }
        if (status == PGRES_TUPLES_OK && PQntuples(res.get()) == 1) {
            return std::string(PQgetvalue(res.get(), 0, 0),
                               static_cast<std::size_t>(PQgetlength(res.get(), 0, 0)));
        }
        return std::nullopt;
    };

    // Explicit identity inserts for owner, lineage, and run must advance the backing IDENTITY sequence.
    EXPECT_FALSE(insert_opt_params(schema_test::kInsertOwnerExplicitSql, {"1", "owner-a"}).has_value());
    EXPECT_EQ(insert_opt_params(schema::kInsertOwnerSql, {"owner-b"}), std::optional<std::string>{"2"});

    EXPECT_FALSE(insert_opt_params(schema_test::kInsertLineageExplicitSql, {"1", "1", "lin-a"}).has_value());
    EXPECT_EQ(insert_opt_params(schema::kInsertLineageSql, {"1", "lin-b"}), std::optional<std::string>{"2"});

    EXPECT_FALSE(insert_opt_params(schema_test::kInsertRunExplicitSql, {"1", "1", "run-a", std::nullopt}).has_value());
    EXPECT_EQ(insert_opt_params(schema::kInsertRunSql, {"1", "run-b", std::nullopt}), std::optional<std::string>{"2"});

    // The database assigns the ordinals and the insert returns them: a rolled-back insert burns its ordinal, and an
    // explicit insert into a burned gap does not move the sequence back.
    reset_all_program_tables(conn.get());
    (void)ensure_v3_schema(conn.get());
    const PostgresLayoutSource pg_src(conn.get());

    exec_pg(conn.get(), "BEGIN");
    EXPECT_EQ(insert_opt_params(schema::kInsertOwnerSql, {"owner-rb-1"}), std::optional<std::string>{"1"});
    exec_pg(conn.get(), "ROLLBACK");
    EXPECT_EQ(insert_opt_params(schema::kInsertOwnerSql, {"owner-2"}), std::optional<std::string>{"2"});
    exec_pg(conn.get(), "BEGIN");
    EXPECT_EQ(insert_opt_params(schema::kInsertOwnerSql, {"owner-rb-3"}), std::optional<std::string>{"3"});
    exec_pg(conn.get(), "ROLLBACK");

    EXPECT_FALSE(insert_opt_params(schema_test::kInsertOwnerExplicitSql, {"1", "owner-gap-1"}).has_value());
    EXPECT_EQ(insert_opt_params(schema::kInsertOwnerSql, {"owner-4"}), std::optional<std::string>{"4"});

    // No next ordinal is available before the insert, in any space, whatever the role may read.
    for (const auto space : {mv3::OrdinalSpace::Owner, mv3::OrdinalSpace::Run, mv3::OrdinalSpace::Lineage}) {
        try {
            (void)pg_src.next_ordinal(space);
            ADD_FAILURE() << "Expected PostgresV3Error(OrdinalAssignedByDatabase)";
        } catch (const PostgresV3Error& err) {
            EXPECT_EQ(err.reason(), PostgresV3ErrorReason::OrdinalAssignedByDatabase);
        }
    }
}

TEST_F(PostgresV3SchemaDbTest, InsertOwnerWithGcStateAtomicallyCreatesCheckedGcStateAndIsIdempotentOnConflict) {
    auto conn = connect_pg(url_);
    (void)ensure_v3_schema(conn.get());

    const auto first = exec_pg_params(conn.get(), schema::kInsertOwnerWithGcStateSql, {"gc-atomic-owner"});
    ASSERT_EQ(PQntuples(first.get()), 1);
    const std::string ord(PQgetvalue(first.get(), 0, 0), static_cast<std::size_t>(PQgetlength(first.get(), 0, 0)));
    EXPECT_EQ(ord, "1");

    const auto gs1 = exec_pg_params(conn.get(), schema::kSelectGcStateSql, {ord});
    ASSERT_EQ(PQntuples(gs1.get()), 1);
    EXPECT_EQ(std::string(PQgetvalue(gs1.get(), 0, 0)), "0");
    EXPECT_EQ(std::string(PQgetvalue(gs1.get(), 0, 1)), "1");

    (void)exec_pg_params(conn.get(), schema::kBumpGcEpochSql, {ord});

    const auto conflict = exec_pg_params(conn.get(), schema::kInsertOwnerWithGcStateSql, {"gc-atomic-owner"});
    EXPECT_EQ(PQntuples(conflict.get()), 0);

    const auto gs2 = exec_pg_params(conn.get(), schema::kSelectGcStateSql, {ord});
    ASSERT_EQ(PQntuples(gs2.get()), 1);
    EXPECT_EQ(std::string(PQgetvalue(gs2.get(), 0, 0)), "1");
    EXPECT_EQ(std::string(PQgetvalue(gs2.get(), 0, 1)), "1");
}

TEST_F(PostgresV3SchemaDbTest, SegmentHeaderDigestStoreHeaderAndCodecProfileChecksRejectInvalidValues) {
    auto conn = connect_pg(url_);
    (void)ensure_v3_schema(conn.get());
    const std::string pfx(schema::kTablePrefix);

    exec_pg(conn.get(), "INSERT INTO " + pfx + "owner(ordinal, owner_scope) VALUES(1, 'chk2-owner')");
    exec_pg(conn.get(),
            "INSERT INTO " + pfx + "lineage(ordinal, owner_ordinal, lineage_id) VALUES(1, 1, 'chk2-lin')");
    exec_pg(conn.get(),
            "INSERT INTO " + pfx + "run(ordinal, owner_ordinal, run_id, lineage_ordinal) VALUES(1, 1, 'chk2-run', 1)");

    exec_pg(conn.get(), "BEGIN");
    const auto check_sqlstate = [&](const std::string& sql, std::string_view expected_sqlstate) {
        SCOPED_TRACE(sql);
        exec_pg(conn.get(), "SAVEPOINT ng_chk2_sp");
        PgResultPtr res(PQexec(conn.get(), sql.c_str()));
        ASSERT_NE(res.get(), nullptr);
        const auto status = PQresultStatus(res.get());
        if (expected_sqlstate.empty()) {
            EXPECT_EQ(status, PGRES_COMMAND_OK) << PQresultErrorMessage(res.get());
        } else {
            EXPECT_EQ(status, PGRES_FATAL_ERROR);
            const char* code = PQresultErrorField(res.get(), PG_DIAG_SQLSTATE);
            EXPECT_EQ(std::string_view(code ? code : ""), expected_sqlstate) << PQresultErrorMessage(res.get());
        }
        exec_pg(conn.get(), "ROLLBACK TO SAVEPOINT ng_chk2_sp");
        exec_pg(conn.get(), "RELEASE SAVEPOINT ng_chk2_sp");
    };

    check_sqlstate("INSERT INTO " + pfx + "run_segment VALUES (1, 1, 1, ''::bytea, ''::bytea, NULL)", "23514");
    check_sqlstate("INSERT INTO " + pfx + "lineage_segment VALUES (1, 1, 1, NULL, ''::bytea, ''::bytea, NULL)",
                   "23514");
    check_sqlstate("INSERT INTO " + pfx + "relation_segment VALUES (1, 1, 1, NULL, ''::bytea, ''::bytea, NULL)",
                   "23514");

    exec_pg(conn.get(), "INSERT INTO " + pfx + "run_segment VALUES (1, 1, 1, '\\x01'::bytea, ''::bytea, NULL)");
    check_sqlstate("INSERT INTO " + pfx + "effect_id_index VALUES (1, 1, 'bad'::bytea, 1)", "23514");
    check_sqlstate("INSERT INTO " + pfx + "effect_id_index VALUES (1, 1, ''::bytea, 1)", "23514");
    check_sqlstate("INSERT INTO " + pfx + "capsule_index VALUES (1, 1, 'bad'::bytea, 1)", "23514");
    check_sqlstate("INSERT INTO " + pfx + "synthesis_head_index VALUES (1, 1, 'bad'::bytea, 1)", "23514");
    check_sqlstate(
        "INSERT INTO " + pfx + "effect_id_index VALUES (1, 1, decode(repeat('ab', 32), 'hex'), 1)", "");

    check_sqlstate("UPDATE " + pfx + "store_header SET format_version = 0", "23514");
    check_sqlstate("UPDATE " + pfx + "store_header SET metadata_version = 0", "23514");

    check_sqlstate("INSERT INTO " + pfx + "codec_profile VALUES (-1, 1, 1, 0, NULL, NULL, NULL, NULL)", "23514");
    check_sqlstate("INSERT INTO " + pfx + "codec_profile VALUES (99, 0, 1, 0, NULL, NULL, NULL, NULL)", "23514");
    check_sqlstate("INSERT INTO " + pfx + "codec_profile VALUES (99, 1, 0, 0, NULL, NULL, NULL, NULL)", "23514");
    check_sqlstate("INSERT INTO " + pfx + "codec_profile VALUES (99, 1, 1, -1, NULL, NULL, NULL, NULL)", "23514");
    check_sqlstate("INSERT INTO " + pfx + "codec_profile VALUES (99, 1, 1, 0, NULL, NULL, NULL, 0)", "23514");
    exec_pg(conn.get(), "ROLLBACK");
}

TEST_F(PostgresV3SchemaDbTest, OpenWireCountersBelongToEachStoreInstanceAcrossMoves) {
    auto conn = connect_pg(url_);
    reset_all_program_tables(conn.get());

    PostgreSQLProgramTransitionStore older_first(url_, v2_store_options());
    PostgreSQLProgramTransitionStore older_second(url_, v2_store_options());
    PostgreSQLProgramTransitionStore v3_third(url_, v3_store_options());

    const auto c_older_first  = detail::PostgresStoreTestAccess::open_wire_counters(older_first);
    const auto c_older_second = detail::PostgresStoreTestAccess::open_wire_counters(older_second);
    const auto c_v3_third     = detail::PostgresStoreTestAccess::open_wire_counters(v3_third);

    EXPECT_EQ(c_older_first.pipeline_syncs, 0u);
    EXPECT_EQ(c_older_second.pipeline_syncs, 0u);
    EXPECT_GE(c_v3_third.pipeline_syncs, 1u);
    EXPECT_LT(c_older_second.statements, c_older_first.statements);
    EXPECT_LT(c_older_second.statements, c_v3_third.statements);

    PostgreSQLProgramTransitionStore moved_older(std::move(older_second));
    EXPECT_EQ(detail::PostgresStoreTestAccess::open_wire_counters(moved_older).statements,
              c_older_second.statements);
    EXPECT_EQ(detail::PostgresStoreTestAccess::open_wire_counters(moved_older).round_trips,
              c_older_second.round_trips);
    EXPECT_EQ(detail::PostgresStoreTestAccess::open_wire_counters(moved_older).pipeline_syncs,
              c_older_second.pipeline_syncs);
    EXPECT_EQ(detail::PostgresStoreTestAccess::open_wire_counters(older_second).statements, 0u);
    EXPECT_EQ(detail::PostgresStoreTestAccess::open_wire_counters(older_second).round_trips, 0u);
    EXPECT_EQ(detail::PostgresStoreTestAccess::open_wire_counters(older_second).pipeline_syncs, 0u);

    older_first = std::move(v3_third);
    EXPECT_EQ(detail::PostgresStoreTestAccess::open_wire_counters(older_first).statements,
              c_v3_third.statements);
    EXPECT_EQ(detail::PostgresStoreTestAccess::open_wire_counters(older_first).round_trips,
              c_v3_third.round_trips);
    EXPECT_EQ(detail::PostgresStoreTestAccess::open_wire_counters(older_first).pipeline_syncs,
              c_v3_third.pipeline_syncs);
    EXPECT_EQ(detail::PostgresStoreTestAccess::open_wire_counters(v3_third).statements, 0u);
    EXPECT_EQ(detail::PostgresStoreTestAccess::open_wire_counters(v3_third).round_trips, 0u);
    EXPECT_EQ(detail::PostgresStoreTestAccess::open_wire_counters(v3_third).pipeline_syncs, 0u);
    EXPECT_EQ(detail::PostgresStoreTestAccess::open_wire_counters(moved_older).statements,
              c_older_second.statements);
}

TEST_F(PostgresV3SchemaDbTest, RefusesWriteFormatsBelowDeclaredMinimum) {
    const auto& bounds = rv3::schema_data().configuration_bounds.write_format;
    const std::int64_t declared_min =
        bounds.min ? *bounds.min
                   : *std::min_element(bounds.allowed.begin(), bounds.allowed.end());

    auto conn = connect_pg(url_);
    for (const std::int64_t bad_fmt :
         {declared_min - 1, declared_min - 2, std::numeric_limits<std::int64_t>::min()}) {
        PostgreSQLProgramTransitionStore::Options opts;
        opts.write_format = bad_fmt;
        try {
            PostgreSQLProgramTransitionStore bad_store(url_, opts);
            FAIL() << "Expected PostgresV3Error(InvalidWriteFormat) for write_format=" << bad_fmt;
        } catch (const PostgresV3Error& err) {
            EXPECT_EQ(err.reason(), PostgresV3ErrorReason::InvalidWriteFormat);
        }

        auto bad_cfg         = rv3::schema_data().configuration;
        bad_cfg.write_format = bad_fmt;
        try {
            (void)ensure_v3_schema(conn.get(), bad_cfg);
            FAIL() << "Expected PostgresV3Error(InvalidWriteFormat) in ensure_v3_schema";
        } catch (const PostgresV3Error& err) {
            EXPECT_EQ(err.reason(), PostgresV3ErrorReason::InvalidWriteFormat);
        }
        try {
            (void)inspect_open_schema_for_older_format(conn.get(), bad_cfg);
            FAIL() << "Expected PostgresV3Error(InvalidWriteFormat) in inspect_open_schema_for_older_format";
        } catch (const PostgresV3Error& err) {
            EXPECT_EQ(err.reason(), PostgresV3ErrorReason::InvalidWriteFormat);
        }
    }
}

TEST_F(PostgresV3SchemaDbTest, OlderFormatOpenCatalogRelationsMatchDeclarationAndDroppedIndexRerunsCreation) {
    constexpr std::string_view kIsolatedSchema = "ng_older_open_catalog_check";
    struct SchemaCleanup {
        PGconn*          conn;
        std::string_view schema_name;
        ~SchemaCleanup() {
            if (conn && PQstatus(conn) == CONNECTION_OK) {
                PQclear(PQexec(conn, ("DROP SCHEMA IF EXISTS " + std::string(schema_name) + " CASCADE").c_str()));
            }
        }
    };

    auto          admin_conn = connect_pg(url_);
    SchemaCleanup cleanup{admin_conn.get(), kIsolatedSchema};
    exec_pg(admin_conn.get(), "DROP SCHEMA IF EXISTS " + std::string(kIsolatedSchema) + " CASCADE");
    exec_pg(admin_conn.get(), "CREATE SCHEMA " + std::string(kIsolatedSchema));

    const std::string schema_url = append_pg_options(url_, "-c search_path=" + std::string(kIsolatedSchema));
    {
        PostgreSQLProgramTransitionStore first_open(schema_url, v2_store_options());
        EXPECT_FALSE(detail::PostgresStoreTestAccess::has_v3_bootstrap(first_open));
    }

    const auto tbl_res = exec_pg_params(
        admin_conn.get(),
        "SELECT c.relname FROM pg_catalog.pg_class c "
        "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = $1::text AND c.relkind = 'r' ORDER BY c.relname ASC",
        {std::string(kIsolatedSchema)});
    std::vector<std::string> catalog_tables;
    for (int i = 0; i < PQntuples(tbl_res.get()); ++i) {
        catalog_tables.emplace_back(PQgetvalue(tbl_res.get(), i, 0),
                                    static_cast<std::size_t>(PQgetlength(tbl_res.get(), i, 0)));
    }

    std::vector<std::string> declared_tables;
    declared_tables.emplace_back(schema::kCasGuardTableName);
    for (const auto name : schema::kLegacyV2Tables) {
        declared_tables.emplace_back(name);
    }
    std::sort(declared_tables.begin(), declared_tables.end());
    EXPECT_EQ(catalog_tables, declared_tables);

    const auto idx_res = exec_pg_params(
        admin_conn.get(),
        "SELECT c.relname FROM pg_catalog.pg_class c "
        "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = $1::text AND c.relkind = 'i' "
        "AND NOT EXISTS (SELECT 1 FROM pg_catalog.pg_constraint con WHERE con.conindid = c.oid) "
        "ORDER BY c.relname ASC",
        {std::string(kIsolatedSchema)});
    std::vector<std::string> catalog_indexes;
    for (int i = 0; i < PQntuples(idx_res.get()); ++i) {
        catalog_indexes.emplace_back(PQgetvalue(idx_res.get(), i, 0),
                                     static_cast<std::size_t>(PQgetlength(idx_res.get(), i, 0)));
    }

    std::vector<std::string> declared_indexes;
    for (const auto name : schema::kLegacyV2Indexes) {
        declared_indexes.emplace_back(name);
    }
    std::sort(declared_indexes.begin(), declared_indexes.end());
    EXPECT_EQ(catalog_indexes, declared_indexes);

    PostgreSQLProgramTransitionStore complete_open(schema_url, v2_store_options());
    const auto complete_counters = detail::PostgresStoreTestAccess::open_wire_counters(complete_open);

    auto probe_conn = connect_pg(schema_url.c_str());
    for (const auto& idx_name : catalog_indexes) {
        SCOPED_TRACE(idx_name);
        exec_pg(admin_conn.get(), "DROP INDEX " + std::string(kIsolatedSchema) + "." + idx_name);
        const auto inspected = inspect_open_schema_for_older_format(probe_conn.get());
        EXPECT_FALSE(inspected.legacy_v2_complete);

        PostgreSQLProgramTransitionStore repaired_open(schema_url, v2_store_options());
        const auto repaired_counters = detail::PostgresStoreTestAccess::open_wire_counters(repaired_open);
        EXPECT_GT(repaired_counters.statements, complete_counters.statements);

        const auto exists_res = exec_pg_params(
            admin_conn.get(),
            "SELECT EXISTS (SELECT 1 FROM pg_catalog.pg_class c "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "WHERE n.nspname = $1::text AND c.relkind = 'i' AND c.relname = $2::text)",
            {std::string(kIsolatedSchema), idx_name});
        ASSERT_EQ(PQntuples(exists_res.get()), 1);
        EXPECT_EQ(std::string_view(PQgetvalue(exists_res.get(), 0, 0),
                                   static_cast<std::size_t>(PQgetlength(exists_res.get(), 0, 0))),
                  "t");
    }
}

TEST_F(PostgresV3SchemaDbTest, OlderBinaryWriteGuardTriggersRejectUnstampedOrStaleSessionsAndSurvivePqReset) {
    auto conn = connect_pg(url_);
    reset_all_program_tables(conn.get());

    PostgreSQLProgramTransitionStore store(url_, v2_store_options());
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, first_pub("v2-guard-run", parent_budget(), 10)),
              ProgramTransitionPublishResult::Published);

    const auto count_guard_triggers = [&](PGconn* c) -> std::int64_t {
        std::string table_array = "{";
        for (std::size_t i = 0; i < schema::kLegacyV2GuardedTables.size(); ++i) {
            if (i > 0) table_array += ",";
            table_array.append(schema::kLegacyV2GuardedTables[i]);
        }
        table_array += "}";
        const auto res = exec_pg_params(
            c,
            "SELECT COUNT(*)::text FROM pg_catalog.pg_trigger t "
            "JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "WHERE n.nspname = current_schema() AND c.relkind = 'r' AND NOT t.tgisinternal "
            "AND t.tgname = $1::text AND c.relname = ANY($2::text[])",
            {std::string(schema::kV2WriteGuardTriggerName), table_array});
        return std::stoll(PQgetvalue(res.get(), 0, 0));
    };

    EXPECT_EQ(schema::kLegacyV2GuardedTables.size(), 16U);
    EXPECT_EQ(count_guard_triggers(conn.get()),
              static_cast<std::int64_t>(schema::kLegacyV2GuardedTables.size()));

    const auto before = snapshot_all_program_tables(conn.get());
    {
        auto raw = connect_pg(url_);
        EXPECT_EQ(pg_scalar_text(raw.get(), "SELECT COUNT(*)::text FROM neograph_program_transition_run_heads_v2"),
                  "1");

        const std::string insert_sql =
            "INSERT INTO neograph_program_execution_leases_v1(owner_scope, run_id, lease_id, lease_bytes) "
            "VALUES('" + std::string(kOwner) + "', 'v2-guard-run', 'lease-1', '\\x01'::bytea)";
        const std::string update_sql =
            "UPDATE neograph_program_transition_run_heads_v2 SET migration_plan_bytes = '\\x00'::bytea";
        const std::string delete_sql = "DELETE FROM neograph_program_transition_run_heads_v2";

        const auto expect_guard_p0001 = [&](std::string_view label, const std::string& sql) {
            PgResultPtr res(PQexec(raw.get(), sql.c_str()));
            ASSERT_NE(res.get(), nullptr) << label;
            EXPECT_EQ(PQresultStatus(res.get()), PGRES_FATAL_ERROR) << label;
            const char* code = PQresultErrorField(res.get(), PG_DIAG_SQLSTATE);
            EXPECT_EQ(std::string_view(code ? code : ""), "P0001") << label << ": " << PQresultErrorMessage(res.get());
            const std::string msg = PQresultErrorMessage(res.get()) ? PQresultErrorMessage(res.get()) : "";
            EXPECT_NE(msg.find(std::string(schema::kOlderBinaryGuardErrorMessage)), std::string::npos)
                << label << ": " << msg;
        };

        for (const auto& sql : {insert_sql, update_sql, delete_sql}) {
            expect_guard_p0001("unstamped session", sql);
        }
        EXPECT_EQ(snapshot_all_program_tables(conn.get()), before);

        const std::string setting(schema::kWriterGenerationSetting);
        for (const char* bad_val : {"0", "", "not-a-number"}) {
            exec_pg_params(raw.get(), "SELECT pg_catalog.set_config($1::text, $2::text, false)", {setting, bad_val});
            for (const auto& sql : {insert_sql, update_sql, delete_sql}) {
                expect_guard_p0001(std::string("bad generation ") + bad_val, sql);
            }
            EXPECT_EQ(snapshot_all_program_tables(conn.get()), before);
        }

        exec_pg_params(raw.get(), "SELECT pg_catalog.set_config($1::text, $2::text, false)",
                       {setting, std::to_string(schema::kWriterGeneration)});
        exec_pg(raw.get(), insert_sql);
        exec_pg_params(raw.get(),
                       "UPDATE neograph_program_execution_leases_v1 SET lease_id = 'lease-2' "
                       "WHERE owner_scope = $1::text AND run_id = 'v2-guard-run'",
                       {std::string(kOwner)});
        exec_pg_params(raw.get(),
                       "DELETE FROM neograph_program_execution_leases_v1 "
                       "WHERE owner_scope = $1::text AND run_id = 'v2-guard-run'",
                       {std::string(kOwner)});
        EXPECT_EQ(snapshot_all_program_tables(conn.get()), before);
    }

    // Re-applying writer_generation across PQreset lets the open store continue publishing.
    detail::reset_pg_connection(detail::PostgresStoreTestAccess::connection_handle(store));
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, first_pub("v2-after-reset", parent_budget(), 20)),
              ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(store.load_sync(kOwner, "v2-after-reset").has_value());

    // Dropping the guard function + triggers repairs automatically on reopen, then warms in zero DDL.
    exec_pg(conn.get(), schema::kDropV2WriteGuardFunctionSql);
    EXPECT_EQ(count_guard_triggers(conn.get()), 0);
    {
        PostgreSQLProgramTransitionStore repaired(url_, v2_store_options());
        (void)repaired;
    }
    EXPECT_EQ(count_guard_triggers(conn.get()),
              static_cast<std::int64_t>(schema::kLegacyV2GuardedTables.size()));

    const auto baseline = run_legacy_v2_existing_open_sequence(conn.get());
    PostgreSQLProgramTransitionStore warm(url_, v2_store_options());
    const auto                       warm_open = store_open_wire_counters(warm);
    EXPECT_EQ(warm_open.statements, baseline.statements + 1u);
    EXPECT_EQ(warm_open.round_trips, baseline.round_trips + 1u);
    EXPECT_EQ(warm_open.pipeline_syncs, 0u);
}

}  // namespace
}  // namespace neograph::program::detail::postgres_v3

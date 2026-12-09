#pragma once

// The Program stores a conformance suite runs on. The in-memory stores are the
// reference. SQLite runs on a database file in a private directory, so a second
// connection or a reopen sees the same data. PostgreSQL runs when
// NEOGRAPH_TEST_POSTGRES_URL names the disposable neograph_test database; those
// cases drop the Program tables, so CMake runs them under the postgres_test_db
// resource lock.
//
// A StoreDeployment is one database. It hands out stores over that database,
// injects a failure into one write of a publication, and corrupts a stored
// record, so a case written once can check the same contract clause on every
// backend. A backend that cannot take part in a case says why and the case is
// skipped with that reason.
//
// A store is called in two forms (StoreForm). Direct calls a synchronous store's own
// operations, as synchronous code does. Awaited calls the awaitable operations that the
// Program runtime and a host's coroutine call, and waits for each on a private io_context.
// The conformance suites run on every backend in both forms (store_cases()).
//
// JavaScript runs the suites against the adapters of wasm/js_stores.h over the reference JavaScript store (the
// in-memory C++ stores, wasm/memory_stores.h), under Node, in the Emscripten build. It is built only when
// NEOGRAPH_PROGRAM_TESTS_HAVE_JS_STORES is defined. It keeps its values in the process like the in-memory backend, so it
// has no stored form to restart from or to corrupt, and its cases that need one are skipped with the same reasons.

#include "memory_store_differential.h"
#include "unique_temp_dir.h"
#include "../../src/program/memory_transition_store_shadow.h"

#include <neograph/program/store.h>
#include <neograph/program/store_call.h>
#include <neograph/program/transition_store.h>
#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE) || defined(NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES)
#include "../../src/program/record_v3_peers.h"
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
#include "../../src/program/sqlite_v3_store_shadow.h"
#include <neograph/program/sqlite_store.h>
#include <neograph/program/sqlite_transition_store.h>
#include <sqlite3.h>
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
#include "../../src/program/postgres_v3_source.h"
#include <neograph/program/postgres_store.h>
#include <neograph/program/postgres_transition_store.h>
#include <libpq-fe.h>
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_JS_STORES
#include "../../wasm/js_stores.h"
#include "../../wasm/test/js_store_deployment.h"
#endif

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::test_support {

enum class StoreBackend {
    InMemory,
    InMemoryV3,
    InMemoryV3Cold,
    Sqlite,
    SqliteV3,
    PostgreSql,
    PostgreSqlV3,
    JavaScript,
    JavaScriptV3
};

inline const char* backend_name(StoreBackend backend) {
    switch (backend) {
    case StoreBackend::InMemory: return "InMemory";
    case StoreBackend::InMemoryV3: return "InMemoryV3";
    case StoreBackend::InMemoryV3Cold: return "InMemoryV3Cold";
    case StoreBackend::Sqlite: return "SQLite";
    case StoreBackend::SqliteV3: return "SQLiteV3";
    case StoreBackend::PostgreSql: return "PostgreSQL";
    case StoreBackend::PostgreSqlV3: return "PostgreSQLV3";
    case StoreBackend::JavaScript: return "JavaScript";
    case StoreBackend::JavaScriptV3: return "JavaScriptV3";
    }
    return "Unknown";
}

inline bool backend_is_in_memory(StoreBackend backend) noexcept {
    return backend == StoreBackend::InMemory || backend == StoreBackend::InMemoryV3 ||
           backend == StoreBackend::InMemoryV3Cold;
}

inline bool backend_is_postgres(StoreBackend backend) noexcept {
    return backend == StoreBackend::PostgreSql || backend == StoreBackend::PostgreSqlV3;
}

inline bool backend_is_v3_database(StoreBackend backend) noexcept {
    return backend == StoreBackend::SqliteV3 || backend == StoreBackend::PostgreSqlV3;
}

// Whether the backend keeps its data in a stored form that a restart reads and a tamper can change. The in-memory and
// JavaScript backends keep typed values in the process.
inline bool backend_is_durable(StoreBackend backend) noexcept {
    return backend == StoreBackend::Sqlite || backend == StoreBackend::SqliteV3 ||
           backend_is_postgres(backend);
}

// Whether the backend answers Stale, not Conflict, to a writer whose fence is below the stored fence (another attempt
// took the run over). The in-memory store decides it, and the JavaScript backend runs the in-memory store behind its
// adapters. SQLite (format 2) and PostgreSQL (format 2) answer Conflict until they decide it themselves.
inline bool backend_answers_stale_below_stored_fence(StoreBackend backend) noexcept {
    return backend_is_in_memory(backend) || backend == StoreBackend::SqliteV3 ||
           backend == StoreBackend::PostgreSqlV3 || backend == StoreBackend::JavaScript ||
           backend == StoreBackend::JavaScriptV3;
}

// Whether the backend can write the v3 layout beside its own, in the same commit, and then has a fault point for each step
// of that write (ProgramTransitionFaultPoint from AfterValidate on). The in-memory store does when it asks for the layout
// (MemoryStoreKind::WithLayout) or runs authoritative format 3, and the JavaScript backend runs it behind its adapters.
// SQLite (format 2) and PostgreSQL (format 2) have no such steps.
inline bool backend_has_v3_write_steps(StoreBackend backend) noexcept {
    return backend_is_in_memory(backend) || backend == StoreBackend::SqliteV3 ||
           backend == StoreBackend::PostgreSqlV3 || backend == StoreBackend::JavaScript ||
           backend == StoreBackend::JavaScriptV3;
}

// The v3 steps that every publication of such a backend reaches, in the order they run: a publication of a run without a
// lineage and without relations stages one run segment and one run ref move, and no segment of another stream kind.
inline std::vector<ProgramTransitionFaultPoint> v3_publication_fault_points() {
    return {ProgramTransitionFaultPoint::AfterValidate,    ProgramTransitionFaultPoint::AfterEncode,
            ProgramTransitionFaultPoint::AfterRunSegment,  ProgramTransitionFaultPoint::AfterIndexRows,
            ProgramTransitionFaultPoint::AfterRunRefMove};
}

// Names the parameter in test listings instead of its bytes.
inline void PrintTo(StoreBackend backend, std::ostream* out) { *out << backend_name(backend); }

inline std::vector<StoreBackend> store_backends() {
    std::vector<StoreBackend> out{StoreBackend::InMemory, StoreBackend::InMemoryV3, StoreBackend::InMemoryV3Cold};
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
    out.push_back(StoreBackend::Sqlite);
    out.push_back(StoreBackend::SqliteV3);
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
    out.push_back(StoreBackend::PostgreSql);
    out.push_back(StoreBackend::PostgreSqlV3);
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_JS_STORES
    out.push_back(StoreBackend::JavaScript);
    out.push_back(StoreBackend::JavaScriptV3);
#endif
    return out;
}

enum class StoreForm { Direct, Awaited };

// How the stores of a PostgreSQL deployment publish: Default is the store's default options; Sequential sends one
// statement per question (the path the others are compared with); NoPipeline reads in groups and writes in one
// statement but sends every statement on its own.
enum class PostgresPath { Default, Sequential, NoPipeline };

// The transition store of an in-memory deployment: Default is one in-memory store built as the product builds it (its
// typed maps only, unless the run declares the shadow check); WithLayout is one that asks for the v3 layout beside them;
// Differential is two, one writing both of its layouts and one writing its typed maps only, given the same calls and
// compared on every answer (memory_store_differential.h). The JavaScript backend's reference store asks for the layout
// under WithLayout (wasm/test/js_store_deployment.h); the other backends ignore it.
enum class MemoryStoreKind { Default, WithLayout, Differential };

inline const char* form_name(StoreForm form) { return form == StoreForm::Direct ? "Direct" : "Awaited"; }

// One conformance case: a backend, and the form its store is called in.
struct StoreCase {
    StoreBackend    backend = StoreBackend::InMemory;
    StoreForm       form    = StoreForm::Direct;
    PostgresPath    path    = PostgresPath::Default;
    MemoryStoreKind memory  = MemoryStoreKind::Default;
};

inline const char* postgres_path_name(PostgresPath path) {
    switch (path) {
    case PostgresPath::Default: return "";
    case PostgresPath::Sequential: return "Sequential";
    case PostgresPath::NoPipeline: return "NoPipeline";
    }
    return "";
}

// The Direct form keeps the backend's name, so a case keeps the name it had before the forms.
inline std::string case_name(const StoreCase& value) {
    return std::string(backend_name(value.backend)) + postgres_path_name(value.path) +
           (value.memory == MemoryStoreKind::Differential ? "Differential" : "") +
           (value.form == StoreForm::Awaited ? "Awaited" : "");
}

inline void PrintTo(const StoreCase& value, std::ostream* out) { *out << case_name(value); }

inline std::vector<StoreCase> store_cases() {
    std::vector<StoreCase> out;
    for (const auto backend : store_backends())
        for (const auto form : {StoreForm::Direct, StoreForm::Awaited}) out.push_back({backend, form});
    return out;
}

// The cases of the two in-memory stores compared on every answer, in both forms.
inline std::vector<StoreCase> memory_differential_cases() {
    return {{StoreBackend::InMemory, StoreForm::Direct, PostgresPath::Default, MemoryStoreKind::Differential},
            {StoreBackend::InMemory, StoreForm::Awaited, PostgresPath::Default, MemoryStoreKind::Differential}};
}

// The cases of the transition store suites: every backend in both forms, the two in-memory stores compared on every
// answer, and the PostgreSQL store on each of its publication paths.
inline std::vector<StoreCase> transition_store_cases() {
    auto out = store_cases();
    for (const auto& value : memory_differential_cases()) out.push_back(value);
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
    for (const auto path : {PostgresPath::Sequential, PostgresPath::NoPipeline})
        for (const auto form : {StoreForm::Direct, StoreForm::Awaited})
            out.push_back({StoreBackend::PostgreSql, form, path});
    for (const auto form : {StoreForm::Direct, StoreForm::Awaited})
        out.push_back({StoreBackend::PostgreSqlV3, form, PostgresPath::NoPipeline});
#endif
    return out;
}

inline BlockingStorePolicy form_policy(StoreForm form) {
    BlockingStorePolicy policy;
    policy.await_synchronous_stores = form == StoreForm::Awaited;
    return policy;
}

inline const char* postgres_test_url() {
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    return url && *url ? url : nullptr;
}

// Why the backend cannot run here; empty when it can.
inline std::optional<std::string> backend_unavailable_reason(StoreBackend backend) {
    if (backend_is_postgres(backend) && !postgres_test_url())
        return "NEOGRAPH_TEST_POSTGRES_URL is not set";
    return std::nullopt;
}

// The writes one publication makes in the same transaction. Failing one of them
// must leave every other write of that publication unobservable.
enum class WriteStage { Run, Events, Effects, Context, Hooks, Lineage, Relation };

inline const char* write_stage_name(WriteStage stage) {
    switch (stage) {
    case WriteStage::Run: return "Run";
    case WriteStage::Events: return "Events";
    case WriteStage::Effects: return "Effects";
    case WriteStage::Context: return "Context";
    case WriteStage::Hooks: return "Hooks";
    case WriteStage::Lineage: return "Lineage";
    case WriteStage::Relation: return "Relation";
    }
    return "Unknown";
}

// The writes the catalog store makes in one transaction.
enum class CatalogWriteStage { Version, Activation };

namespace detail {

inline std::string quote_literal(std::string_view value) {
    std::string out{"'"};
    for (const char c : value) {
        if (c == '\'') out.push_back('\'');
        out.push_back(c);
    }
    out.push_back('\'');
    return out;
}

inline std::string to_lower_hex(std::string_view bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string           out;
    out.reserve(bytes.size() * 2);
    for (const unsigned char b : bytes) {
        out.push_back(kHex[(b >> 4) & 0x0f]);
        out.push_back(kHex[b & 0x0f]);
    }
    return out;
}

inline std::string to_hex_blob(std::string_view bytes) { return "X'" + to_lower_hex(bytes) + "'"; }

inline std::string to_pg_hex_bytea(std::string_view bytes) { return "decode('" + to_lower_hex(bytes) + "', 'hex')"; }

struct StageTable {
    const char* table;
    bool        updates;  // the stores UPDATE this table as well as INSERT into it
};

inline StageTable transition_stage_table(StoreBackend backend, WriteStage stage) {
    const bool pg = backend == StoreBackend::PostgreSql;
    switch (stage) {
    case WriteStage::Run:
        return {pg ? "neograph_program_transition_run_heads_v2"
                   : "program_transition_run_heads_v2", true};
    case WriteStage::Events:
        return {pg ? "neograph_program_transition_event_log_v2"
                   : "program_transition_event_log_v2", false};
    case WriteStage::Effects:
        return {pg ? "neograph_program_transition_effect_log_v2"
                   : "program_transition_effect_log_v2", false};
    case WriteStage::Context:
        return {pg ? "neograph_program_transition_context_log_v1"
                   : "program_transition_context_log_v1", false};
    case WriteStage::Hooks:
        return {pg ? "neograph_program_transition_hook_outbox_log_v1"
                   : "program_transition_hook_outbox_log_v1", false};
    case WriteStage::Lineage:
        return {pg ? "neograph_program_run_lineage_heads_v1"
                   : "program_run_lineage_heads_v1", true};
    case WriteStage::Relation:
        return {pg ? "neograph_program_child_relation_heads_v1"
                   : "program_child_relation_heads_v1", true};
    }
    throw std::logic_error("unknown write stage");
}

inline StageTable catalog_stage_table(StoreBackend backend, CatalogWriteStage stage) {
    const bool pg = backend == StoreBackend::PostgreSql || backend == StoreBackend::PostgreSqlV3;
    switch (stage) {
    case CatalogWriteStage::Version:
        return {pg ? "neograph_program_versions" : "program_versions", false};
    case CatalogWriteStage::Activation:
        return {pg ? "neograph_program_activations" : "program_activations", true};
    }
    throw std::logic_error("unknown catalog write stage");
}

#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
// Executes SQL on a fresh connection to the test database.
inline void postgres_execute(const char* url, const std::string& sql) {
    std::unique_ptr<PGconn, decltype(&PQfinish)> connection(PQconnectdb(url), PQfinish);
    if (!connection || PQstatus(connection.get()) != CONNECTION_OK)
        throw std::runtime_error("PostgreSQL conformance connection failed: " +
                                 std::string(connection ? PQerrorMessage(connection.get()) : ""));
    {
        std::unique_ptr<PGresult, decltype(&PQclear)> set_gen(
            PQexec(connection.get(), "SELECT pg_catalog.set_config('neograph.writer_generation', '1', false)"),
            PQclear);
        const auto gen_status = set_gen ? PQresultStatus(set_gen.get()) : PGRES_FATAL_ERROR;
        if (gen_status != PGRES_TUPLES_OK && gen_status != PGRES_COMMAND_OK)
            throw std::runtime_error("PostgreSQL conformance writer_generation setup failed: " +
                                     std::string(PQerrorMessage(connection.get())));
    }
    std::unique_ptr<PGresult, decltype(&PQclear)> result(PQexec(connection.get(), sql.c_str()),
                                                          PQclear);
    const auto status = result ? PQresultStatus(result.get()) : PGRES_FATAL_ERROR;
    if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK)
        throw std::runtime_error("PostgreSQL conformance statement failed: " +
                                 std::string(PQerrorMessage(connection.get())));
}

// Empties the Program tables of the disposable test database.
inline void reset_postgres_program_tables(const char* url) {
    std::unique_ptr<PGconn, decltype(&PQfinish)> connection(PQconnectdb(url), PQfinish);
    if (!connection || PQstatus(connection.get()) != CONNECTION_OK)
        throw std::runtime_error("PostgreSQL conformance reset failed: " +
                                 std::string(connection ? PQerrorMessage(connection.get()) : ""));
    std::unique_ptr<PGresult, decltype(&PQclear)> database(
        PQexec(connection.get(), "SELECT current_database()"), PQclear);
    const bool known = database && PQresultStatus(database.get()) == PGRES_TUPLES_OK &&
                       PQntuples(database.get()) == 1 && PQnfields(database.get()) == 1;
    if (!known || std::string(PQgetvalue(database.get(), 0, 0)) != "neograph_test")
        throw std::runtime_error(
            "PostgreSQL conformance tests require the disposable neograph_test database");
    neograph::program::detail::postgres_v3::drop_v3_tables(connection.get());
    postgres_execute(url, R"SQL(
DROP TABLE IF EXISTS neograph_program_child_relations_v1;
DROP TABLE IF EXISTS neograph_program_child_relation_migration_v1;
DROP TABLE IF EXISTS neograph_program_child_relation_heads_v1;
DROP TABLE IF EXISTS neograph_program_execution_leases_v1;
DROP TABLE IF EXISTS neograph_program_graph_migration_capsules_v1;
DROP TABLE IF EXISTS neograph_program_run_lineage_runs_v1;
DROP TABLE IF EXISTS neograph_program_run_lineage_history_v1;
DROP TABLE IF EXISTS neograph_program_run_generation_publications_v1;
DROP TABLE IF EXISTS neograph_program_run_generations_v1;
DROP TABLE IF EXISTS neograph_program_run_lineage_heads_v1;
DROP TABLE IF EXISTS neograph_program_transition_synthesis_log_v1;
DROP TABLE IF EXISTS neograph_program_transition_hook_outbox_log_v1;
DROP TABLE IF EXISTS neograph_program_transition_context_log_v1;
DROP TABLE IF EXISTS neograph_program_transition_javascript_command_log_v2;
DROP TABLE IF EXISTS neograph_program_transition_effect_log_v2;
DROP TABLE IF EXISTS neograph_program_transition_event_log_v2;
DROP TABLE IF EXISTS neograph_program_transition_run_heads_v2;
DROP FUNCTION IF EXISTS neograph_program_v2_v3_stream_guard() CASCADE;
DROP FUNCTION IF EXISTS neograph_program_v2_write_guard() CASCADE;
DROP TABLE IF EXISTS neograph_program_activations;
DROP TABLE IF EXISTS neograph_program_versions;
DROP TABLE IF EXISTS neograph_program_bundles;
)SQL");
}
#endif

}  // namespace detail

class ColdInMemoryTransitionStore final : public SyncProgramTransitionStore {
public:
    explicit ColdInMemoryTransitionStore(std::shared_ptr<InMemoryProgramTransitionStore> inner)
        : inner_(std::move(inner)) {}

    std::optional<ProgramOwnHeadHint> own_head_hint(std::string_view owner_scope,
                                                    std::string_view run_id) const override {
        return inner_->own_head_hint(owner_scope, run_id);
    }
    void forget_own_head(std::string_view owner_scope, std::string_view run_id) const noexcept override {
        inner_->forget_own_head(owner_scope, run_id);
    }
    std::optional<ProgramRunRecord> load_sync(std::string_view owner_scope,
                                              std::string_view run_id) const override {
        drop_caches();
        return inner_->load_sync(owner_scope, run_id);
    }
    std::optional<ProgramJournalRecord> latest_sync(std::string_view owner_scope,
                                                    std::string_view run_id) const override {
        drop_caches();
        return inner_->latest_sync(owner_scope, run_id);
    }
    std::optional<ProgramRunPublicationHead> load_run_publication_head_sync(
        std::string_view owner_scope, std::string_view run_id) const override {
        drop_caches();
        return inner_->load_run_publication_head_sync(owner_scope, run_id);
    }
    std::vector<ProgramEvent> load_events_sync(std::string_view owner_scope,
                                               std::string_view run_id,
                                               std::uint64_t    after_sequence = 0) const override {
        drop_caches();
        return inner_->load_events_sync(owner_scope, run_id, after_sequence);
    }
    std::vector<ProgramEffectOutboxEntry> load_effects_sync(std::string_view owner_scope,
                                                            std::string_view run_id,
                                                            std::uint64_t    after_sequence = 0) const override {
        drop_caches();
        return inner_->load_effects_sync(owner_scope, run_id, after_sequence);
    }
    std::vector<ProgramJavaScriptCommandJournalEntry> load_javascript_commands_sync(
        std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence = 0) const override {
        drop_caches();
        return inner_->load_javascript_commands_sync(owner_scope, run_id, after_sequence);
    }
    std::optional<ProgramCommandPublicationHead> load_command_publication_head_sync(
        std::string_view owner_scope, std::string_view run_id) const override {
        drop_caches();
        return inner_->load_command_publication_head_sync(owner_scope, run_id);
    }
    std::vector<ProgramContextPublication> load_context_publications_sync(
        std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence = 0) const override {
        drop_caches();
        return inner_->load_context_publications_sync(owner_scope, run_id, after_sequence);
    }
    std::vector<HookOutboxEntry> load_hook_outbox_entries_sync(std::string_view owner_scope,
                                                               std::string_view run_id) const override {
        drop_caches();
        return inner_->load_hook_outbox_entries_sync(owner_scope, run_id);
    }
    void verify_stored_history_sync(std::string_view owner_scope, std::string_view run_id) const override {
        drop_caches();
        inner_->verify_stored_history_sync(owner_scope, run_id);
    }
    ProgramEffectiveRuntimeState load_effective_runtime_state_sync(std::string_view owner_scope,
                                                                     std::string_view run_id) const override {
        drop_caches();
        return inner_->load_effective_runtime_state_sync(owner_scope, run_id);
    }
    std::vector<ProgramChildSynthesisRecord> load_child_syntheses_sync(std::string_view owner_scope,
                                                                       std::string_view run_id) const override {
        drop_caches();
        return inner_->load_child_syntheses_sync(owner_scope, run_id);
    }
    std::optional<MigrationPlan> load_migration_plan_sync(std::string_view owner_scope,
                                                          std::string_view run_id) const override {
        drop_caches();
        return inner_->load_migration_plan_sync(owner_scope, run_id);
    }
    std::optional<ProgramRunLineage> load_lineage_sync(std::string_view owner_scope,
                                                       std::string_view lineage_id) const override {
        drop_caches();
        return inner_->load_lineage_sync(owner_scope, lineage_id);
    }
    std::optional<ProgramRunLineage> load_run_lineage_sync(std::string_view owner_scope,
                                                           std::string_view run_id) const override {
        drop_caches();
        return inner_->load_run_lineage_sync(owner_scope, run_id);
    }
    std::optional<ProgramRunLineage> load_lineage_head_sync(std::string_view owner_scope,
                                                            std::string_view lineage_id,
                                                            std::string_view head_id) const override {
        drop_caches();
        return inner_->load_lineage_head_sync(owner_scope, lineage_id, head_id);
    }
    std::optional<ProgramRunGeneration> load_generation_sync(std::string_view owner_scope,
                                                             std::string_view lineage_id,
                                                             std::uint64_t    generation) const override {
        drop_caches();
        return inner_->load_generation_sync(owner_scope, lineage_id, generation);
    }
    std::optional<ProgramTransitionPublication> load_generation_initial_publication_sync(
        std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const override {
        drop_caches();
        return inner_->load_generation_initial_publication_sync(owner_scope, lineage_id, generation);
    }
    std::optional<GraphMigrationCapsule> load_graph_migration_capsule_sync(
        std::string_view owner_scope, std::string_view source_run_id,
        std::string_view source_lineage_head_id) const override {
        drop_caches();
        return inner_->load_graph_migration_capsule_sync(owner_scope, source_run_id, source_lineage_head_id);
    }
    std::optional<ProgramExecutionLease> load_execution_lease_sync(std::string_view owner_scope,
                                                                   std::string_view run_id) const override {
        drop_caches();
        return inner_->load_execution_lease_sync(owner_scope, run_id);
    }
    std::optional<ProgramChildRelationHead> load_child_relation_head_sync(
        std::string_view owner_scope, std::string_view parent_run_id) const override {
        drop_caches();
        return inner_->load_child_relation_head_sync(owner_scope, parent_run_id);
    }
    std::optional<ProgramChildRelation> load_child_relation_sync(std::string_view owner_scope,
                                                                 std::string_view parent_run_id,
                                                                 std::string_view child_run_id) const override {
        drop_caches();
        return inner_->load_child_relation_sync(owner_scope, parent_run_id, child_run_id);
    }
    std::vector<ProgramChildRelation> load_child_relations_sync(std::string_view owner_scope,
                                                                std::string_view parent_run_id,
                                                                bool             open_only) const override {
        drop_caches();
        return inner_->load_child_relations_sync(owner_scope, parent_run_id, open_only);
    }
    ProgramChildRelationOutcome insert_child_relation_sync(std::string_view owner_scope,
                                                           std::string_view parent_run_id,
                                                           std::uint64_t    expected_parent_fence,
                                                           ProgramChildRecord child) override {
        return inner_->insert_child_relation_sync(owner_scope, parent_run_id, expected_parent_fence,
                                                  std::move(child));
    }
    ProgramChildRelationOutcome update_child_relation_sync(std::string_view             owner_scope,
                                                           std::string_view             parent_run_id,
                                                           std::uint64_t                expected_parent_fence,
                                                           std::optional<std::uint64_t> expected_row_version,
                                                           ProgramChildRecord           next) override {
        return inner_->update_child_relation_sync(owner_scope, parent_run_id, expected_parent_fence,
                                                  expected_row_version, std::move(next));
    }
    ProgramTransitionPublishResult compare_publish_sync(std::string_view             owner_scope,
                                                        std::string_view             expected_journal_head,
                                                        std::uint64_t                expected_fence,
                                                        ProgramTransitionPublication publication) override {
        return inner_->compare_publish_sync(owner_scope, expected_journal_head, expected_fence,
                                            std::move(publication));
    }
    ProgramTransitionPublishResult compare_publish_execution_sync(
        std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence,
        ProgramTransitionPublication publication, std::optional<ProgramExecutionLease> expected_lease,
        std::optional<ProgramExecutionLease> next_lease) override {
        return inner_->compare_publish_execution_sync(owner_scope, expected_journal_head, expected_fence,
                                                      std::move(publication), std::move(expected_lease),
                                                      std::move(next_lease));
    }
    ProgramTransitionPublishResult compare_publish_graph_safe_point_sync(
        std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence,
        ProgramTransitionPublication publication, const ProgramGraphSafePointEvidence& evidence,
        const GraphMigrationCapsule& capsule, const ProgramExecutionLease& execution_lease) override {
        return inner_->compare_publish_graph_safe_point_sync(owner_scope, expected_journal_head, expected_fence,
                                                             std::move(publication), evidence, capsule,
                                                             execution_lease);
    }
    ProgramTransitionPublishResult compare_publish_takeover_sync(std::string_view owner_scope,
                                                                 std::string_view run_id,
                                                                 std::string_view expected_journal_head,
                                                                 std::uint64_t    expected_fence) override {
        return inner_->compare_publish_takeover_sync(owner_scope, run_id, expected_journal_head,
                                                     expected_fence);
    }
    ProgramTransitionPublishResult compare_publish_takeover_execution_sync(
        std::string_view owner_scope, std::string_view run_id, std::string_view expected_journal_head,
        std::uint64_t expected_fence, ProgramExecutionLease expected_lease) override {
        return inner_->compare_publish_takeover_execution_sync(owner_scope, run_id, expected_journal_head,
                                                               expected_fence, std::move(expected_lease));
    }
    std::vector<ProgramPublicationMemberResult> compare_publish_batch_sync(
        std::vector<ProgramPublicationCall> calls) override {
        return inner_->compare_publish_batch_sync(std::move(calls));
    }

private:
    void drop_caches() const noexcept {
        neograph::program::detail::InMemoryStoreShadowAccess::drop_caches(*inner_);
    }

    std::shared_ptr<InMemoryProgramTransitionStore> inner_;
};

class StoreDeployment {
public:
    explicit StoreDeployment(StoreBackend backend, StoreForm form = StoreForm::Direct,
                             PostgresPath path = PostgresPath::Default,
                             MemoryStoreKind memory = MemoryStoreKind::Default)
        : backend_(backend), form_(form), path_(path) {
        if (backend == StoreBackend::InMemory) {
            if (memory == MemoryStoreKind::Differential)
                memory_differential_ = std::make_shared<DifferentialMemoryTransitionStore>();
            else if (memory == MemoryStoreKind::WithLayout)
                memory_transitions_ = neograph::program::detail::InMemoryStoreShadowAccess::make_shared_store(
                    neograph::program::detail::InMemoryStoreShadowAccess::InternalOptions{true});
#if defined(NEOGRAPH_PROGRAM_TESTING)
            else if (neograph::program::detail::InMemoryStoreShadowAccess::layout_written_by_default())
                memory_transitions_ = std::make_shared<InMemoryProgramTransitionStore>();
#endif
            else {
                neograph::program::detail::InMemoryStoreShadowAccess::InternalOptions opts;
                opts.write_format   = 2;
                memory_transitions_ = neograph::program::detail::InMemoryStoreShadowAccess::make_shared_store(opts);
            }
            memory_catalog_ = std::make_shared<InMemoryProgramStore>();
            return;
        }
        if (backend == StoreBackend::InMemoryV3) {
            neograph::program::detail::InMemoryStoreShadowAccess::InternalOptions opts;
            opts.write_format   = 3;
            memory_transitions_ = neograph::program::detail::InMemoryStoreShadowAccess::make_shared_store(opts);
            memory_catalog_     = std::make_shared<InMemoryProgramStore>();
            return;
        }
        if (backend == StoreBackend::InMemoryV3Cold) {
            neograph::program::detail::InMemoryStoreShadowAccess::InternalOptions opts;
            opts.write_format             = 3;
            opts.own_head_hint_capacity   = 0;
            opts.kept_scopes_budget_bytes = 0;
            memory_transitions_           = neograph::program::detail::InMemoryStoreShadowAccess::make_shared_store(opts);
            cold_transitions_             = std::make_shared<ColdInMemoryTransitionStore>(memory_transitions_);
            memory_catalog_               = std::make_shared<InMemoryProgramStore>();
            return;
        }
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_JS_STORES
        if (backend == StoreBackend::JavaScript) {
            reference_ = std::make_unique<wasm::testing::ReferenceStores>(memory == MemoryStoreKind::WithLayout);
            return;
        }
        if (backend == StoreBackend::JavaScriptV3) {
            reference_ = std::make_unique<wasm::testing::ReferenceStores>(false, true);
            return;
        }
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
        if (backend == StoreBackend::Sqlite || backend == StoreBackend::SqliteV3) {
            directory_.emplace("neograph-program-conformance-");
            database_ = directory_->file("program.db");
            return;
        }
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
        if (backend_is_postgres(backend)) {
            url_ = postgres_test_url();
            if (!url_) throw std::runtime_error("NEOGRAPH_TEST_POSTGRES_URL is not set");
            detail::reset_postgres_program_tables(url_);
            return;
        }
#endif
        throw std::logic_error(std::string(backend_name(backend)) + " is not built");
    }

    ~StoreDeployment() {
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
        if (sqlite_) sqlite3_close_v2(sqlite_);
#endif
    }

    StoreDeployment(const StoreDeployment&)            = delete;
    StoreDeployment& operator=(const StoreDeployment&) = delete;

    StoreBackend backend() const noexcept { return backend_; }
    StoreForm    form() const noexcept { return form_; }

    // False for the stores that keep typed values in the process (in memory, JavaScript): they have no stored form to
    // restart from or corrupt.
    bool durable() const noexcept { return backend_is_durable(backend_); }

    // The two in-memory stores of a Differential deployment; null for any other.
    DifferentialMemoryTransitionStore* memory_differential() const noexcept { return memory_differential_.get(); }

    // The verdict this backend gives a writer whose fence is below the stored fence: Stale for a backend that declares
    // it (backend_answers_stale_below_stored_fence), Conflict for the others.
    ProgramTransitionPublishResult verdict_below_stored_fence() const noexcept {
        return backend_answers_stale_below_stored_fence(backend_) ? ProgramTransitionPublishResult::Stale
                                                                   : ProgramTransitionPublishResult::Conflict;
    }

    // A store over this deployment's data. The in-memory deployment hands out its one
    // store each time; a database deployment opens a new connection each time, so two
    // calls are two writers and a call after the first store is gone is a restart.
    std::shared_ptr<ProgramTransitionStore> transition_store() const {
        if (memory_differential_) return memory_differential_;
        if (backend_ == StoreBackend::InMemoryV3Cold) return cold_transitions_;
        if (backend_ == StoreBackend::InMemory || backend_ == StoreBackend::InMemoryV3) return memory_transitions_;
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_JS_STORES
        // New adapters each time, over the one reference store: a second call is a second writer on the same data.
        if (backend_ == StoreBackend::JavaScript) return wasm::adapt_js_stores(reference_->handle()).transitions;
        if (backend_ == StoreBackend::JavaScriptV3) {
            return wasm::adapt_js_stores(
                       reference_->handle(), wasm::JsStoreAdaptOptions{wasm::kJsTransitionContractV3, true})
                .transitions;
        }
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
        if (backend_ == StoreBackend::Sqlite) {
            SQLiteProgramTransitionStore::Options options;
            options.write_format = 2;
            return std::make_shared<SQLiteProgramTransitionStore>(database_, options);
        }
        if (backend_ == StoreBackend::SqliteV3) {
            SQLiteProgramTransitionStore::Options options;
            options.write_format = 3;
            auto store           = std::make_shared<SQLiteProgramTransitionStore>(database_, options);
            register_v3_store(store, sqlite_v3_stores_, pending_sqlite_v3_fault_,
                              &neograph::program::detail::SqliteStoreShadowAccess::arm_v3_fault);
            return store;
        }
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
        if (backend_ == StoreBackend::PostgreSql)
            return std::make_shared<PostgreSQLProgramTransitionStore>(url_, postgres_options());
        if (backend_ == StoreBackend::PostgreSqlV3) {
            auto store = std::make_shared<PostgreSQLProgramTransitionStore>(url_, postgres_options());
            register_v3_store(store, postgres_v3_stores_, pending_postgres_v3_fault_,
                              &neograph::program::detail::PostgresStoreTestAccess::arm_v3_fault);
            return store;
        }
#endif
        throw std::logic_error("backend is not built");
    }

    // The same store for a case that cannot suspend, called in this deployment's form.
    std::shared_ptr<BlockingProgramTransitionStore> blocking_transition_store() const {
        return std::make_shared<BlockingProgramTransitionStore>(transition_store(), form_policy(form_));
    }

    std::shared_ptr<ProgramTransitionStore> transition_store_with_run_record_cache_capacity(
        std::size_t capacity, std::optional<std::int64_t> kept_budget_bytes = std::nullopt) const {
        (void)capacity;
        (void)kept_budget_bytes;  // read by the binary-layout stores only, which a build may leave out
        if (memory_differential_) return memory_differential_;
        if (backend_ == StoreBackend::InMemoryV3Cold) return cold_transitions_;
        if (backend_ == StoreBackend::InMemory || backend_ == StoreBackend::InMemoryV3) return memory_transitions_;
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_JS_STORES
        if (backend_ == StoreBackend::JavaScript)
            return wasm::adapt_js_stores(reference_->handle()).transitions;
        if (backend_ == StoreBackend::JavaScriptV3) {
            return wasm::adapt_js_stores(
                       reference_->handle(), wasm::JsStoreAdaptOptions{wasm::kJsTransitionContractV3, true})
                .transitions;
        }
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
        if (backend_ == StoreBackend::Sqlite) {
            SQLiteProgramTransitionStore::Options options;
            options.run_record_cache_capacity = capacity;
            options.write_format              = 2;
            return std::make_shared<SQLiteProgramTransitionStore>(database_, options);
        }
        if (backend_ == StoreBackend::SqliteV3) {
            SQLiteProgramTransitionStore::Options options;
            options.run_record_cache_capacity = capacity;
            options.write_format              = 3;
            if (kept_budget_bytes.has_value()) {
                neograph::program::detail::SqliteStoreShadowAccess::set_next_open_configuration_hook(
                    database_, [budget = *kept_budget_bytes](neograph::program::detail::record_v3::Configuration& cfg) {
                        cfg.kept_scopes_budget_bytes = budget;
                    });
            }
            auto store = std::make_shared<SQLiteProgramTransitionStore>(database_, options);
            register_v3_store(store, sqlite_v3_stores_, pending_sqlite_v3_fault_,
                              &neograph::program::detail::SqliteStoreShadowAccess::arm_v3_fault);
            return store;
        }
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
        if (backend_ == StoreBackend::PostgreSql) {
            auto options = postgres_options();
            options.run_record_cache_capacity = capacity;
            return std::make_shared<PostgreSQLProgramTransitionStore>(url_, options);
        }
        if (backend_ == StoreBackend::PostgreSqlV3) {
            auto options = postgres_options();
            options.run_record_cache_capacity = capacity;
            auto store                        = std::make_shared<PostgreSQLProgramTransitionStore>(url_, options);
            if (kept_budget_bytes.has_value()) {
                auto cfg                     = neograph::program::detail::record_v3::schema_data().configuration;
                cfg.kept_scopes_budget_bytes = *kept_budget_bytes;
                neograph::program::detail::PostgresStoreTestAccess::reconfigure_v3_codec(*store, cfg);
            }
            register_v3_store(store, postgres_v3_stores_, pending_postgres_v3_fault_,
                              &neograph::program::detail::PostgresStoreTestAccess::arm_v3_fault);
            return store;
        }
#endif
        throw std::logic_error("backend is not built");
    }

    // `kept_budget_bytes`, when given, is the kept-scopes budget of a store that keeps decoded frames and head contents
    // (the SQLite and PostgreSQL stores writing the binary layout); the other backends keep none and ignore it.
    std::shared_ptr<BlockingProgramTransitionStore>
    blocking_transition_store_with_run_record_cache_capacity(
        std::size_t capacity, std::optional<std::int64_t> kept_budget_bytes = std::nullopt) const {
        return std::make_shared<BlockingProgramTransitionStore>(
            transition_store_with_run_record_cache_capacity(capacity, kept_budget_bytes), form_policy(form_));
    }

    std::shared_ptr<BlockingProgramStore> blocking_program_store() const {
        return std::make_shared<BlockingProgramStore>(program_store(), form_policy(form_));
    }

    std::shared_ptr<ProgramStore> program_store() const {
        if (backend_is_in_memory(backend_)) return memory_catalog_;
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_JS_STORES
        if (backend_ == StoreBackend::JavaScript) return wasm::adapt_js_stores(reference_->handle()).programs;
        if (backend_ == StoreBackend::JavaScriptV3) {
            return wasm::adapt_js_stores(
                       reference_->handle(), wasm::JsStoreAdaptOptions{wasm::kJsTransitionContractV3, true})
                .programs;
        }
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
        if (backend_ == StoreBackend::Sqlite || backend_ == StoreBackend::SqliteV3)
            return std::make_shared<SQLiteProgramStore>(database_);
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
        if (backend_is_postgres(backend_))
            return std::make_shared<PostgreSQLProgramStore>(url_);
#endif
        throw std::logic_error("backend is not built");
    }

    // The next write of `stage` inside a publication fails with std::runtime_error. The
    // in-memory store fails at the matching staged boundary; a database fails the write
    // itself, through a trigger (SQLite) or a check constraint (PostgreSQL), so the rest of
    // the publication's transaction has already run when it fails.
    void arm_fault(WriteStage stage) {
        if (memory_differential_) {
            memory_differential_->fail_next_publication_for_testing(memory_fault_point(stage));
            return;
        }
        if (backend_ == StoreBackend::InMemory) {
            memory_transitions_->fail_next_publication_for_testing(memory_fault_point(stage));
            return;
        }
        if (backend_ == StoreBackend::SqliteV3 || backend_ == StoreBackend::PostgreSqlV3 ||
            backend_ == StoreBackend::JavaScriptV3 || backend_ == StoreBackend::InMemoryV3 ||
            backend_ == StoreBackend::InMemoryV3Cold) {
            switch (stage) {
            case WriteStage::Run:
            case WriteStage::Events:
            case WriteStage::Context:
            case WriteStage::Hooks:
                arm_v3_fault(ProgramTransitionFaultPoint::AfterRunSegment);
                return;
            case WriteStage::Effects:
                arm_v3_fault(ProgramTransitionFaultPoint::AfterIndexRows);
                return;
            case WriteStage::Lineage:
                arm_v3_fault(ProgramTransitionFaultPoint::AfterLineageSegment);
                return;
            case WriteStage::Relation:
                arm_v3_fault(ProgramTransitionFaultPoint::AfterRelationSegment);
                return;
            }
            throw std::logic_error("unknown write stage");
        }
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_JS_STORES
        if (backend_ == StoreBackend::JavaScript) {
            reference_->fail_next_publication(memory_fault_point(stage));
            return;
        }
#endif
        arm_table_fault(detail::transition_stage_table(backend_, stage));
    }

    // The next write of a publication, a takeover or a relation write fails at `point`, a step of the v3 write that
    // backend_has_v3_write_steps names. The fault is consumed by the first write that reaches `point`.
    void arm_v3_fault(ProgramTransitionFaultPoint point) {
        if (memory_differential_) throw std::logic_error("the store that writes its typed maps only has no v3 write steps");
        if (backend_is_in_memory(backend_)) {
            memory_transitions_->fail_next_publication_for_testing(point);
            return;
        }
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
        if (backend_ == StoreBackend::SqliteV3) {
            arm_v3_store_fault(sqlite_v3_stores_, pending_sqlite_v3_fault_, point,
                               &neograph::program::detail::SqliteStoreShadowAccess::arm_v3_fault);
            return;
        }
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
        if (backend_ == StoreBackend::PostgreSqlV3) {
            arm_v3_store_fault(postgres_v3_stores_, pending_postgres_v3_fault_, point,
                               &neograph::program::detail::PostgresStoreTestAccess::arm_v3_fault);
            return;
        }
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_JS_STORES
        if (backend_ == StoreBackend::JavaScript) {
            reference_->fail_next_publication(point);
            return;
        }
        if (backend_ == StoreBackend::JavaScriptV3) {
            switch (point) {
            case ProgramTransitionFaultPoint::AfterValidate:
                reference_->arm_v3_fault("AfterValidate");
                return;
            case ProgramTransitionFaultPoint::AfterEncode:
                reference_->arm_v3_fault("AfterEncode");
                return;
            case ProgramTransitionFaultPoint::AfterRunSegment:
                reference_->arm_v3_fault("AfterRunSegment");
                return;
            case ProgramTransitionFaultPoint::AfterLineageSegment:
                reference_->arm_v3_fault("AfterLineageSegment");
                return;
            case ProgramTransitionFaultPoint::AfterRelationSegment:
                reference_->arm_v3_fault("AfterRelationSegment");
                return;
            case ProgramTransitionFaultPoint::AfterIndexRows:
                reference_->arm_v3_fault("AfterIndexRows");
                return;
            case ProgramTransitionFaultPoint::AfterRunRefMove:
                reference_->arm_v3_fault("AfterRunRefMove");
                return;
            case ProgramTransitionFaultPoint::AfterLineageRefMove:
                reference_->arm_v3_fault("AfterLineageRefMove");
                return;
            case ProgramTransitionFaultPoint::AfterRelationRefMove:
                reference_->arm_v3_fault("AfterRelationRefMove");
                return;
            case ProgramTransitionFaultPoint::BeforeCommit:
                reference_->arm_v3_fault("BeforeCommit");
                return;
            default:
                throw std::logic_error("unsupported v3 fault point for JavaScriptV3");
            }
        }
#endif
        throw std::logic_error("the backend has no v3 write steps");
    }

    // True when the backend can fail a catalog write; the in-memory catalog store has no
    // injection point.
    bool can_fault_catalog() const noexcept { return durable(); }

    void arm_catalog_fault(CatalogWriteStage stage) {
        if (!can_fault_catalog()) throw std::logic_error("no catalog fault injection");
        arm_table_fault(detail::catalog_stage_table(backend_, stage));
    }

    // Removes every armed database fault.
    void disarm_faults() {
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_JS_STORES
        if (backend_ == StoreBackend::JavaScriptV3) {
            reference_->clear_v3_fault();
        }
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
        if (backend_ == StoreBackend::SqliteV3) {
            disarm_v3_store_faults(sqlite_v3_stores_, pending_sqlite_v3_fault_,
                                   &neograph::program::detail::SqliteStoreShadowAccess::clear_v3_faults);
        }
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
        if (backend_ == StoreBackend::PostgreSqlV3) {
            disarm_v3_store_faults(postgres_v3_stores_, pending_postgres_v3_fault_,
                                   &neograph::program::detail::PostgresStoreTestAccess::clear_v3_faults);
        }
#endif
        for (const auto& table : armed_) {
            if (backend_ == StoreBackend::Sqlite || backend_ == StoreBackend::SqliteV3) {
                sqlite_execute("DROP TRIGGER IF EXISTS neograph_fault_insert_" + table);
                sqlite_execute("DROP TRIGGER IF EXISTS neograph_fault_update_" + table);
            } else {
                postgres_execute("ALTER TABLE " + table +
                                 " DROP CONSTRAINT IF EXISTS neograph_injected_fault");
            }
        }
        armed_.clear();
    }

    // Replaces a stored run record with bytes that are not a canonical record.
    void corrupt_run_record(std::string_view owner_scope, std::string_view run_id) {
        if (backend_is_v3_database(backend_)) {
            const auto owner = detail::quote_literal(owner_scope);
            const auto run   = detail::quote_literal(run_id);
            execute("UPDATE " + v3_table("run_segment") + " SET body = " + v3_blob("broken") +
                    " WHERE owner_ordinal = (SELECT ordinal FROM " + v3_table("owner") + " WHERE owner_scope = " +
                    owner + ") AND run_ordinal = (SELECT r.ordinal FROM " + v3_table("run") + " r JOIN " +
                    v3_table("owner") + " o ON o.ordinal = r.owner_ordinal WHERE o.owner_scope = " + owner +
                    " AND r.run_id = " + run + ")");
            return;
        }
        const auto table = detail::transition_stage_table(backend_, WriteStage::Run).table;
        execute("UPDATE " + std::string(table) + " SET run_record_bytes = 'broken' WHERE " +
                "owner_scope = " + detail::quote_literal(owner_scope) +
                " AND run_id = " + detail::quote_literal(run_id));
    }

    // Replaces the stored run_record_bytes of one run with those of another run in the same
    // owner scope.
    void replace_run_record_bytes(std::string_view owner_scope,
                                  std::string_view from_run_id,
                                  std::string_view into_run_id) {
        const auto owner = detail::quote_literal(owner_scope);
        const auto from  = detail::quote_literal(from_run_id);
        const auto into  = detail::quote_literal(into_run_id);
        if (backend_is_v3_database(backend_)) {
            const std::string from_where =
                "FROM " + v3_table("owner") + " fo JOIN " + v3_table("run") + " fr ON fr.owner_ordinal = fo.ordinal "
                "JOIN " + v3_table("run_ref") + " frr ON frr.owner_ordinal = fo.ordinal AND frr.run_ordinal = fr.ordinal "
                "JOIN " + v3_table("run_segment") + " frs ON frs.owner_ordinal = fo.ordinal AND frs.run_ordinal = fr.ordinal "
                "AND frs.sequence = frr.sequence WHERE fo.owner_scope = " +
                owner + " AND fr.run_id = " + from;
            execute("UPDATE " + v3_table("run_segment") + " SET header = (SELECT frs.header " + from_where +
                    "), body = (SELECT frs.body " + from_where +
                    ") WHERE owner_ordinal = (SELECT ordinal FROM " + v3_table("owner") + " WHERE owner_scope = " +
                    owner + ") AND run_ordinal = (SELECT r.ordinal FROM " + v3_table("run") + " r JOIN " +
                    v3_table("owner") + " o ON o.ordinal = r.owner_ordinal WHERE o.owner_scope = " + owner +
                    " AND r.run_id = " + into + ") AND sequence = (SELECT rr.sequence FROM " + v3_table("run_ref") +
                    " rr JOIN " + v3_table("owner") + " o ON o.ordinal = rr.owner_ordinal JOIN " + v3_table("run") +
                    " r ON r.owner_ordinal = o.ordinal AND r.ordinal = rr.run_ordinal WHERE o.owner_scope = " + owner +
                    " AND r.run_id = " + into + ")");
            return;
        }
        const auto table =
            std::string(detail::transition_stage_table(backend_, WriteStage::Run).table);
        execute("UPDATE " + table + " SET run_record_bytes = (SELECT run_record_bytes FROM " +
                table + " WHERE owner_scope = " + owner + " AND run_id = " + from +
                ") WHERE owner_scope = " + owner + " AND run_id = " + into);
    }

    // Gives a stored generation row an identity column that its record's bytes do not carry.
    void corrupt_generation_identity(std::string_view owner_scope, std::string_view lineage_id) {
        if (backend_is_v3_database(backend_)) {
            const auto owner   = detail::quote_literal(owner_scope);
            const auto lineage = detail::quote_literal(lineage_id);
            execute("UPDATE " + v3_table("lineage_segment") + " SET generation_ordinal = 999999 "
                    "WHERE owner_ordinal = (SELECT ordinal FROM " + v3_table("owner") + " WHERE owner_scope = " +
                    owner + ") AND lineage_ordinal = (SELECT l.ordinal FROM " + v3_table("lineage") + " l JOIN " +
                    v3_table("owner") + " o ON o.ordinal = l.owner_ordinal WHERE o.owner_scope = " + owner +
                    " AND l.lineage_id = " + lineage + ")");
            return;
        }
        const bool pg = backend_ == StoreBackend::PostgreSql;
        execute(std::string("UPDATE ") +
                (pg ? "neograph_program_run_generations_v1" : "program_run_generations_v1") +
                " SET generation_id = 'tampered' WHERE owner_scope = " +
                detail::quote_literal(owner_scope) +
                " AND lineage_id = " + detail::quote_literal(lineage_id));
    }

    // Gives a stored command row a coordinate column that the entry in its bytes does not carry.
    void corrupt_command_coordinate(std::string_view owner_scope, std::string_view run_id) {
#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE) || defined(NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES)
        if (backend_is_v3_database(backend_)) {
            const auto owner = detail::quote_literal(owner_scope);
            const auto run   = detail::quote_literal(run_id);
            const std::vector<neograph::program::detail::record_v3::TransactionPeer> peers{
                {neograph::program::detail::record_v3::StreamKind::Lineage, 999999, 1}};
            const auto peers_blob =
                v3_blob(neograph::program::detail::record_v3::encode_transaction_peers(peers));
            const std::string lineage_select =
                "SELECT 999999, o.ordinal, 'tampered-lineage' FROM " + v3_table("owner") +
                " o WHERE o.owner_scope = " + owner;
            const std::string segment_select =
                "SELECT rs.owner_ordinal, 999999, 1, NULL, rs.header, rs.body, NULL "
                "FROM " + v3_table("owner") + " o JOIN " + v3_table("run") + " r ON r.owner_ordinal = o.ordinal "
                "JOIN " + v3_table("run_segment") + " rs ON rs.owner_ordinal = o.ordinal AND rs.run_ordinal = r.ordinal "
                "WHERE o.owner_scope = " + owner + " AND r.run_id = " + run + " AND rs.sequence = 1";
            if (backend_ == StoreBackend::PostgreSqlV3) {
                execute("INSERT INTO " + v3_table("lineage") + "(ordinal, owner_ordinal, lineage_id) " +
                        lineage_select + " ON CONFLICT DO NOTHING");
                execute("INSERT INTO " + v3_table("lineage_segment") +
                        "(owner_ordinal, lineage_ordinal, sequence, generation_ordinal, header, body, peers) " +
                        segment_select +
                        " ON CONFLICT (owner_ordinal, lineage_ordinal, sequence) DO UPDATE SET "
                        "generation_ordinal = EXCLUDED.generation_ordinal, header = EXCLUDED.header, "
                        "body = EXCLUDED.body, peers = EXCLUDED.peers");
            } else {
                execute("INSERT OR IGNORE INTO " + v3_table("lineage") + "(ordinal, owner_ordinal, lineage_id) " +
                        lineage_select);
                execute("INSERT OR REPLACE INTO " + v3_table("lineage_segment") +
                        "(owner_ordinal, lineage_ordinal, sequence, generation_ordinal, header, body, peers) " +
                        segment_select);
            }
            execute("UPDATE " + v3_table("run_segment") + " SET peers = " + peers_blob +
                    " WHERE owner_ordinal = (SELECT ordinal FROM " + v3_table("owner") + " WHERE owner_scope = " +
                    owner + ") AND run_ordinal = (SELECT r.ordinal FROM " + v3_table("run") + " r JOIN " +
                    v3_table("owner") + " o ON o.ordinal = r.owner_ordinal WHERE o.owner_scope = " + owner +
                    " AND r.run_id = " + run + ") AND sequence = 1");
            return;
        }
#endif
        execute("UPDATE " + table("program_transition_javascript_command_log_v2") +
                " SET coordinate_id = 'tampered' WHERE owner_scope = " +
                detail::quote_literal(owner_scope) + " AND run_id = " + detail::quote_literal(run_id));
    }

    // Replaces the stored relation head of a parent with bytes that are not a canonical head.
    void corrupt_relation_head(std::string_view owner_scope, std::string_view parent_run_id) {
        if (backend_is_v3_database(backend_)) {
            const auto owner  = detail::quote_literal(owner_scope);
            const auto parent = detail::quote_literal(parent_run_id);
            execute("UPDATE " + v3_table("relation_segment") + " SET body = " + v3_blob("broken") +
                    " WHERE owner_ordinal = (SELECT ordinal FROM " + v3_table("owner") + " WHERE owner_scope = " +
                    owner + ") AND parent_run_ordinal = (SELECT r.ordinal FROM " + v3_table("run") + " r JOIN " +
                    v3_table("owner") + " o ON o.ordinal = r.owner_ordinal WHERE o.owner_scope = " + owner +
                    " AND r.run_id = " + parent + ")");
            return;
        }
        execute("UPDATE " + table("program_child_relation_heads_v1") +
                " SET head_bytes = 'broken' WHERE owner_scope = " + detail::quote_literal(owner_scope) +
                " AND parent_run_id = " + detail::quote_literal(parent_run_id));
    }

    // Gives a stored execution lease an id column that the lease in its bytes does not carry.
    void corrupt_lease_identity(std::string_view owner_scope, std::string_view run_id) {
        if (backend_is_v3_database(backend_)) {
            const auto owner = detail::quote_literal(owner_scope);
            const auto run   = detail::quote_literal(run_id);
            execute("UPDATE " + v3_table("run_ref") + " SET lease_id = 'tampered' "
                    "WHERE owner_ordinal = (SELECT ordinal FROM " + v3_table("owner") + " WHERE owner_scope = " +
                    owner + ") AND run_ordinal = (SELECT r.ordinal FROM " + v3_table("run") + " r JOIN " +
                    v3_table("owner") + " o ON o.ordinal = r.owner_ordinal WHERE o.owner_scope = " + owner +
                    " AND r.run_id = " + run + ")");
            return;
        }
        execute("UPDATE " + table("program_execution_leases_v1") +
                " SET lease_id = 'tampered' WHERE owner_scope = " +
                detail::quote_literal(owner_scope) + " AND run_id = " + detail::quote_literal(run_id));
    }

    // Replaces the stored head and the stored history of one lineage with the records of
    // another, so the records no longer carry the lineage they are stored under.
    void replace_lineage_records(std::string_view owner_scope, std::string_view from_lineage,
                                 std::string_view into_lineage) {
        const auto owner = detail::quote_literal(owner_scope);
        const auto from  = detail::quote_literal(from_lineage);
        const auto into  = detail::quote_literal(into_lineage);
        if (backend_is_v3_database(backend_)) {
            const std::string from_where =
                "FROM " + v3_table("owner") + " fo JOIN " + v3_table("lineage") + " fl ON fl.owner_ordinal = fo.ordinal "
                "JOIN " + v3_table("lineage_segment") + " fls ON fls.owner_ordinal = fo.ordinal "
                "AND fls.lineage_ordinal = fl.ordinal WHERE fo.owner_scope = " +
                owner + " AND fl.lineage_id = " + from + " AND fls.sequence = 1";
            execute("UPDATE " + v3_table("lineage_segment") + " SET header = (SELECT fls.header " + from_where +
                    "), body = (SELECT fls.body " + from_where +
                    ") WHERE owner_ordinal = (SELECT ordinal FROM " + v3_table("owner") + " WHERE owner_scope = " +
                    owner + ") AND lineage_ordinal = (SELECT l.ordinal FROM " + v3_table("lineage") + " l JOIN " +
                    v3_table("owner") + " o ON o.ordinal = l.owner_ordinal WHERE o.owner_scope = " + owner +
                    " AND l.lineage_id = " + into + ")");
            return;
        }
        execute("UPDATE " + table("program_run_lineage_heads_v1") +
                " SET head_bytes = (SELECT head_bytes FROM " +
                table("program_run_lineage_heads_v1") + " WHERE owner_scope = " + owner +
                " AND lineage_id = " + from + ") WHERE owner_scope = " + owner +
                " AND lineage_id = " + into);
        execute("UPDATE " + table("program_run_lineage_history_v1") +
                " SET canonical_bytes = (SELECT canonical_bytes FROM " +
                table("program_run_lineage_history_v1") + " WHERE owner_scope = " + owner +
                " AND lineage_id = " + from + " LIMIT 1) WHERE owner_scope = " + owner +
                " AND lineage_id = " + into);
    }

    // Stores a graph migration capsule under an id column that the capsule in its bytes does
    // not carry.
    void insert_capsule_with_foreign_identity(std::string_view owner_scope,
                                              std::string_view source_run_id,
                                              std::string_view source_lineage_head_id,
                                              std::string_view capsule_bytes) {
        if (backend_is_v3_database(backend_)) {
            std::string digest_expr;
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
            if (backend_ == StoreBackend::SqliteV3) {
                digest_expr = detail::to_hex_blob(
                    neograph::program::detail::SqliteStoreShadowAccess::sha256_bytes(source_lineage_head_id));
            }
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
            if (backend_ == StoreBackend::PostgreSqlV3) {
                digest_expr = detail::to_pg_hex_bytea(
                    neograph::program::detail::PostgresStoreTestAccess::sha256_bytes(source_lineage_head_id));
            }
#endif
            if (digest_expr.empty()) throw std::logic_error("v3 database backend is not built");
            const auto owner = detail::quote_literal(owner_scope);
            const auto run   = detail::quote_literal(source_run_id);
            execute("INSERT INTO " + v3_table("capsule_index") + "(owner_ordinal, run_ordinal, digest, sequence) "
                    "SELECT o.ordinal, r.ordinal, " +
                    digest_expr + ", 1 FROM " + v3_table("owner") + " o JOIN " + v3_table("run") +
                    " r ON r.owner_ordinal = o.ordinal WHERE o.owner_scope = " + owner + " AND r.run_id = " + run);
            return;
        }
        execute("INSERT INTO " + table("program_graph_migration_capsules_v1") +
                "(owner_scope, source_run_id, source_lineage_head_id, capsule_id, capsule_bytes) "
                "VALUES(" + detail::quote_literal(owner_scope) + ", " +
                detail::quote_literal(source_run_id) + ", " +
                detail::quote_literal(source_lineage_head_id) + ", 'tampered', " +
                detail::quote_literal(capsule_bytes) + ")");
    }

    // Replaces a stored version with bytes that are not a canonical version.
    void corrupt_program_version(std::string_view version_id) {
        const auto table = detail::catalog_stage_table(backend_, CatalogWriteStage::Version).table;
        execute("UPDATE " + std::string(table) + " SET canonical_bytes = 'broken' WHERE id = " +
                detail::quote_literal(version_id));
    }

private:
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
    // The options of the PostgreSQL transition stores of this deployment, as its publication path sets them.
    PostgreSQLProgramTransitionStore::Options postgres_options() const {
        PostgreSQLProgramTransitionStore::Options options;
        options.write_format = backend_ == StoreBackend::PostgreSqlV3 ? 3 : 2;
        if (path_ == PostgresPath::Sequential) options.batched_publication = false;
        if (path_ == PostgresPath::NoPipeline) options.use_pipeline = false;
        return options;
    }
#endif

    // A table of the Program schema: the SQLite name, or the same name under the PostgreSQL prefix.
    std::string table(std::string_view name) const {
        return backend_is_postgres(backend_) ? "neograph_" + std::string(name)
                                             : std::string(name);
    }

    std::string v3_table(std::string_view name) const {
        return backend_ == StoreBackend::PostgreSqlV3 ? "neograph_program_v3_" + std::string(name)
                                                      : std::string(name);
    }

    std::string v3_blob(std::string_view bytes) const {
        return backend_ == StoreBackend::PostgreSqlV3 ? detail::to_pg_hex_bytea(bytes)
                                                      : detail::to_hex_blob(bytes);
    }

    static ProgramTransitionFaultPoint memory_fault_point(WriteStage stage) {
        switch (stage) {
        case WriteStage::Run: return ProgramTransitionFaultPoint::AfterRunSnapshot;
        case WriteStage::Events: return ProgramTransitionFaultPoint::AfterEventSnapshot;
        case WriteStage::Effects: return ProgramTransitionFaultPoint::AfterEffectSnapshot;
        case WriteStage::Context: return ProgramTransitionFaultPoint::AfterContextSnapshot;
        case WriteStage::Hooks: return ProgramTransitionFaultPoint::AfterHookSnapshot;
        case WriteStage::Lineage: return ProgramTransitionFaultPoint::AfterLineageSnapshot;
        case WriteStage::Relation: return ProgramTransitionFaultPoint::AfterRelationSnapshot;
        }
        throw std::logic_error("unknown write stage");
    }

    void arm_table_fault(const detail::StageTable& target) {
        const std::string table = target.table;
        if (backend_ == StoreBackend::Sqlite || backend_ == StoreBackend::SqliteV3) {
            sqlite_execute("CREATE TRIGGER neograph_fault_insert_" + table + " BEFORE INSERT ON " +
                           table + " BEGIN SELECT RAISE(ABORT, 'injected write failure'); END");
            if (target.updates)
                sqlite_execute("CREATE TRIGGER neograph_fault_update_" + table +
                               " BEFORE UPDATE ON " + table +
                               " BEGIN SELECT RAISE(ABORT, 'injected write failure'); END");
        } else {
            // A NOT VALID constraint is not checked against existing rows but is enforced on
            // every insert and update that follows.
            postgres_execute("ALTER TABLE " + table +
                             " ADD CONSTRAINT neograph_injected_fault CHECK (false) NOT VALID");
        }
        armed_.push_back(table);
    }

    void execute(const std::string& sql) {
        if (backend_ == StoreBackend::Sqlite || backend_ == StoreBackend::SqliteV3) sqlite_execute(sql);
        else if (backend_is_postgres(backend_)) postgres_execute(sql);
        else throw std::logic_error("the in-memory stores have no stored form");
    }

    void sqlite_execute([[maybe_unused]] const std::string& sql) {
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
        if (!sqlite_) {
            if (sqlite3_open_v2(database_.c_str(), &sqlite_,
                                SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK)
                throw std::runtime_error("conformance SQLite open failed");
            sqlite3_busy_timeout(sqlite_, 5000);
            neograph::program::detail::SqliteStoreShadowAccess::register_writer_generation(sqlite_);
        }
        char* error = nullptr;
        if (sqlite3_exec(sqlite_, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
            const std::string message = error ? error : sqlite3_errmsg(sqlite_);
            sqlite3_free(error);
            throw std::runtime_error("conformance SQLite statement failed: " + message);
        }
#endif
    }

    void postgres_execute([[maybe_unused]] const std::string& sql) {
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
        detail::postgres_execute(url_, sql);
#endif
    }

    StoreBackend backend_;
    StoreForm    form_ = StoreForm::Direct;
    PostgresPath path_ = PostgresPath::Default;
    std::shared_ptr<InMemoryProgramTransitionStore>    memory_transitions_;
    std::shared_ptr<ColdInMemoryTransitionStore>       cold_transitions_;
    std::shared_ptr<DifferentialMemoryTransitionStore> memory_differential_;
    std::shared_ptr<InMemoryProgramStore>              memory_catalog_;
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_JS_STORES
    std::unique_ptr<wasm::testing::ReferenceStores> reference_;
#endif
    std::optional<neograph::graph::test_support::UniqueTempDir> directory_;
    std::string database_;
    const char* url_ = nullptr;
    std::vector<std::string> armed_;
    template <class Store, class ArmFn>
    static void arm_v3_store_fault(std::vector<std::weak_ptr<Store>>&          stores,
                                   std::optional<ProgramTransitionFaultPoint>& pending,
                                   ProgramTransitionFaultPoint                 point,
                                   ArmFn&&                                     arm_fn) {
        prune_v3_stores(stores);
        if (stores.empty()) {
            pending = point;
        } else {
            pending.reset();
            for (const auto& weak : stores) {
                if (const auto store = weak.lock()) arm_fn(*store, point);
            }
        }
    }

    template <class Store, class ClearFn>
    static void disarm_v3_store_faults(std::vector<std::weak_ptr<Store>>&          stores,
                                       std::optional<ProgramTransitionFaultPoint>& pending,
                                       ClearFn&&                                   clear_fn) {
        pending.reset();
        prune_v3_stores(stores);
        for (const auto& weak : stores) {
            if (const auto store = weak.lock()) clear_fn(*store);
        }
    }

    template <class Store>
    static void prune_v3_stores(std::vector<std::weak_ptr<Store>>& stores) {
        stores.erase(
            std::remove_if(stores.begin(), stores.end(), [](const auto& weak) { return weak.expired(); }),
            stores.end());
    }

    template <class Store, class ArmFn>
    static void register_v3_store(const std::shared_ptr<Store>&               store,
                                  std::vector<std::weak_ptr<Store>>&          stores,
                                  std::optional<ProgramTransitionFaultPoint>& pending,
                                  ArmFn&&                                     arm_fn) {
        prune_v3_stores(stores);
        stores.push_back(store);
        if (const auto armed = std::exchange(pending, std::nullopt)) arm_fn(*store, *armed);
    }

#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
    sqlite3* sqlite_ = nullptr;
    mutable std::vector<std::weak_ptr<SQLiteProgramTransitionStore>> sqlite_v3_stores_;
    mutable std::optional<ProgramTransitionFaultPoint>               pending_sqlite_v3_fault_;
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
    mutable std::vector<std::weak_ptr<PostgreSQLProgramTransitionStore>> postgres_v3_stores_;
    mutable std::optional<ProgramTransitionFaultPoint>                   pending_postgres_v3_fault_;
#endif
};

}  // namespace neograph::program::test_support

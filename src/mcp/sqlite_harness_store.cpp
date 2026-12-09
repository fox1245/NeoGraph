#include <neograph/mcp/sqlite_harness_store.h>

#include "harness_journal_internal.h"
#include "sqlite_harness_v3_internal.h"
#include "command_publication_head.h"
#include "memory_v3_codec.h"
#include "publication_plan.h"
#include "record_v3_schema.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_gc.h"
#include "sqlite_v3_mixed_reads.h"
#include "sqlite_v3_seeded_source.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_sql.h"
#include "sqlite_v3_writer.h"
#include "../program/canonical_json.h"
#include "../program/transition_history_fold.h"
#include "../program/transition_validator.h"
#include "../core/own_json.h"
#include "../core/process_generation.h"
#include "../core/json_walk.h"
#include "../core/sqlite_wal.h"
#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <utility>

using neograph::detail::parse_own_json;

using neograph::detail::check_walk_depth;

namespace neograph::mcp {
namespace {

[[noreturn]] void throw_sqlite_error(sqlite3* db, const char* operation) {
    throw std::runtime_error(std::string("SqliteHarnessRecordStore: ") + operation + ": " +
                             (db ? sqlite3_errmsg(db) : "out of memory"));
}

class Statement {
public:
    Statement(sqlite3* db, const char* sql) : db_(db) {
        if (sqlite3_prepare_v2(db, sql, -1, &statement_, nullptr) != SQLITE_OK) {
            throw_sqlite_error(db, "prepare failed");
        }
    }
    ~Statement() { sqlite3_finalize(statement_); }

    Statement(const Statement&)            = delete;
    Statement& operator=(const Statement&) = delete;

    void bind_text(int index, const std::string& value) {
        if (sqlite3_bind_text(statement_, index, value.data(), static_cast<int>(value.size()),
                              SQLITE_TRANSIENT) != SQLITE_OK) {
            throw_sqlite_error(db_, "bind failed");
        }
    }

    void bind_int64(int index, int64_t value) {
        if (sqlite3_bind_int64(statement_, index, value) != SQLITE_OK) {
            throw_sqlite_error(db_, "bind failed");
        }
    }

    int step() { return sqlite3_step(statement_); }

    std::string text(int column) const {
        const auto* value = sqlite3_column_text(statement_, column);
        if (!value) return {};
        return {reinterpret_cast<const char*>(value),
                static_cast<std::size_t>(sqlite3_column_bytes(statement_, column))};
    }

    int     integer(int column) const { return sqlite3_column_int(statement_, column); }
    int64_t int64(int column) const { return sqlite3_column_int64(statement_, column); }
    int     column_type(int column) const { return sqlite3_column_type(statement_, column); }

private:
    sqlite3*      db_        = nullptr;
    sqlite3_stmt* statement_ = nullptr;
};

void validate_id(const std::string& id) {
    if (id.empty() || !std::all_of(id.begin(), id.end(), [](unsigned char character) {
            return std::isalnum(character) || character == '-' || character == '_';
        })) {
        throw std::invalid_argument("invalid Harness record identifier");
    }
}

bool is_program_identity(std::string_view value) noexcept {
    if (value.size() != 71 || !value.starts_with("sha256:")) return false;
    return std::all_of(value.begin() + 7, value.end(), [](char character) {
        return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
    });
}

bool effect_ids_are_unique(
    const std::vector<program::ProgramEffectOutboxEntry>& old_effects,
    const std::vector<program::ProgramEffectOutboxEntry>& new_effects) {
    std::set<std::string, std::less<>> ids;
    for (const auto& effect : old_effects)
        if (!ids.emplace(effect.effect().effect_id()).second) return false;
    for (const auto& effect : new_effects)
        if (!ids.emplace(effect.effect().effect_id()).second) return false;
    return true;
}

// A fork's allocation: its max_concurrency is its own limit, up to the
// source's, and the source keeps its own (#414). The other fields are amounts.
bool fork_allocation_fits(const program::ProgramRunLineage& previous,
                          const program::ProgramRunLineage& debited,
                          const program::RunBudget&         target) noexcept {
    const auto fits = [](auto before, auto after, auto allocated) {
        return after <= before && allocated == before - after;
    };
    return debited.active_generation() == previous.active_generation() &&
           debited.active_generation_id() == previous.active_generation_id() &&
           debited.active_run_record_id() == previous.active_run_record_id() &&
           debited.active_journal_head() == previous.active_journal_head() &&
           debited.inflight_reservation() == previous.inflight_reservation() &&
           debited.committed_descendant_budget() == previous.committed_descendant_budget() &&
           fits(previous.remaining_budget().wall_time_ms,
                debited.remaining_budget().wall_time_ms, target.wall_time_ms) &&
           fits(previous.remaining_budget().model_tokens,
                debited.remaining_budget().model_tokens, target.model_tokens) &&
           fits(previous.remaining_budget().monetary_microunits,
                debited.remaining_budget().monetary_microunits, target.monetary_microunits) &&
           debited.remaining_budget().max_concurrency ==
               previous.remaining_budget().max_concurrency &&
           target.max_concurrency <= previous.remaining_budget().max_concurrency &&
           fits(previous.remaining_budget().max_program_operations,
                debited.remaining_budget().max_program_operations,
                target.max_program_operations) &&
           fits(previous.remaining_budget().max_core_steps,
                debited.remaining_budget().max_core_steps, target.max_core_steps) &&
           fits(previous.remaining_budget().max_dynamic_compiles,
                debited.remaining_budget().max_dynamic_compiles,
                target.max_dynamic_compiles) &&
           fits(previous.remaining_budget().max_child_depth,
                debited.remaining_budget().max_child_depth, target.max_child_depth) &&
           fits(previous.remaining_budget().max_total_children,
                debited.remaining_budget().max_total_children, target.max_total_children);
}

bool valid_effect_outbox_binding(
    const program::ProgramRunRecord& run,
    const std::vector<program::ProgramEffectOutboxEntry>& effects) {
    if (effects.empty()) return true;
    const auto pending = run.pending_effect();
    return pending && (pending->state() == program::ProgramPendingState::Awaiting ||
                       (pending->state() == program::ProgramPendingState::Ambiguous &&
                        run.continuation().state == program::ContinuationState::AmbiguousEffect)) &&
           effects.size() == 1 && effects.front().effect() == *pending;
}
bool has_blocking_hook_obligation(const std::vector<HookOutboxEntry>& entries) noexcept {
    return std::any_of(entries.begin(), entries.end(), [](const auto& entry) {
        const auto state = entry.data().state;
        const bool pending = state != HookExecutionState::Succeeded &&
            state != HookExecutionState::Cancelled;
        return pending && entry.data().invocation.data().delivery == HookDelivery::BlockingMandatory;
    });
}
bool budget_is_empty(const program::RunBudget& budget) noexcept {
    return budget == program::RunBudget{};
}

program::ContractManifest contract_manifest_for_artifact(
    const HarnessProgramArtifactRecord& artifact) {
    const auto projection = artifact.projection();
    if (!projection.contains("contract_manifest") ||
        !projection.at("contract_manifest").is_object() ||
        !projection.contains("contract_manifest_hash") ||
        !projection.at("contract_manifest_hash").is_string()) {
        throw std::invalid_argument("Harness contract artifact manifest is missing");
    }
    const auto manifest =
        program::ContractManifest::parse(projection.at("contract_manifest").dump());
    if (manifest.lifecycle() != program::ContractManifestLifecycle::Frozen ||
        projection.at("contract_manifest_hash") != manifest.content_hash()) {
        throw std::invalid_argument("Stored Harness contract manifest binding mismatch");
    }
    return manifest;
}

std::string contract_workspace_revision_for_artifact(
    const HarnessProgramArtifactRecord& artifact) {
    const auto projection = artifact.projection();
    if (!projection.contains("workspace_revision")) return artifact.version().id();
    if (!projection.at("workspace_revision").is_string() ||
        projection.at("workspace_revision").get<std::string>().empty()) {
        throw std::invalid_argument("Stored Harness contract workspace revision is invalid");
    }
    return projection.at("workspace_revision").get<std::string>();
}

void validate_contract_run_binding(const HarnessProgramArtifactRecord& artifact,
                                   const program::ProgramRunRecord&     run_record,
                                   const program::ContractRun&           contract_run) {
    if (run_record.owner_scope() != artifact.owner_scope() ||
        run_record.bundle_id() != artifact.bundle().id() ||
        run_record.program_version_id() != artifact.version().id()) {
        throw std::invalid_argument("Stored Harness contract Program binding mismatch");
    }
    if (contract_run.manifest().lifecycle() != program::ContractManifestLifecycle::Frozen) {
        throw std::invalid_argument("Stored Harness contract manifest is not frozen");
    }
    const auto manifest = contract_manifest_for_artifact(artifact);
    if (contract_run.manifest().serialize_canonical() != manifest.serialize_canonical()) {
        throw std::invalid_argument("Stored Harness contract manifest binding mismatch");
    }
    if (contract_run.attempt() > manifest.spec().retry_policy.max_attempts) {
        throw std::invalid_argument("Stored Harness contract attempt exceeds retry policy");
    }
    std::set<std::string, std::less<>> evidence_ids;
    for (const auto& evidence : contract_run.evidence()) {
        if (!evidence_ids.emplace(evidence.evidence_id).second ||
            evidence.manifest_hash != manifest.content_hash()) {
            throw std::invalid_argument("Stored Harness contract evidence lineage is corrupt");
        }
        if (evidence.kind == program::ContractEvidenceKind::WorkerReport) continue;
        if (evidence.program_version_id != run_record.program_version_id() ||
            evidence.run_id != run_record.run_id() ||
            evidence.artifact_hash != run_record.bundle_id()) {
            throw std::invalid_argument("Stored Harness contract evidence Program lineage mismatch");
        }
    }
    const auto status = contract_run.status();
    const auto verification = contract_run.verification();
    switch (status) {
        case program::ContractRunStatus::Frozen:
            if (contract_run.attempt() != 0 || !contract_run.evidence().empty() ||
                !contract_run.diagnostics().empty() || verification) {
                throw std::invalid_argument("Stored Harness frozen contract state is corrupt");
            }
            break;
        case program::ContractRunStatus::Running:
            if (contract_run.attempt() == 0 || verification) {
                throw std::invalid_argument("Stored Harness running contract state is corrupt");
            }
            break;
        case program::ContractRunStatus::Verified:
            if (!verification || verification->status != status || !verification->publishable) {
                throw std::invalid_argument("Stored Harness verified contract state is corrupt");
            }
            break;
        case program::ContractRunStatus::Published:
            if (!verification || verification->status != status || !verification->publishable) {
                throw std::invalid_argument("Stored Harness publication is not verified");
            }
            break;
        case program::ContractRunStatus::Blocked:
        case program::ContractRunStatus::Failed:
            if (!verification || verification->status != status || verification->publishable) {
                throw std::invalid_argument("Stored Harness rejected contract state is corrupt");
            }
            break;
    }
    if ((status == program::ContractRunStatus::Verified ||
         status == program::ContractRunStatus::Published ||
         status == program::ContractRunStatus::Blocked ||
         status == program::ContractRunStatus::Failed) &&
        !run_record.terminal_result()) {
        throw std::invalid_argument("Stored Harness contract terminal state lacks Program result");
    }
    if (verification && status != program::ContractRunStatus::Running &&
        status != program::ContractRunStatus::Frozen) {
        auto replay_json = parse_own_json(contract_run.serialize_canonical());
        replay_json["status"] = "running";
        replay_json["verification"] = nullptr;
        auto replay = program::ContractRun::parse(replay_json.dump());
        auto expected = replay.verify(run_record.program_version_id(),
                                      run_record.run_id(),
                                      contract_workspace_revision_for_artifact(artifact));
        if (status == program::ContractRunStatus::Published) expected.status = status;
        if (*verification != expected) {
            throw std::invalid_argument("Stored Harness contract verification is corrupt");
        }
    }
}

std::string program_storage_run_id(std::string_view owner_scope, std::string_view run_id) {
    return "program/" + std::to_string(owner_scope.size()) + "/" + std::string(owner_scope) + "/" +
           std::to_string(run_id.size()) + "/" + std::string(run_id);
}

int64_t unix_millis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string lowercase(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    return value;
}

json redacted_json(const json& value, const std::set<std::string>& redacted_keys,
                   std::size_t depth = 0) {
    if (value.is_object()) {
        check_walk_depth(depth, "Harness journal redaction");
        json result = json::object();
        for (const auto [key, child] : value.items()) {
            if (redacted_keys.contains(lowercase(key))) {
                result[key] = detail::kHarnessRedactedMarker;
            } else {
                result[key] = redacted_json(child, redacted_keys, depth + 1);
            }
        }
        return result;
    }
    if (value.is_array()) {
        check_walk_depth(depth, "Harness journal redaction");
        json result = json::array();
        for (const auto child : value)
            result.push_back(redacted_json(child, redacted_keys, depth + 1));
        return result;
    }
    return value;
}

std::shared_ptr<const program::detail::sqlite_v3::SqliteV3Statements> harness_v3_statements() {
    static const auto kStatements = program::detail::sqlite_v3::SqliteV3Statements::create(
        {std::string(detail::kHarnessSqliteV3TablePrefix),
         program::detail::sqlite_v3::LegacyV2HeadConfig::harness_store_defaults()});
    return kStatements;
}

constexpr std::array<std::string_view, 16> kHarnessLegacyV2GuardedTables = {
    "neograph_harness_runs",
    "neograph_harness_program_journal",
    "neograph_harness_program_events",
    "neograph_harness_program_effects",
    "neograph_harness_program_javascript_commands",
    "neograph_harness_program_context_publications",
    "neograph_harness_program_hook_outbox",
    "neograph_harness_program_lineage_heads",
    "neograph_harness_program_lineage_history",
    "neograph_harness_program_generations",
    "neograph_harness_program_generation_publications",
    "neograph_harness_program_lineage_runs",
    "neograph_harness_program_graph_migration_capsules",
    "neograph_harness_program_execution_leases",
    "neograph_harness_program_child_relation_heads",
    "neograph_harness_program_child_relations",
};

[[nodiscard]] SqliteHarnessProgramFaultPoint harness_fault_point_for_write_step(
    program::detail::sqlite_v3::SqliteWriteStep step) {
    using program::detail::sqlite_v3::SqliteWriteStep;
    switch (step) {
        case SqliteWriteStep::AfterRunSegment:
        case SqliteWriteStep::AfterLineageSegment:
        case SqliteWriteStep::AfterRelationSegment:
            return SqliteHarnessProgramFaultPoint::AfterSegment;
        case SqliteWriteStep::AfterIndexRows:
            return SqliteHarnessProgramFaultPoint::AfterIndexRows;
        case SqliteWriteStep::AfterRunRefMove:
        case SqliteWriteStep::AfterLineageRefMove:
        case SqliteWriteStep::AfterRelationRefMove:
            return SqliteHarnessProgramFaultPoint::AfterRefMove;
        case SqliteWriteStep::BeforeCommit:
            return SqliteHarnessProgramFaultPoint::BeforeCommit;
    }
    throw std::invalid_argument("Unknown SQLite v3 write step");
}

#ifdef NEOGRAPH_TESTING
std::mutex& harness_open_hook_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::string normalize_harness_open_hook_key(std::string_view database_path) {
    if (database_path.empty() || database_path.front() == ':' ||
        database_path.rfind("file:", 0) == 0) {
        return std::string(database_path);
    }
    std::error_code ec;
    const std::filesystem::path fs_path(database_path);
    auto canonical = std::filesystem::weakly_canonical(fs_path, ec);
    if (!ec) return canonical.generic_string();
    auto abs = std::filesystem::absolute(fs_path, ec);
    if (!ec) return abs.lexically_normal().generic_string();
    return fs_path.lexically_normal().generic_string();
}

std::map<std::string, detail::SqliteHarnessV3Access::OpenPragmaHook, std::less<>>&
harness_open_pragma_hook_slots() {
    static std::map<std::string, detail::SqliteHarnessV3Access::OpenPragmaHook, std::less<>> slots;
    return slots;
}

detail::SqliteHarnessV3Access::OpenPragmaHook take_harness_open_pragma_hook(std::string_view database_path) {
    const auto      key = normalize_harness_open_hook_key(database_path);
    std::lock_guard lock(harness_open_hook_mutex());
    const auto      it = harness_open_pragma_hook_slots().find(key);
    if (it == harness_open_pragma_hook_slots().end()) return {};
    auto hook = std::move(it->second);
    harness_open_pragma_hook_slots().erase(it);
    return hook;
}
#endif

}  // namespace

struct SqliteHarnessRecordStore::Impl {
    Impl(const std::string& db_path, SqliteHarnessRecordStore::Options options)
        : journal_config(std::move(options.journal_config)), write_format(options.write_format) {
        if (db_path.empty()) {
            throw std::invalid_argument("SqliteHarnessRecordStore path must not be empty");
        }
        if (options.busy_timeout.count() < 0 ||
            options.busy_timeout.count() > std::numeric_limits<int>::max()) {
            throw std::invalid_argument("SqliteHarnessRecordStore busy timeout is out of range");
        }
        if (!program::detail::record_v3::is_allowed_write_format(options.write_format)) {
            throw program::detail::sqlite_v3::SqliteV3Error(
                program::detail::sqlite_v3::SqliteV3ErrorReason::InvalidWriteFormat,
                "Unsupported SQLite HarnessRecordStore write_format: " +
                    std::to_string(options.write_format));
        }
        if (sqlite3_open_v2(db_path.c_str(), &db,
                            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                            nullptr) != SQLITE_OK) {
            const std::string message = std::string("SqliteHarnessRecordStore: open failed: ") +
                                        (db ? sqlite3_errmsg(db) : "out of memory");
            sqlite3_close(db);
            db = nullptr;
            throw std::runtime_error(message);
        }

        try {
            if (const auto* filename = sqlite3_db_filename(db, "main");
                filename && *filename) {
                std::error_code error;
                auto canonical = std::filesystem::weakly_canonical(filename, error);
                if (error)
                    canonical = std::filesystem::absolute(filename, error).lexically_normal();
                if (!error) {
                    program_coordination_key =
                        "neograph-harness-sqlite:" + canonical.generic_string();
                }
            }
            // SQLite documents that this handler waits for transient locks until
            // the configured budget is exhausted.
            // https://www.sqlite.org/c3ref/busy_timeout.html (fetched 2026-07-21)
            if (sqlite3_busy_timeout(db, static_cast<int>(options.busy_timeout.count())) !=
                SQLITE_OK) {
                throw_sqlite_error(db, "cannot configure busy timeout");
            }
#ifdef SQLITE_DBCONFIG_ENABLE_QPSG
            // Keep query plans stable across bound parameter values so SQLite
            // builds with STAT4 or small-int reprepare masks do not recompile
            // cached statements after sqlite3_clear_bindings() / sqlite3_bind_*().
            (void)sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_QPSG, 1, nullptr);
#endif
            // Retries a concurrent first open of the same file (see sqlite_wal.h).
            if (neograph::detail::sqlite_enable_wal(db, options.busy_timeout) != SQLITE_OK)
                throw_sqlite_error(db, "cannot enable WAL journaling");
#ifdef NEOGRAPH_TESTING
            const auto open_pragma_hook = take_harness_open_pragma_hook(db_path);
#else
            const std::function<void(sqlite3*)> open_pragma_hook;
#endif
            program::detail::sqlite_v3::apply_and_verify_sqlite_foreign_keys(db, open_pragma_hook);
            exec("PRAGMA synchronous=NORMAL;");
            program::detail::sqlite_v3::register_sqlite_v3_writer_generation_function(db);
            ensure_schema();
            v3_codec = std::make_unique<program::detail::sqlite_v3::SqliteV3Codec>(
                db, program::detail::record_v3::schema_data().configuration,
                /*register_write_profile=*/
                (write_format == program::detail::sqlite_v3::schema::kV3WriteFormat),
                v3_sql);
        } catch (...) {
            v3_codec.reset();
            sqlite3_close(db);
            db = nullptr;
            throw;
        }
    }

    ~Impl() {
        v3_codec.reset();
        sqlite3_close(db);
    }

    void exec(const char* sql) {
        char* error = nullptr;
        if (sqlite3_exec(db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
            std::string message = "SqliteHarnessRecordStore: SQL execution failed";
            if (error) {
                message += ": ";
                message += error;
                sqlite3_free(error);
            }
            throw std::runtime_error(std::move(message));
        }
    }

    void write_relation_head(const program::ProgramChildRelationHead& head) {
        Statement statement(
            db,
            "INSERT INTO neograph_harness_program_child_relation_heads "
            "(owner_scope, parent_run_id, record_json) VALUES(?, ?, ?) "
            "ON CONFLICT(owner_scope, parent_run_id) DO UPDATE SET record_json=excluded.record_json");
        statement.bind_text(1, head.data().owner_scope);
        statement.bind_text(2, head.data().parent_run_id);
        statement.bind_text(3, head.serialize_canonical());
        if (statement.step() != SQLITE_DONE)
            throw_sqlite_error(db, "Program child relation head write failed");
    }

    void write_relation_row(const program::ProgramChildRelation& row) {
        Statement statement(
            db,
            "INSERT INTO neograph_harness_program_child_relations "
            "(owner_scope, parent_run_id, child_run_id, ordinal, open, record_json) "
            "VALUES(?, ?, ?, ?, ?, ?) ON CONFLICT(owner_scope, parent_run_id, child_run_id) "
            "DO UPDATE SET open=excluded.open, record_json=excluded.record_json");
        statement.bind_text(1, row.owner_scope());
        statement.bind_text(2, row.parent_run_id());
        statement.bind_text(3, row.child_run_id());
        statement.bind_int64(4, static_cast<std::int64_t>(row.ordinal()));
        statement.bind_int64(5, row.is_open() ? 1 : 0);
        statement.bind_text(6, row.serialize_canonical());
        if (statement.step() != SQLITE_DONE)
            throw_sqlite_error(db, "Program child relation write failed");
    }

    // A database written before the children left the run record holds them inside the stored record. The pass that
    // creates the relation tables turns them into rows and a head (the record is not rewritten: its id binds lineage,
    // generations and receipts). A parent with several stored generations is read from its newest record.
    void materialize_legacy_relations() {
        struct Found {
            std::int64_t                                    updated_at_ms = 0;
            program::detail::transition::LegacyRelationPlan plan;
        };
        std::map<std::pair<std::string, std::string>, Found> newest;
        {
            Statement scan(db, "SELECT record_json FROM neograph_harness_runs WHERE program_run_id<>''");
            while (true) {
                const auto result = scan.step();
                if (result == SQLITE_DONE) break;
                if (result != SQLITE_ROW) throw_sqlite_error(db, "legacy child relation scan failed");
                const auto  wrapper = HarnessProgramRunRecord::parse(parse_own_json(scan.text(0)));
                const auto& record  = wrapper.run_record();
                auto        plan    = program::detail::transition::plan_legacy_relations(record);
                if (!plan) continue;
                const auto key = std::make_pair(record.owner_scope(), record.logical_run_id());
                const auto at  = newest.find(key);
                if (at == newest.end() || at->second.updated_at_ms <= record.updated_at_ms())
                    newest.insert_or_assign(key, Found{record.updated_at_ms(), std::move(*plan)});
            }
        }
        for (const auto& [key, found] : newest) {
            Statement present(db,
                              "SELECT COUNT(*) FROM neograph_harness_program_child_relation_heads "
                              "WHERE owner_scope=? AND parent_run_id=?");
            present.bind_text(1, key.first);
            present.bind_text(2, key.second);
            if (present.step() == SQLITE_ROW && present.integer(0) > 0) continue;
            write_relation_head(found.plan.head);
            for (const auto& row : found.plan.rows) write_relation_row(row);
        }
    }

    void ensure_schema() {
        exec("BEGIN IMMEDIATE;");
        try {
            exec(R"SQL(
CREATE TABLE IF NOT EXISTS neograph_harness_schema (
    singleton INTEGER PRIMARY KEY CHECK (singleton = 1),
    version   INTEGER NOT NULL
);
INSERT INTO neograph_harness_schema (singleton, version)
VALUES (1, 10)
ON CONFLICT(singleton) DO NOTHING;
CREATE TABLE IF NOT EXISTS neograph_harness_artifacts (
    artifact_id  TEXT PRIMARY KEY,
    record_json  TEXT    NOT NULL,
    created_at_ms INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS neograph_harness_runs (
    run_id           TEXT PRIMARY KEY,
    artifact_id      TEXT    NOT NULL,
    revision_digest  TEXT    NOT NULL DEFAULT '',
    protocol_version TEXT    NOT NULL DEFAULT '',
    profile          TEXT    NOT NULL DEFAULT '',
    status           TEXT    NOT NULL DEFAULT '',
    source_run_id    TEXT    NOT NULL DEFAULT '',
    source_checkpoint_id TEXT NOT NULL DEFAULT '',
    owner_scope       TEXT    NOT NULL DEFAULT '',
    bundle_id         TEXT    NOT NULL DEFAULT '',
    program_version_id TEXT   NOT NULL DEFAULT '',
    program_run_id    TEXT    NOT NULL DEFAULT '',
    journal_head      TEXT    NOT NULL DEFAULT '',
    program_publication_json TEXT NOT NULL DEFAULT '',
    record_json      TEXT    NOT NULL,
    updated_at_ms    INTEGER NOT NULL,
    FOREIGN KEY (artifact_id) REFERENCES neograph_harness_artifacts (artifact_id)
        ON DELETE RESTRICT
);
CREATE INDEX IF NOT EXISTS neograph_harness_runs_artifact
    ON neograph_harness_runs (artifact_id);
)SQL");
            Statement version(db,
                              "SELECT version FROM neograph_harness_schema WHERE singleton = 1");
            if (version.step() != SQLITE_ROW) {
                throw std::runtime_error("SqliteHarnessRecordStore: unsupported schema version");
            }
            auto schema_version = version.integer(0);
            if (schema_version == 1) {
                exec(R"SQL(
ALTER TABLE neograph_harness_runs
    ADD COLUMN revision_digest TEXT NOT NULL DEFAULT '';
ALTER TABLE neograph_harness_runs
    ADD COLUMN protocol_version TEXT NOT NULL DEFAULT '';
ALTER TABLE neograph_harness_runs
    ADD COLUMN profile TEXT NOT NULL DEFAULT '';
UPDATE neograph_harness_schema SET version = 2 WHERE singleton = 1;
)SQL");
                schema_version = 2;
            }
            if (schema_version == 2) {
                exec(R"SQL(
ALTER TABLE neograph_harness_runs
    ADD COLUMN status TEXT NOT NULL DEFAULT '';
ALTER TABLE neograph_harness_runs
    ADD COLUMN source_run_id TEXT NOT NULL DEFAULT '';
ALTER TABLE neograph_harness_runs
    ADD COLUMN source_checkpoint_id TEXT NOT NULL DEFAULT '';
)SQL");
                std::vector<std::pair<std::string, json>> records;
                Statement rows(db, "SELECT run_id, record_json FROM neograph_harness_runs");
                while (true) {
                    const auto result = rows.step();
                    if (result == SQLITE_DONE) break;
                    if (result != SQLITE_ROW) throw_sqlite_error(db, "run migration read failed");
                    records.emplace_back(rows.text(0), parse_own_json(rows.text(1)));
                }
                for (const auto& [run_id, record] : records) {
                    Statement update(db,
                                     "UPDATE neograph_harness_runs SET status=?, "
                                     "source_run_id=?, source_checkpoint_id=? WHERE run_id=?");
                    update.bind_text(1, record.value("status", ""));
                    update.bind_text(2, record.value("source_run_id", ""));
                    update.bind_text(3, record.value("source_checkpoint_id", ""));
                    update.bind_text(4, run_id);
                    if (update.step() != SQLITE_DONE) {
                        throw_sqlite_error(db, "run migration write failed");
                    }
                }
                exec("UPDATE neograph_harness_schema SET version = 3 WHERE singleton = 1;");
                schema_version = 3;
            }
            if (schema_version == 3) {
                exec(R"SQL(
ALTER TABLE neograph_harness_runs
    ADD COLUMN owner_scope TEXT NOT NULL DEFAULT '';
ALTER TABLE neograph_harness_runs
    ADD COLUMN bundle_id TEXT NOT NULL DEFAULT '';
ALTER TABLE neograph_harness_runs
    ADD COLUMN program_version_id TEXT NOT NULL DEFAULT '';
ALTER TABLE neograph_harness_runs
    ADD COLUMN program_run_id TEXT NOT NULL DEFAULT '';
ALTER TABLE neograph_harness_runs
    ADD COLUMN journal_head TEXT NOT NULL DEFAULT '';
UPDATE neograph_harness_schema SET version = 4 WHERE singleton = 1;
)SQL");
                schema_version = 4;
            }
            if (schema_version == 4) {
                exec(R"SQL(
ALTER TABLE neograph_harness_runs
    ADD COLUMN program_publication_json TEXT NOT NULL DEFAULT '';
UPDATE neograph_harness_schema SET version = 5 WHERE singleton = 1;
)SQL");
                schema_version = 5;
            }
            if (schema_version == 5) {
                exec(R"SQL(
CREATE TABLE IF NOT EXISTS neograph_harness_contract_runs (
    run_id             TEXT PRIMARY KEY,
    owner_scope        TEXT NOT NULL,
    artifact_id        TEXT NOT NULL,
    bundle_id          TEXT NOT NULL,
    program_version_id TEXT NOT NULL,
    manifest_hash      TEXT NOT NULL,
    record_json        TEXT NOT NULL,
    updated_at_ms      INTEGER NOT NULL,
    FOREIGN KEY (run_id) REFERENCES neograph_harness_runs (run_id)
        ON DELETE RESTRICT
);
UPDATE neograph_harness_schema SET version = 6 WHERE singleton = 1;
)SQL");
                schema_version = 6;
            }
            if (schema_version == 6) {
                exec(R"SQL(
CREATE TABLE IF NOT EXISTS neograph_harness_program_generation_publications (
    owner_scope    TEXT    NOT NULL,
    lineage_id     TEXT    NOT NULL,
    generation     INTEGER NOT NULL,
    generation_id  TEXT    NOT NULL,
    publication_json TEXT  NOT NULL,
    PRIMARY KEY (owner_scope, lineage_id, generation),
    FOREIGN KEY (owner_scope, lineage_id, generation)
        REFERENCES neograph_harness_program_generations
            (owner_scope, lineage_id, generation)
        ON DELETE RESTRICT
);
UPDATE neograph_harness_schema SET version = 7 WHERE singleton = 1;
)SQL");
                schema_version = 7;
            }
            if (schema_version == 7) {
                exec(R"SQL(
CREATE TABLE IF NOT EXISTS neograph_harness_program_context_publications (
    run_id      TEXT    NOT NULL,
    sequence    INTEGER NOT NULL,
    owner_scope TEXT    NOT NULL,
    record_json TEXT    NOT NULL,
    PRIMARY KEY (run_id, sequence),
    FOREIGN KEY (run_id) REFERENCES neograph_harness_runs (run_id)
        ON DELETE RESTRICT
);
UPDATE neograph_harness_schema SET version = 8 WHERE singleton = 1;
)SQL");
                schema_version = 8;
            }
            if (schema_version == 8) {
                exec(R"SQL(
CREATE TABLE IF NOT EXISTS neograph_harness_program_hook_outbox (
    run_id TEXT NOT NULL, sequence INTEGER PRIMARY KEY AUTOINCREMENT,
    owner_scope TEXT NOT NULL, invocation_id TEXT NOT NULL, head_id TEXT NOT NULL,
    record_json TEXT NOT NULL, FOREIGN KEY(run_id) REFERENCES neograph_harness_runs(run_id)
        ON DELETE RESTRICT
);
CREATE INDEX IF NOT EXISTS neograph_harness_program_hook_outbox_run
    ON neograph_harness_program_hook_outbox(run_id, sequence);
UPDATE neograph_harness_schema SET version = 9 WHERE singleton = 1;
)SQL");
                schema_version = 9;
            }
            if (schema_version == 9) {
                // Child relations (#661): one head per parent and one row per child.
                exec(R"SQL(
CREATE TABLE IF NOT EXISTS neograph_harness_program_child_relation_heads (
    owner_scope   TEXT NOT NULL,
    parent_run_id TEXT NOT NULL,
    record_json   TEXT NOT NULL,
    PRIMARY KEY (owner_scope, parent_run_id)
);
CREATE TABLE IF NOT EXISTS neograph_harness_program_child_relations (
    owner_scope   TEXT NOT NULL,
    parent_run_id TEXT NOT NULL,
    child_run_id  TEXT NOT NULL,
    ordinal       INTEGER NOT NULL,
    open          INTEGER NOT NULL,
    record_json   TEXT NOT NULL,
    PRIMARY KEY (owner_scope, parent_run_id, child_run_id),
    UNIQUE (owner_scope, parent_run_id, ordinal),
    FOREIGN KEY (owner_scope, parent_run_id)
        REFERENCES neograph_harness_program_child_relation_heads (owner_scope, parent_run_id)
        ON DELETE RESTRICT
);
CREATE INDEX IF NOT EXISTS neograph_harness_program_child_relations_open
    ON neograph_harness_program_child_relations (owner_scope, parent_run_id, open, ordinal);
UPDATE neograph_harness_schema SET version = 10 WHERE singleton = 1;
)SQL");
                materialize_legacy_relations();
                schema_version = 10;
            }
            if (schema_version != 10) {
                throw std::runtime_error("SqliteHarnessRecordStore: unsupported schema version");
            }
            exec(R"SQL(
CREATE INDEX IF NOT EXISTS neograph_harness_runs_status
    ON neograph_harness_runs (status, updated_at_ms);
CREATE INDEX IF NOT EXISTS neograph_harness_runs_source
    ON neograph_harness_runs (source_run_id)
    WHERE source_run_id <> '';
CREATE TABLE IF NOT EXISTS neograph_harness_journal (
    journal_id       INTEGER PRIMARY KEY AUTOINCREMENT,
    run_id           TEXT    NOT NULL,
    sequence         INTEGER NOT NULL,
    artifact_id      TEXT    NOT NULL,
    revision_digest  TEXT    NOT NULL,
    protocol_version TEXT    NOT NULL,
    profile          TEXT    NOT NULL,
    event_type       TEXT    NOT NULL,
    correlation_id   TEXT    NOT NULL DEFAULT '',
    node_id          TEXT    NOT NULL DEFAULT '',
    worker_id        TEXT    NOT NULL DEFAULT '',
    attempt          INTEGER NOT NULL DEFAULT 0,
    payload_json     TEXT    NOT NULL,
    created_at_ms    INTEGER NOT NULL,
    UNIQUE (run_id, sequence),
    FOREIGN KEY (run_id) REFERENCES neograph_harness_runs (run_id)
        ON DELETE RESTRICT
);
CREATE INDEX IF NOT EXISTS neograph_harness_journal_run
    ON neograph_harness_journal (run_id, sequence);
CREATE INDEX IF NOT EXISTS neograph_harness_journal_correlation
    ON neograph_harness_journal (correlation_id)
    WHERE correlation_id <> '';
CREATE TABLE IF NOT EXISTS neograph_harness_program_journal (
    run_id             TEXT    NOT NULL,
    sequence           INTEGER NOT NULL,
    owner_scope        TEXT    NOT NULL,
    bundle_id          TEXT    NOT NULL,
    program_version_id TEXT    NOT NULL,
    record_id          TEXT    NOT NULL,
    record_json        TEXT    NOT NULL,
    PRIMARY KEY (run_id, sequence),
    UNIQUE (run_id, record_id),
    FOREIGN KEY (run_id) REFERENCES neograph_harness_runs (run_id)
        ON DELETE RESTRICT
);
CREATE TABLE IF NOT EXISTS neograph_harness_program_events (
    run_id             TEXT    NOT NULL,
    sequence           INTEGER NOT NULL,
    owner_scope        TEXT    NOT NULL,
    bundle_id          TEXT    NOT NULL,
    program_version_id TEXT    NOT NULL,
    record_id          TEXT    NOT NULL,
    record_json        TEXT    NOT NULL,
    PRIMARY KEY (run_id, sequence),
    UNIQUE (run_id, record_id),
    FOREIGN KEY (run_id) REFERENCES neograph_harness_runs (run_id)
        ON DELETE RESTRICT
);
CREATE TABLE IF NOT EXISTS neograph_harness_program_effects (
    run_id      TEXT    NOT NULL,
    sequence    INTEGER NOT NULL,
    owner_scope TEXT    NOT NULL,
    record_id   TEXT    NOT NULL,
    record_json TEXT    NOT NULL,
    PRIMARY KEY (run_id, sequence),
    UNIQUE (run_id, record_id),
    FOREIGN KEY (run_id) REFERENCES neograph_harness_runs (run_id)
        ON DELETE RESTRICT
);
CREATE TABLE IF NOT EXISTS neograph_harness_program_javascript_commands (
    run_id        TEXT    NOT NULL,
    sequence      INTEGER NOT NULL,
    owner_scope   TEXT    NOT NULL,
    bundle_id     TEXT    NOT NULL,
    coordinate_id TEXT    NOT NULL,
    record_id     TEXT    NOT NULL,
    record_json   TEXT    NOT NULL,
    PRIMARY KEY (run_id, sequence),
    UNIQUE (run_id, record_id),
    FOREIGN KEY (run_id) REFERENCES neograph_harness_runs (run_id)
        ON DELETE RESTRICT
);
CREATE TABLE IF NOT EXISTS neograph_harness_program_context_publications (
    run_id      TEXT    NOT NULL,
    sequence    INTEGER NOT NULL,
    owner_scope TEXT    NOT NULL,
    record_json TEXT    NOT NULL,
    PRIMARY KEY (run_id, sequence),
    FOREIGN KEY (run_id) REFERENCES neograph_harness_runs (run_id)
        ON DELETE RESTRICT
);
CREATE TABLE IF NOT EXISTS neograph_harness_program_hook_outbox (
    run_id TEXT NOT NULL, sequence INTEGER PRIMARY KEY AUTOINCREMENT,
    owner_scope TEXT NOT NULL, invocation_id TEXT NOT NULL, head_id TEXT NOT NULL,
    record_json TEXT NOT NULL, FOREIGN KEY(run_id) REFERENCES neograph_harness_runs(run_id)
        ON DELETE RESTRICT
);
CREATE INDEX IF NOT EXISTS neograph_harness_program_hook_outbox_run
    ON neograph_harness_program_hook_outbox(run_id, sequence);
CREATE TABLE IF NOT EXISTS neograph_harness_program_lineage_heads (
    owner_scope TEXT NOT NULL,
    lineage_id  TEXT NOT NULL,
    head_id     TEXT NOT NULL,
    record_json TEXT NOT NULL,
    PRIMARY KEY (owner_scope, lineage_id)
);
CREATE TABLE IF NOT EXISTS neograph_harness_program_lineage_history (
    owner_scope TEXT NOT NULL,
    lineage_id  TEXT NOT NULL,
    head_id     TEXT NOT NULL,
    record_json TEXT NOT NULL,
    PRIMARY KEY (owner_scope, lineage_id, head_id),
    FOREIGN KEY (owner_scope, lineage_id)
        REFERENCES neograph_harness_program_lineage_heads (owner_scope, lineage_id)
        ON DELETE RESTRICT
);
CREATE TABLE IF NOT EXISTS neograph_harness_program_generations (
    owner_scope  TEXT    NOT NULL,
    lineage_id   TEXT    NOT NULL,
    generation   INTEGER NOT NULL,
    generation_id TEXT   NOT NULL,
    record_json  TEXT    NOT NULL,
    PRIMARY KEY (owner_scope, lineage_id, generation),
    UNIQUE (owner_scope, lineage_id, generation_id),
    FOREIGN KEY (owner_scope, lineage_id)
        REFERENCES neograph_harness_program_lineage_heads (owner_scope, lineage_id)
        ON DELETE RESTRICT
);
CREATE TABLE IF NOT EXISTS neograph_harness_program_generation_publications (
    owner_scope    TEXT    NOT NULL,
    lineage_id     TEXT    NOT NULL,
    generation     INTEGER NOT NULL,
    generation_id  TEXT    NOT NULL,
    publication_json TEXT  NOT NULL,
    PRIMARY KEY (owner_scope, lineage_id, generation),
    FOREIGN KEY (owner_scope, lineage_id, generation)
        REFERENCES neograph_harness_program_generations
            (owner_scope, lineage_id, generation)
        ON DELETE RESTRICT
);
CREATE TABLE IF NOT EXISTS neograph_harness_program_lineage_runs (
    owner_scope   TEXT NOT NULL,
    program_run_id TEXT NOT NULL,
    lineage_id    TEXT NOT NULL,
    PRIMARY KEY (owner_scope, program_run_id),
    FOREIGN KEY (owner_scope, lineage_id)
        REFERENCES neograph_harness_program_lineage_heads (owner_scope, lineage_id)
        ON DELETE RESTRICT
);
CREATE TABLE IF NOT EXISTS neograph_harness_program_graph_migration_capsules (
    owner_scope            TEXT NOT NULL,
    source_run_id          TEXT NOT NULL,
    source_lineage_head_id TEXT NOT NULL,
    capsule_id             TEXT NOT NULL,
    capsule_json           TEXT NOT NULL,
    PRIMARY KEY (owner_scope, source_run_id, source_lineage_head_id)
);
CREATE TABLE IF NOT EXISTS neograph_harness_program_execution_leases (
    owner_scope TEXT NOT NULL,
    program_run_id TEXT NOT NULL,
    lease_id TEXT NOT NULL,
    lease_json TEXT NOT NULL,
    PRIMARY KEY (owner_scope, program_run_id)
);
CREATE TABLE IF NOT EXISTS neograph_harness_program_child_relation_heads (
    owner_scope   TEXT NOT NULL,
    parent_run_id TEXT NOT NULL,
    record_json   TEXT NOT NULL,
    PRIMARY KEY (owner_scope, parent_run_id)
);
CREATE TABLE IF NOT EXISTS neograph_harness_program_child_relations (
    owner_scope   TEXT NOT NULL,
    parent_run_id TEXT NOT NULL,
    child_run_id  TEXT NOT NULL,
    ordinal       INTEGER NOT NULL,
    open          INTEGER NOT NULL,
    record_json   TEXT NOT NULL,
    PRIMARY KEY (owner_scope, parent_run_id, child_run_id),
    UNIQUE (owner_scope, parent_run_id, ordinal),
    FOREIGN KEY (owner_scope, parent_run_id)
        REFERENCES neograph_harness_program_child_relation_heads (owner_scope, parent_run_id)
        ON DELETE RESTRICT
);
CREATE INDEX IF NOT EXISTS neograph_harness_program_child_relations_open
    ON neograph_harness_program_child_relations (owner_scope, parent_run_id, open, ordinal);
CREATE TABLE IF NOT EXISTS neograph_harness_contract_runs (
    run_id             TEXT PRIMARY KEY,
    owner_scope        TEXT NOT NULL,
    artifact_id        TEXT NOT NULL,
    bundle_id          TEXT NOT NULL,
    program_version_id TEXT NOT NULL,
    manifest_hash      TEXT NOT NULL,
    record_json        TEXT NOT NULL,
    updated_at_ms      INTEGER NOT NULL,
    FOREIGN KEY (run_id) REFERENCES neograph_harness_runs (run_id)
        ON DELETE RESTRICT
);
)SQL");
            struct MissingGenerationPublication {
                std::string                   owner_scope;
                std::string                   lineage_id;
                std::int64_t                  generation = 0;
                program::ProgramRunGeneration record;
            };
            std::vector<MissingGenerationPublication> missing_publications;
            {
                Statement query(
                    db,
                    "SELECT g.owner_scope, g.lineage_id, g.generation, g.record_json FROM "
                    "neograph_harness_program_generations g LEFT JOIN "
                    "neograph_harness_program_generation_publications p ON "
                    "p.owner_scope=g.owner_scope AND p.lineage_id=g.lineage_id "
                    "AND p.generation=g.generation WHERE p.generation IS NULL");
                while (true) {
                    const auto result = query.step();
                    if (result == SQLITE_DONE) break;
                    if (result != SQLITE_ROW) {
                        throw_sqlite_error(
                            db, "Program generation publication migration read failed");
                    }
                    auto generation =
                        program::ProgramRunGeneration::parse(query.text(3));
                    if (query.int64(2) <= 0 ||
                        generation.owner_scope() != query.text(0) ||
                        generation.lineage_id() != query.text(1) ||
                        generation.generation() !=
                            static_cast<std::uint64_t>(query.int64(2))) {
                        throw std::invalid_argument(
                            "Stored Program generation migration binding is corrupt");
                    }
                    missing_publications.push_back(MissingGenerationPublication{
                        query.text(0), query.text(1), query.int64(2),
                        std::move(generation)});
                }
            }
            for (const auto& item : missing_publications) {
                Statement current(
                    db,
                    "SELECT program_publication_json FROM neograph_harness_runs "
                    "WHERE owner_scope=? AND program_run_id=? AND program_run_id<>''");
                current.bind_text(1, item.owner_scope);
                current.bind_text(2, item.record.initial_run_record_id());
                if (current.step() != SQLITE_ROW || current.text(0).empty()) continue;
                const auto publication =
                    program::ProgramTransitionPublication::parse(current.text(0));
                if (!publication.run_generation || !publication.run_lineage ||
                    publication.run_generation->id() != item.record.id() ||
                    publication.run_record.id() != item.record.initial_run_record_id() ||
                    publication.journal_record.id != item.record.initial_journal_head()) {
                    continue;
                }
                Statement insert(
                    db,
                    "INSERT INTO neograph_harness_program_generation_publications "
                    "(owner_scope, lineage_id, generation, generation_id, publication_json) "
                    "VALUES(?, ?, ?, ?, ?)");
                insert.bind_text(1, item.owner_scope);
                insert.bind_text(2, item.lineage_id);
                insert.bind_int64(3, item.generation);
                insert.bind_text(4, item.record.id());
                insert.bind_text(5, publication.serialize_canonical());
                if (insert.step() != SQLITE_DONE) {
                    throw_sqlite_error(db,
                                       "Program generation publication migration write failed");
                }
            }
            for (const auto& trigger_sql :
                 program::detail::sqlite_v3::build_older_binary_guard_trigger_statements(
                     detail::kHarnessOlderBinaryGuardTriggerPrefix,
                     kHarnessLegacyV2GuardedTables)) {
                exec(trigger_sql.c_str());
            }
            const program::detail::memory_v3::MemoryV3Codec configured_codec;
            (void)program::detail::sqlite_v3::initialize_sqlite_v3_schema(
                db, configured_codec, *v3_sql, write_format, &store_header_is_v3);
            store_header_checked_dv = read_data_version_locked();
            exec("COMMIT;");
        } catch (...) {
            try {
                exec("ROLLBACK;");
            } catch (...) {}
            throw;
        }
    }

    std::optional<json> load(const char* table, const char* id_column, const std::string& id) {
        validate_id(id);
        const auto lock = enter();
        const std::string sql =
            std::string("SELECT record_json FROM ") + table + " WHERE " + id_column + " = ?";
        Statement statement(db, sql.c_str());
        statement.bind_text(1, id);
        const auto result = statement.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) throw_sqlite_error(db, "read failed");
        return parse_own_json(statement.text(0));
    }

    void maybe_fail_locked(SqliteHarnessProgramFaultPoint point) {
        if (program_crash && *program_crash == point) {
            program_crash.reset();
#if defined(_WIN32)
            std::abort();
#else
            std::raise(SIGKILL);
            std::abort();
#endif
        }
        if (program_fault && *program_fault == point) {
            program_fault.reset();
            throw std::runtime_error("injected SQLite Program transition failure");
        }
    }

    std::optional<HarnessProgramArtifactRecord> load_artifact_locked(
        const std::string& artifact_id) const {
        Statement query(db,
                        "SELECT record_json FROM neograph_harness_artifacts "
                        "WHERE artifact_id=?");
        query.bind_text(1, artifact_id);
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) throw_sqlite_error(db, "Program artifact read failed");
        return HarnessProgramArtifactRecord::parse(parse_own_json(query.text(0)));
    }

    std::optional<program::ProgramExecutionLease> load_execution_lease_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        Statement query(
            db,
            "SELECT lease_json FROM neograph_harness_program_execution_leases "
            "WHERE owner_scope=? AND program_run_id=?");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, std::string(run_id));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) {
            throw_sqlite_error(db, "Program execution lease read failed");
        }
        auto lease = program::ProgramExecutionLease::parse(query.text(0));
        if (lease.owner_scope() != owner_scope || lease.run_id() != run_id) {
            throw std::invalid_argument(
                "Stored Program execution lease binding is corrupt");
        }
        return lease;
    }

    std::optional<program::GraphMigrationCapsule> load_graph_migration_capsule_locked(
        std::string_view owner_scope,
        std::string_view source_run_id,
        std::string_view source_lineage_head_id) const {
        Statement query(
            db,
            "SELECT capsule_json FROM neograph_harness_program_graph_migration_capsules "
            "WHERE owner_scope=? AND source_run_id=? AND source_lineage_head_id=?");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, std::string(source_run_id));
        query.bind_text(3, std::string(source_lineage_head_id));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) {
            throw_sqlite_error(db, "Program graph migration capsule read failed");
        }
        auto capsule = program::GraphMigrationCapsule::parse(query.text(0));
        if (capsule.owner_scope() != owner_scope ||
            capsule.source_run_id() != source_run_id ||
            capsule.source_lineage_head_id() != source_lineage_head_id) {
            throw std::invalid_argument(
                "Stored Program graph migration capsule binding is corrupt");
        }
        return capsule;
    }

    std::optional<program::ProgramChildRelationHead> load_relation_head_locked(
        std::string_view owner_scope, std::string_view parent_run_id) const {
        Statement query(db,
                        "SELECT record_json FROM neograph_harness_program_child_relation_heads "
                        "WHERE owner_scope=? AND parent_run_id=?");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, std::string(parent_run_id));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) throw_sqlite_error(db, "Program child relation head read failed");
        auto head = program::ProgramChildRelationHead::parse(query.text(0));
        if (head.data().owner_scope != owner_scope || head.data().parent_run_id != parent_run_id)
            throw std::invalid_argument("Stored Program child relation head binding is corrupt");
        return head;
    }

    std::optional<program::ProgramChildRelation> load_relation_row_locked(
        std::string_view owner_scope,
        std::string_view parent_run_id,
        std::string_view child_run_id) const {
        Statement query(db,
                        "SELECT record_json FROM neograph_harness_program_child_relations "
                        "WHERE owner_scope=? AND parent_run_id=? AND child_run_id=?");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, std::string(parent_run_id));
        query.bind_text(3, std::string(child_run_id));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) throw_sqlite_error(db, "Program child relation read failed");
        auto row = program::ProgramChildRelation::parse(query.text(0));
        if (row.owner_scope() != owner_scope || row.parent_run_id() != parent_run_id ||
            row.child_run_id() != child_run_id)
            throw std::invalid_argument("Stored Program child relation binding is corrupt");
        return row;
    }

    std::optional<HarnessProgramRunRecord> load_wrapper_locked_without_context(
        std::string_view owner_scope, std::string_view run_id) const {
        if (owner_scope.empty() || run_id.empty()) return std::nullopt;
        Statement query(db,
                        "SELECT record_json, artifact_id, owner_scope, bundle_id, "
                        "program_version_id, program_run_id, journal_head "
                        "FROM neograph_harness_runs WHERE owner_scope=? AND run_id=? "
                        "AND program_run_id<>''");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, program_storage_run_id(owner_scope, run_id));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) throw_sqlite_error(db, "Program run read failed");
        auto wrapper = HarnessProgramRunRecord::parse(parse_own_json(query.text(0)));
        if (wrapper.run_record().run_id() != run_id || wrapper.artifact_id() != query.text(1) ||
            wrapper.owner_scope() != query.text(2) || wrapper.run_record().bundle_id() != query.text(3) ||
            wrapper.run_record().program_version_id() != query.text(4) ||
            wrapper.run_record().id() != query.text(5) ||
            wrapper.run_record().journal_head() != query.text(6)) {
            throw std::invalid_argument("Stored Program run alias binding is corrupt");
        }
        const auto artifact = load_artifact_locked(wrapper.artifact_id());
        if (!artifact) throw std::invalid_argument("Stored Program run artifact is missing");
        wrapper.validate_artifact(*artifact);
        return wrapper;
    }

    std::vector<program::ProgramContextPublication> load_context_publications_locked(
        std::string_view owner_scope, std::string_view run_id,
        std::uint64_t after_sequence) const {
        const auto wrapper = load_wrapper_locked_without_context(owner_scope, run_id);
        if (!wrapper) return {};
        Statement query(db,
                        "SELECT sequence, owner_scope, record_json FROM "
                        "neograph_harness_program_context_publications "
                        "WHERE run_id=? ORDER BY sequence");
        query.bind_text(1, program_storage_run_id(owner_scope, run_id));
        std::vector<program::ProgramContextPublication> values;
        while (true) {
            const auto result = query.step();
            if (result == SQLITE_DONE) break;
            if (result != SQLITE_ROW) throw_sqlite_error(db, "Program context read failed");
            if (query.int64(0) <= 0 || query.text(1) != owner_scope) {
                throw std::invalid_argument("Stored Program context binding is corrupt");
            }
            const auto encoded = program::detail::parse_json_strict(query.text(2));
            if (!encoded.is_object() || !encoded.contains("epoch") ||
                !encoded.contains("artifacts") || !encoded.contains("assembly_receipt") ||
                !encoded.at("artifacts").is_array()) {
                throw std::invalid_argument("Stored Program context publication is corrupt");
            }
            auto epoch = ContextEpoch::parse(
                program::detail::canonical_json_bytes(encoded.at("epoch")));
            std::vector<ContextArtifact> artifacts;
            for (const auto& artifact : encoded.at("artifacts")) {
                artifacts.push_back(ContextArtifact::parse(
                    program::detail::canonical_json_bytes(artifact)));
            }
            auto receipt = ContextAssemblyReceipt::parse(
                program::detail::canonical_json_bytes(encoded.at("assembly_receipt")), epoch,
                artifacts);
            program::ProgramContextPublication context{
                std::move(epoch), std::move(artifacts), std::move(receipt)};
            program::validate_program_context_publication(context, wrapper->run_record());
            if (context.epoch.sequence() != static_cast<std::uint64_t>(query.int64(0))) {
                throw std::invalid_argument("Stored Program context sequence is corrupt");
            }
            values.push_back(std::move(context));
        }
        if (!program::detail::transition::context_chain_is_intact(values)) {
            throw std::invalid_argument("Stored Program context history is corrupt");
        }
        if (!after_sequence) return values;
        std::vector<program::ProgramContextPublication> result;
        for (const auto& context : values) {
            if (context.epoch.sequence() > after_sequence) result.push_back(context);
        }
        return result;
    }

    std::vector<HookOutboxEntry> load_hook_outbox_entries_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        const auto wrapper = load_wrapper_locked_without_context(owner_scope, run_id);
        if (!wrapper) return {};
        Statement query(db, "SELECT owner_scope, invocation_id, head_id, record_json FROM "
                            "neograph_harness_program_hook_outbox WHERE run_id=? ORDER BY sequence");
        query.bind_text(1, program_storage_run_id(owner_scope, run_id));
        program::detail::transition::HookHeadFold heads;
        while (query.step() == SQLITE_ROW) {
            auto entry = HookOutboxEntry::parse(query.text(3));
            if (query.text(0) != owner_scope || query.text(1) != entry.data().invocation.id() ||
                query.text(2) != entry.id())
                throw std::invalid_argument("Stored Harness Program hook binding is corrupt");
            if (!heads.append_checked(entry, wrapper->run_record()))
                throw std::invalid_argument("Stored Harness Program hook transition is corrupt");
        }
        return std::move(heads).heads();
    }

    void validate_publication_locked(const HarnessProgramRunRecord& wrapper,
                                     std::string_view               row_journal_head,
                                     std::string_view               publication_bytes) const {
        const auto  publication = program::ProgramTransitionPublication::parse(publication_bytes);
        const auto& run         = wrapper.run_record();
        const auto  storage_run_id = program_storage_run_id(run.owner_scope(), run.run_id());
        if (publication.serialize_canonical() != publication_bytes ||
            run.journal_head() != row_journal_head) {
            throw std::invalid_argument("Stored Program publication binding is corrupt");
        }
        std::uint64_t expected_journal_count = publication.journal_record.sequence;
        if (publication.journal_record.id == row_journal_head) {
            if (publication.run_record.serialize_canonical() != run.serialize_canonical()) {
                throw std::invalid_argument("Stored Program publication binding is corrupt");
            }
        } else {
            Statement head_journal_stmt(
                db,
                "SELECT record_json FROM neograph_harness_program_journal "
                "WHERE run_id=? AND record_id=? AND owner_scope=? "
                "AND bundle_id=? AND program_version_id=?");
            head_journal_stmt.bind_text(1, storage_run_id);
            head_journal_stmt.bind_text(2, std::string(row_journal_head));
            head_journal_stmt.bind_text(3, run.owner_scope());
            head_journal_stmt.bind_text(4, run.bundle_id());
            head_journal_stmt.bind_text(5, run.program_version_id());
            if (head_journal_stmt.step() != SQLITE_ROW) {
                throw std::invalid_argument("Stored Program takeover journal head is missing");
            }
            const auto head_journal =
                program::ProgramJournalRecord::parse(head_journal_stmt.text(0));
            if (head_journal.id != row_journal_head ||
                head_journal.continuation != run.continuation() ||
                run.continuation().state != program::ContinuationState::Running ||
                run.continuation().fence <= publication.run_record.continuation().fence ||
                head_journal.sequence !=
                    publication.journal_record.sequence +
                        (run.continuation().fence -
                         publication.run_record.continuation().fence)) {
                throw std::invalid_argument("Stored Program takeover head binding is corrupt");
            }
            expected_journal_count = head_journal.sequence;
        }

        Statement journal(db,
                          "SELECT record_json FROM neograph_harness_program_journal "
                          "WHERE run_id=? AND sequence=? AND record_id=? "
                          "AND owner_scope=? AND bundle_id=? AND program_version_id=?");
        journal.bind_text(1, storage_run_id);
        journal.bind_int64(2, static_cast<std::int64_t>(publication.journal_record.sequence));
        journal.bind_text(3, publication.journal_record.id);
        journal.bind_text(4, run.owner_scope());
        journal.bind_text(5, run.bundle_id());
        journal.bind_text(6, run.program_version_id());
        if (journal.step() != SQLITE_ROW ||
            journal.text(0) != publication.journal_record.serialize_canonical()) {
            throw std::invalid_argument("Stored Program publication journal is missing");
        }

        for (const auto& event : publication.events) {
            Statement stored(db,
                             "SELECT record_json FROM neograph_harness_program_events "
                             "WHERE run_id=? AND sequence=? AND record_id=? "
                             "AND owner_scope=? AND bundle_id=? AND program_version_id=?");
            stored.bind_text(1, storage_run_id);
            stored.bind_int64(2, static_cast<std::int64_t>(event.sequence));
            stored.bind_text(3, event.id);
            stored.bind_text(4, run.owner_scope());
            stored.bind_text(5, run.bundle_id());
            stored.bind_text(6, run.program_version_id());
            if (stored.step() != SQLITE_ROW || stored.text(0) != event.serialize_canonical()) {
                throw std::invalid_argument("Stored Program publication event is missing");
            }
        }
        for (const auto& effect : publication.effects) {
            Statement stored(db,
                             "SELECT record_json FROM neograph_harness_program_effects "
                             "WHERE run_id=? AND sequence=? AND record_id=? AND owner_scope=?");
            stored.bind_text(1, storage_run_id);
            stored.bind_int64(2, static_cast<std::int64_t>(effect.sequence()));
            stored.bind_text(3, effect.id());
            stored.bind_text(4, run.owner_scope());
            if (stored.step() != SQLITE_ROW || stored.text(0) != effect.serialize_canonical()) {
                throw std::invalid_argument("Stored Program publication effect is missing");
            }
        }
        for (const auto& command : publication.commands) {
            Statement stored(db,
                             "SELECT record_json FROM neograph_harness_program_javascript_commands "
                             "WHERE run_id=? AND sequence=? AND record_id=? AND owner_scope=? "
                             "AND bundle_id=? AND coordinate_id=?");
            stored.bind_text(1, storage_run_id);
            stored.bind_int64(2, static_cast<std::int64_t>(command.sequence()));
            stored.bind_text(3, command.id());
            stored.bind_text(4, run.owner_scope());
            stored.bind_text(5, run.bundle_id());
            stored.bind_text(6, command.coordinate_id());
            if (stored.step() != SQLITE_ROW || stored.text(0) != command.serialize_canonical()) {
                throw std::invalid_argument(
                    "Stored Program publication JavaScript command is missing");
            }
        }
        const auto contexts = load_context_publications_locked(run.owner_scope(), run.run_id(), 0);
        if (publication.context_publication &&
            std::none_of(contexts.begin(), contexts.end(), [&](const auto& context) {
                return context.epoch.id() == publication.context_publication->epoch.id();
            })) {
            throw std::invalid_argument("Stored Program publication context is missing");
        }

        const auto require_count = [&](const char* table, std::uint64_t expected) {
            const std::string sql =
                std::string("SELECT COUNT(*) FROM ") + table + " WHERE run_id=?";
            Statement count(db, sql.c_str());
            count.bind_text(1, storage_run_id);
            if (count.step() != SQLITE_ROW ||
                static_cast<std::uint64_t>(count.int64(0)) != expected) {
                throw std::invalid_argument("Stored Program publication sequence is incomplete");
            }
        };
        require_count("neograph_harness_program_journal", expected_journal_count);
        require_count("neograph_harness_program_events", run.event_sequence());
        require_count("neograph_harness_program_effects", run.effect_sequence());
    }

    std::optional<HarnessProgramRunRecord> load_wrapper_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        if (owner_scope.empty() || run_id.empty()) return std::nullopt;
        Statement query(
            db,
            "SELECT record_json, artifact_id, owner_scope, bundle_id, "
            "program_version_id, program_run_id, journal_head, program_publication_json "
            "FROM neograph_harness_runs "
            "WHERE owner_scope=? AND run_id=? AND program_run_id<>''");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, program_storage_run_id(owner_scope, run_id));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) throw_sqlite_error(db, "Program run read failed");
#ifdef NEOGRAPH_TESTING
        if (auto callback = std::exchange(program_run_read_callback, {})) callback();
#endif
        auto wrapper = HarnessProgramRunRecord::parse(parse_own_json(query.text(0)));
        if (wrapper.run_record().run_id() != run_id) {
            throw std::invalid_argument("Stored Program run alias is corrupt");
        }
        if (wrapper.artifact_id() != query.text(1) || wrapper.owner_scope() != query.text(2) ||
            wrapper.run_record().bundle_id() != query.text(3) ||
            wrapper.run_record().program_version_id() != query.text(4) ||
            wrapper.run_record().id() != query.text(5) ||
            wrapper.run_record().journal_head() != query.text(6)) {
            throw std::invalid_argument("Stored Program run alias binding is corrupt");
        }
        const auto artifact = load_artifact_locked(wrapper.artifact_id());
        if (!artifact) throw std::invalid_argument("Stored Program run artifact is missing");
        wrapper.validate_artifact(*artifact);
        validate_publication_locked(wrapper, query.text(6), query.text(7));
        return wrapper;
    }

    std::optional<std::pair<HarnessProgramRunRecord, program::ProgramJournalRecord>>
    latest_with_wrapper_v2_locked(std::string_view owner_scope,
                                  std::string_view run_id) const {
        if (owner_scope.empty() || run_id.empty()) return std::nullopt;
        Statement query(db,
                        "SELECT j.record_json, r.bundle_id, r.program_version_id, "
                        "j.owner_scope, j.bundle_id, j.program_version_id "
                        "FROM neograph_harness_runs r "
                        "LEFT JOIN neograph_harness_program_journal j ON r.run_id=j.run_id "
                        "WHERE r.owner_scope=? AND r.run_id=? AND r.program_run_id<>'' "
                        "ORDER BY j.sequence DESC LIMIT 1");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, program_storage_run_id(owner_scope, run_id));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) throw_sqlite_error(db, "Program journal read failed");
        // Keep this stepped SELECT alive while validating the wrapper. Its read
        // snapshot includes both records even if another WAL connection commits
        // a newer head. The LEFT JOIN also retains runs with a missing journal
        // so the ordinary publication validation still rejects corruption.
        const auto wrapper = load_wrapper_locked(owner_scope, run_id);
        if (!wrapper) throw std::invalid_argument("Stored Program journal run is missing");
        auto record = program::ProgramJournalRecord::parse(query.text(0));
        if (record.id != wrapper->run_record().journal_head() || record.run_id != run_id ||
            record.bundle_id != query.text(1) || record.program_version_id != query.text(2) ||
            query.text(3) != owner_scope || query.text(4) != query.text(1) ||
            query.text(5) != query.text(2)) {
            throw std::invalid_argument("Stored Program journal binding is corrupt");
        }
        return std::make_pair(*wrapper, std::move(record));
    }

    std::optional<program::ProgramRunPublicationHead> run_publication_head_v2_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        auto pair = latest_with_wrapper_v2_locked(owner_scope, run_id);
        if (!pair) return std::nullopt;
        program::ProgramRunPublicationHead head{pair->first.run_record(), std::move(pair->second)};
        program::detail::validate_run_publication_head(
            head.run_record, head.journal_record, owner_scope, run_id);
        return head;
    }

    std::optional<program::ProgramCommandPublicationHead> command_publication_head_v2_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        auto head = run_publication_head_v2_locked(owner_scope, run_id);
        if (!head) return std::nullopt;
        std::optional<program::ProgramJavaScriptCommandJournalEntry> latest_command;
        Statement query(
            db,
            "SELECT sequence, record_json, owner_scope, bundle_id, coordinate_id, record_id "
            "FROM neograph_harness_program_javascript_commands "
            "WHERE run_id=? ORDER BY sequence DESC LIMIT 1");
        query.bind_text(1, program_storage_run_id(owner_scope, run_id));
        const auto result = query.step();
        if (result == SQLITE_ROW) {
            auto command = program::ProgramJavaScriptCommandJournalEntry::parse(query.text(1));
            if (query.int64(0) <= 0 ||
                command.sequence() != static_cast<std::uint64_t>(query.int64(0)) ||
                query.text(2) != owner_scope ||
                command.bundle_id() != query.text(3) ||
                command.bundle_id() != head->run_record.bundle_id() ||
                command.coordinate_id() != query.text(4) ||
                command.id() != query.text(5)) {
                throw std::invalid_argument("Stored Program JavaScript command binding is corrupt");
            }
            latest_command = std::move(command);
        } else if (result != SQLITE_DONE) {
            throw_sqlite_error(db, "Program JavaScript command head read failed");
        }
        program::ProgramCommandPublicationHead out{
            std::move(head->run_record), std::move(head->journal_record),
            std::move(latest_command)};
        program::detail::validate_command_publication_head(out, owner_scope, run_id);
        return out;
    }

    std::optional<program::ProgramRunRecord> run_v2_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        const auto wrapper = load_wrapper_locked(owner_scope, run_id);
        if (!wrapper) return std::nullopt;
        return wrapper->run_record();
    }

    std::optional<program::ProgramJournalRecord> latest_v2_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        auto pair = latest_with_wrapper_v2_locked(owner_scope, run_id);
        if (!pair) return std::nullopt;
        return std::move(pair->second);
    }

    std::vector<program::ProgramEvent> events_v2_locked(
        std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
        if (owner_scope.empty() || run_id.empty()) return {};
        const auto wrapper = load_wrapper_locked(owner_scope, run_id);
        if (!wrapper) return {};
        if (after_sequence > static_cast<std::uint64_t>(INT64_MAX)) {
            throw std::invalid_argument("Program event sequence is out of SQLite range");
        }
        Statement query(db,
                        "SELECT e.sequence, e.record_json, r.bundle_id, r.program_version_id, "
                        "e.owner_scope, e.bundle_id, e.program_version_id "
                        "FROM neograph_harness_program_events e "
                        "JOIN neograph_harness_runs r ON r.run_id=e.run_id "
                        "WHERE r.owner_scope=? AND r.run_id=? AND e.sequence>? "
                        "ORDER BY e.sequence");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, program_storage_run_id(owner_scope, run_id));
        query.bind_int64(3, static_cast<std::int64_t>(after_sequence));
        std::vector<program::ProgramEvent> values;
        while (true) {
            const auto result = query.step();
            if (result == SQLITE_DONE) break;
            if (result != SQLITE_ROW) throw_sqlite_error(db, "Program event read failed");
            auto event = program::ProgramEvent::parse(query.text(1));
            if (event.sequence != static_cast<std::uint64_t>(query.int64(0)) ||
                event.run_id != run_id || event.bundle_id != query.text(2) ||
                event.program_version_id != query.text(3) || query.text(4) != owner_scope ||
                query.text(5) != query.text(2) || query.text(6) != query.text(3)) {
                throw std::invalid_argument("Stored Program event binding is corrupt");
            }
            values.push_back(std::move(event));
        }
        return values;
    }

    std::vector<program::ProgramEffectOutboxEntry> effects_v2_locked(
        std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
        if (owner_scope.empty() || run_id.empty()) return {};
        const auto wrapper = load_wrapper_locked(owner_scope, run_id);
        if (!wrapper) return {};
        if (after_sequence > static_cast<std::uint64_t>(INT64_MAX)) {
            throw std::invalid_argument("Program effect sequence is out of SQLite range");
        }
        Statement query(db,
                        "SELECT e.sequence, e.record_json, e.owner_scope "
                        "FROM neograph_harness_program_effects e "
                        "JOIN neograph_harness_runs r ON r.run_id=e.run_id "
                        "WHERE r.owner_scope=? AND r.run_id=? AND e.sequence>? "
                        "ORDER BY e.sequence");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, program_storage_run_id(owner_scope, run_id));
        query.bind_int64(3, static_cast<std::int64_t>(after_sequence));
        std::vector<program::ProgramEffectOutboxEntry> values;
        while (true) {
            const auto result = query.step();
            if (result == SQLITE_DONE) break;
            if (result != SQLITE_ROW) throw_sqlite_error(db, "Program effect read failed");
            auto effect = program::ProgramEffectOutboxEntry::parse(query.text(1));
            if (effect.sequence() != static_cast<std::uint64_t>(query.int64(0)) ||
                query.text(2) != owner_scope) {
                throw std::invalid_argument("Stored Program effect binding is corrupt");
            }
            values.push_back(std::move(effect));
        }
        return values;
    }

    std::vector<program::ProgramJavaScriptCommandJournalEntry> javascript_commands_v2_locked(
        std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
        if (owner_scope.empty() || run_id.empty()) return {};
        const auto wrapper = load_wrapper_locked(owner_scope, run_id);
        if (!wrapper) return {};
        if (after_sequence > static_cast<std::uint64_t>(INT64_MAX)) {
            throw std::invalid_argument(
                "Program JavaScript command sequence is out of SQLite range");
        }
        Statement query(db,
                        "SELECT c.sequence, c.record_json, c.owner_scope, c.bundle_id, "
                        "c.coordinate_id, c.record_id "
                        "FROM neograph_harness_program_javascript_commands c "
                        "JOIN neograph_harness_runs r ON r.run_id=c.run_id "
                        "WHERE r.owner_scope=? AND r.run_id=? AND c.sequence>? "
                        "ORDER BY c.sequence");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, program_storage_run_id(owner_scope, run_id));
        query.bind_int64(3, static_cast<std::int64_t>(after_sequence));
        std::vector<program::ProgramJavaScriptCommandJournalEntry> values;
        auto expected_sequence = after_sequence;
        while (true) {
            const auto result = query.step();
            if (result == SQLITE_DONE) break;
            if (result != SQLITE_ROW) {
                throw_sqlite_error(db, "Program JavaScript command read failed");
            }
            auto command = program::ProgramJavaScriptCommandJournalEntry::parse(query.text(1));
            if (expected_sequence == std::numeric_limits<std::uint64_t>::max() ||
                command.sequence() != ++expected_sequence ||
                command.sequence() != static_cast<std::uint64_t>(query.int64(0)) ||
                query.text(2) != owner_scope || command.bundle_id() != query.text(3) ||
                command.coordinate_id() != query.text(4) || command.id() != query.text(5)) {
                throw std::invalid_argument("Stored Program JavaScript command binding is corrupt");
            }
            values.push_back(std::move(command));
        }
        return values;
    }

    std::vector<program::ProgramContextPublication> context_publications_v2_locked(
        std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
        if (owner_scope.empty() || run_id.empty()) return {};
        if (after_sequence > static_cast<std::uint64_t>(INT64_MAX)) {
            throw std::invalid_argument("Program context sequence is out of SQLite range");
        }
        return load_context_publications_locked(owner_scope, run_id, after_sequence);
    }

    std::vector<program::ProgramChildSynthesisRecord> child_syntheses_v2_locked(
        std::string_view, std::string_view) const {
        return {};
    }

    std::vector<HookOutboxEntry> hook_outbox_entries_v2_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        if (owner_scope.empty() || run_id.empty()) return {};
        const auto wrapper = load_wrapper_locked(owner_scope, run_id);
        if (!wrapper) return {};
        auto entries = load_hook_outbox_entries_locked(owner_scope, run_id);
        if (!program::is_valid_program_hook_history_append({}, entries, wrapper->run_record())) {
            throw std::invalid_argument("Stored Harness Program hook outbox is corrupt");
        }
        return entries;
    }

    void verify_stored_history_v2_locked(std::string_view owner_scope,
                                         std::string_view run_id) const {
        (void)context_publications_v2_locked(owner_scope, run_id, 0);
        (void)hook_outbox_entries_v2_locked(owner_scope, run_id);
    }

    std::optional<program::MigrationPlan> migration_plan_v2_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        const auto wrapper = load_wrapper_locked(owner_scope, run_id);
        if (!wrapper) return std::nullopt;
        Statement query(db,
                        "SELECT program_publication_json FROM neograph_harness_runs "
                        "WHERE owner_scope=? AND run_id=? AND program_run_id<>''");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, program_storage_run_id(owner_scope, run_id));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) throw_sqlite_error(db, "Program migration read failed");
        if (query.text(0).empty()) {
            throw std::invalid_argument("Stored Program migration publication is missing");
        }
        const auto publication = program::ProgramTransitionPublication::parse(query.text(0));
        if (publication.run_record.run_id() != run_id ||
            publication.run_record.owner_scope() != owner_scope) {
            throw std::invalid_argument("Stored Program migration publication binding is corrupt");
        }
        return publication.migration_plan;
    }

    std::optional<program::ProgramRunLineage> lineage_v2_locked(
        std::string_view owner_scope, std::string_view lineage_id) const {
        if (owner_scope.empty() || lineage_id.empty()) return std::nullopt;
        Statement query(db,
                        "SELECT head_id, record_json FROM "
                        "neograph_harness_program_lineage_heads "
                        "WHERE owner_scope=? AND lineage_id=?");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, std::string(lineage_id));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) throw_sqlite_error(db, "Program lineage read failed");
        auto lineage = program::ProgramRunLineage::parse(query.text(1));
        if (lineage.id() != query.text(0) || lineage.owner_scope() != owner_scope ||
            lineage.lineage_id() != lineage_id) {
            throw std::invalid_argument("Stored Program lineage binding is corrupt");
        }
        return lineage;
    }

    std::optional<std::string> run_lineage_id_v2_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        if (owner_scope.empty() || run_id.empty()) return std::nullopt;
        Statement query(db,
                        "SELECT lineage_id FROM neograph_harness_program_lineage_runs "
                        "WHERE owner_scope=? AND program_run_id=?");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, std::string(run_id));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) throw_sqlite_error(db, "Program run lineage id read failed");
        return query.text(0);
    }

    std::optional<program::ProgramRunLineage> run_lineage_v2_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        if (owner_scope.empty() || run_id.empty()) return std::nullopt;
        Statement query(db,
                        "SELECT r.lineage_id, h.head_id, h.record_json FROM "
                        "neograph_harness_program_lineage_runs r "
                        "JOIN neograph_harness_program_lineage_heads h "
                        "ON h.owner_scope=r.owner_scope AND h.lineage_id=r.lineage_id "
                        "WHERE r.owner_scope=? AND r.program_run_id=?");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, std::string(run_id));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) throw_sqlite_error(db, "Program run lineage read failed");
        auto lineage = program::ProgramRunLineage::parse(query.text(2));
        if (lineage.lineage_id() != query.text(0) || lineage.id() != query.text(1) ||
            lineage.owner_scope() != owner_scope) {
            throw std::invalid_argument("Stored Program run lineage association is corrupt");
        }
        return lineage;
    }

    std::optional<program::ProgramRunLineage> lineage_head_v2_locked(
        std::string_view owner_scope, std::string_view lineage_id, std::string_view head_id) const {
        if (owner_scope.empty() || lineage_id.empty() || head_id.empty()) return std::nullopt;
        Statement query(db,
                        "SELECT record_json FROM neograph_harness_program_lineage_history "
                        "WHERE owner_scope=? AND lineage_id=? AND head_id=?");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, std::string(lineage_id));
        query.bind_text(3, std::string(head_id));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) throw_sqlite_error(db, "Program lineage history read failed");
        auto lineage = program::ProgramRunLineage::parse(query.text(0));
        if (lineage.id() != head_id || lineage.owner_scope() != owner_scope ||
            lineage.lineage_id() != lineage_id) {
            throw std::invalid_argument("Stored Program lineage history binding is corrupt");
        }
        return lineage;
    }

    std::optional<program::ProgramRunGeneration> generation_v2_locked(
        std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const {
        if (owner_scope.empty() || lineage_id.empty() || generation == 0) return std::nullopt;
        if (generation > static_cast<std::uint64_t>(INT64_MAX)) {
            throw std::invalid_argument("Program generation is out of SQLite range");
        }
        Statement query(db,
                        "SELECT generation_id, record_json FROM "
                        "neograph_harness_program_generations "
                        "WHERE owner_scope=? AND lineage_id=? AND generation=?");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, std::string(lineage_id));
        query.bind_int64(3, static_cast<std::int64_t>(generation));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) throw_sqlite_error(db, "Program generation read failed");
        auto value = program::ProgramRunGeneration::parse(query.text(1));
        if (value.id() != query.text(0) || value.owner_scope() != owner_scope ||
            value.lineage_id() != lineage_id || value.generation() != generation) {
            throw std::invalid_argument("Stored Program generation binding is corrupt");
        }
        return value;
    }

    std::optional<program::ProgramTransitionPublication> generation_initial_publication_v2_locked(
        std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const {
        if (owner_scope.empty() || lineage_id.empty() || generation == 0) return std::nullopt;
        if (generation > static_cast<std::uint64_t>(INT64_MAX)) {
            throw std::invalid_argument("Program generation is out of SQLite range");
        }
        Statement query(
            db,
            "SELECT p.generation_id, p.publication_json, g.generation_id FROM "
            "neograph_harness_program_generation_publications p "
            "JOIN neograph_harness_program_generations g "
            "ON g.owner_scope=p.owner_scope AND g.lineage_id=p.lineage_id "
            "AND g.generation=p.generation "
            "WHERE p.owner_scope=? AND p.lineage_id=? AND p.generation=?");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, std::string(lineage_id));
        query.bind_int64(3, static_cast<std::int64_t>(generation));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) {
            throw_sqlite_error(db, "Program generation publication read failed");
        }
        auto publication = program::ProgramTransitionPublication::parse(query.text(1));
        if (!publication.run_generation || !publication.run_lineage ||
            query.text(0) != query.text(2) ||
            publication.run_generation->id() != query.text(2) ||
            publication.run_generation->owner_scope() != owner_scope ||
            publication.run_generation->lineage_id() != lineage_id ||
            publication.run_generation->generation() != generation) {
            throw std::invalid_argument(
                "Stored Program generation publication binding is corrupt");
        }
        return publication;
    }

    std::optional<program::GraphMigrationCapsule> graph_migration_capsule_v2_locked(
        std::string_view owner_scope,
        std::string_view source_run_id,
        std::string_view source_lineage_head_id) const {
        if (owner_scope.empty() || source_run_id.empty() || source_lineage_head_id.empty()) {
            return std::nullopt;
        }
        return load_graph_migration_capsule_locked(
            owner_scope, source_run_id, source_lineage_head_id);
    }

    std::optional<program::ProgramExecutionLease> execution_lease_v2_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        if (owner_scope.empty() || run_id.empty()) return std::nullopt;
        return load_execution_lease_locked(owner_scope, run_id);
    }

    std::optional<program::ProgramChildRelationHead> child_relation_head_v2_locked(
        std::string_view owner_scope, std::string_view parent_run_id) const {
        if (owner_scope.empty() || parent_run_id.empty()) return std::nullopt;
        return load_relation_head_locked(owner_scope, parent_run_id);
    }

    std::optional<program::ProgramChildRelation> child_relation_v2_locked(
        std::string_view owner_scope,
        std::string_view parent_run_id,
        std::string_view child_run_id) const {
        if (owner_scope.empty() || parent_run_id.empty() || child_run_id.empty()) {
            return std::nullopt;
        }
        return load_relation_row_locked(owner_scope, parent_run_id, child_run_id);
    }

    std::vector<program::ProgramChildRelation> child_relations_v2_locked(
        std::string_view owner_scope, std::string_view parent_run_id, bool open_only) const {
        if (owner_scope.empty() || parent_run_id.empty()) return {};
        Statement query(db,
                        open_only ? "SELECT record_json FROM neograph_harness_program_child_relations "
                                    "WHERE owner_scope=? AND parent_run_id=? AND open=1 ORDER BY ordinal"
                                  : "SELECT record_json FROM neograph_harness_program_child_relations "
                                    "WHERE owner_scope=? AND parent_run_id=? ORDER BY ordinal");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, std::string(parent_run_id));
        std::vector<program::ProgramChildRelation> rows;
        while (true) {
            const auto result = query.step();
            if (result == SQLITE_DONE) break;
            if (result != SQLITE_ROW) throw_sqlite_error(db, "Program child relation read failed");
            auto row = program::ProgramChildRelation::parse(query.text(0));
            if (row.owner_scope() != owner_scope || row.parent_run_id() != parent_run_id) {
                throw std::invalid_argument("Stored Program child relation binding is corrupt");
            }
            rows.push_back(std::move(row));
        }
        return rows;
    }

    std::optional<HarnessProgramRunRecord> resolve_program_run_v2_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        Statement query(
            db,
            "SELECT record_json, artifact_id, owner_scope, bundle_id, "
            "program_version_id, program_run_id, journal_head, program_publication_json "
            "FROM neograph_harness_runs "
            "WHERE owner_scope=? AND run_id=? AND program_run_id<>''");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, program_storage_run_id(owner_scope, run_id));
        const auto result = query.step();
        if (result == SQLITE_DONE) return std::nullopt;
        if (result != SQLITE_ROW) throw_sqlite_error(db, "Program run alias read failed");
        const auto artifact_id = query.text(1);
        const auto artifact    = load_artifact_locked(artifact_id);
        if (!artifact) throw std::invalid_argument("Stored Program run artifact is missing");
        auto wrapper = HarnessProgramRunRecord::parse(parse_own_json(query.text(0)));
        if (wrapper.run_record().run_id() != run_id) {
            throw std::invalid_argument("Stored Program run alias is corrupt");
        }
        if (wrapper.artifact_id() != artifact_id || wrapper.owner_scope() != query.text(2) ||
            wrapper.run_record().bundle_id() != query.text(3) ||
            wrapper.run_record().program_version_id() != query.text(4) ||
            wrapper.run_record().id() != query.text(5) ||
            wrapper.run_record().journal_head() != query.text(6)) {
            throw std::invalid_argument("Stored Program run alias does not match SQLite binding");
        }
        const auto publication = program::ProgramTransitionPublication::parse(query.text(7));
        if (publication.serialize_canonical() != query.text(7) ||
            publication.run_record.serialize_canonical() !=
                wrapper.run_record().serialize_canonical() ||
            publication.journal_record.id != query.text(6)) {
            throw std::invalid_argument("Stored Program run publication is corrupt");
        }
        wrapper.validate_artifact(*artifact);
        return wrapper;
    }

    std::optional<std::uint64_t> read_data_version_locked() const {
        Statement query(db, "PRAGMA main.data_version;");
        const int rc = query.step();
        if (rc != SQLITE_ROW || query.column_type(0) != SQLITE_INTEGER) return std::nullopt;
        const auto raw = query.int64(0);
        if (raw < 0) return std::nullopt;
        return static_cast<std::uint64_t>(raw);
    }

    bool refresh_store_header_is_v3_locked() const {
        if (store_header_is_v3) return true;
        const auto dv = read_data_version_locked();
        if (dv && store_header_checked_dv && *store_header_checked_dv == *dv) {
            return false;
        }
        Statement query(db, v3_sql->select_store_header.c_str());
        const int rc = query.step();
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
            throw_sqlite_error(db, "store header read failed");
        }
        if (rc == SQLITE_ROW && query.column_type(2) == SQLITE_INTEGER &&
            query.int64(2) == program::detail::sqlite_v3::schema::kV3WriteFormat) {
            store_header_is_v3 = true;
        }
        store_header_checked_dv = dv;
        return store_header_is_v3;
    }

    void guard_v2_stream_layout_locked(
        program::detail::sqlite_v3::SqliteStreamLayout layout,
        std::string_view                               stream_kind,
        std::string_view                               stream_id) const {
        using program::detail::sqlite_v3::SqliteStreamLayout;
        using program::detail::sqlite_v3::SqliteV3Error;
        using program::detail::sqlite_v3::SqliteV3ErrorReason;
        if (layout == SqliteStreamLayout::V3 || layout == SqliteStreamLayout::V3Seeded) {
            throw SqliteV3Error(
                SqliteV3ErrorReason::V3StreamUnderWriteFormat2,
                "SQLite write_format " +
                    std::to_string(program::detail::sqlite_v3::schema::kV2WriteFormat) +
                    " cannot target v3 " + std::string(stream_kind) +
                    " stream: " + std::string(stream_id));
        }
    }

    void guard_v2_run_associated_lineages_locked(
        const program::detail::sqlite_v3::SqliteLayoutSource& v3_source,
        std::string_view                                      owner_scope,
        std::string_view                                      run_id) const {
        if (owner_scope.empty() || run_id.empty()) return;
        const std::string default_lid = program::program_run_lineage_id(owner_scope, run_id);
        guard_v2_stream_layout_locked(
            program::detail::sqlite_v3::route_lineage_stream(
                db, v3_source, owner_scope, default_lid, nullptr, std::nullopt, v3_sql),
            "lineage", default_lid);

        const auto v2_lid = run_lineage_id_v2_locked(owner_scope, run_id);
        if (v2_lid && *v2_lid != default_lid) {
            guard_v2_stream_layout_locked(
                program::detail::sqlite_v3::route_lineage_stream(
                    db, v3_source, owner_scope, *v2_lid, nullptr, std::nullopt, v3_sql),
                "lineage", *v2_lid);
        }

        if (const auto owner_ord = v3_source.find_owner(owner_scope)) {
            if (const auto run_ord = v3_source.find_run(*owner_ord, run_id)) {
                if (const auto lin_ord = v3_source.run_lineage(*run_ord)) {
                    if (const auto v3_lid = program::detail::sqlite_v3::lookup_lineage_id_by_ordinal(
                            db, *lin_ord, v3_sql)) {
                        if (*v3_lid != default_lid && (!v2_lid || *v3_lid != *v2_lid)) {
                            guard_v2_stream_layout_locked(
                                program::detail::sqlite_v3::route_lineage_stream(
                                    db, v3_source, owner_scope, *v3_lid, nullptr, std::nullopt,
                                    v3_sql),
                                "lineage", *v3_lid);
                        }
                    }
                }
            }
        }
    }

    void guard_v2_publication_streams_locked(
        std::string_view                                     owner_scope,
        std::string_view                                     run_id,
        std::string_view                                     logical_run_id,
        const program::detail::transition::PublicationLockPlan& lock_plan) const {
        const program::detail::sqlite_v3::SqliteLayoutSource v3_source(db, 1, v3_sql);
        for (const auto& lid : lock_plan.lineage_ids) {
            guard_v2_stream_layout_locked(
                program::detail::sqlite_v3::route_lineage_stream(
                    db, v3_source, owner_scope, lid, nullptr, std::nullopt, v3_sql),
                "lineage", lid);
        }
        guard_v2_run_associated_lineages_locked(v3_source, owner_scope, run_id);
        if (!logical_run_id.empty() && logical_run_id != run_id) {
            guard_v2_run_associated_lineages_locked(v3_source, owner_scope, logical_run_id);
        }
        for (const auto& rid : lock_plan.run_ids) {
            guard_v2_stream_layout_locked(
                program::detail::sqlite_v3::route_run_stream(
                    db, v3_source, owner_scope, rid, nullptr, std::nullopt, v3_sql),
                "run", rid);
        }
        for (const auto& pid : lock_plan.relation_parent_ids) {
            guard_v2_stream_layout_locked(
                program::detail::sqlite_v3::route_relation_stream(
                    db, v3_source, owner_scope, pid, nullptr, std::nullopt, v3_sql),
                "relation", pid);
        }
        for (const auto& [pid, cid] : lock_plan.relation_rows) {
            guard_v2_stream_layout_locked(
                program::detail::sqlite_v3::route_relation_stream(
                    db, v3_source, owner_scope, pid, nullptr, std::nullopt, v3_sql),
                "relation", pid);
            if (!cid.empty()) {
                guard_v2_stream_layout_locked(
                    program::detail::sqlite_v3::route_run_stream(
                        db, v3_source, owner_scope, cid, nullptr, std::nullopt, v3_sql),
                    "run", cid);
                guard_v2_run_associated_lineages_locked(v3_source, owner_scope, cid);
            }
        }
        guard_v2_stream_layout_locked(
            program::detail::sqlite_v3::route_relation_stream(
                db, v3_source, owner_scope, run_id, nullptr, std::nullopt, v3_sql),
            "relation", run_id);
    }

    void guard_v2_takeover_streams_locked(std::string_view owner_scope,
                                          std::string_view run_id) const {
        const program::detail::sqlite_v3::SqliteLayoutSource v3_source(db, 1, v3_sql);
        guard_v2_stream_layout_locked(
            program::detail::sqlite_v3::route_run_stream(
                db, v3_source, owner_scope, run_id, nullptr, std::nullopt, v3_sql),
            "run", run_id);
        guard_v2_run_associated_lineages_locked(v3_source, owner_scope, run_id);
    }

    void guard_v2_relation_streams_locked(std::string_view owner_scope,
                                          std::string_view parent_run_id,
                                          std::string_view child_run_id) const {
        const program::detail::sqlite_v3::SqliteLayoutSource v3_source(db, 1, v3_sql);
        guard_v2_run_associated_lineages_locked(v3_source, owner_scope, parent_run_id);
        guard_v2_stream_layout_locked(
            program::detail::sqlite_v3::route_run_stream(
                db, v3_source, owner_scope, parent_run_id, nullptr, std::nullopt, v3_sql),
            "run", parent_run_id);
        guard_v2_stream_layout_locked(
            program::detail::sqlite_v3::route_relation_stream(
                db, v3_source, owner_scope, parent_run_id, nullptr, std::nullopt, v3_sql),
            "relation", parent_run_id);
        if (!child_run_id.empty()) {
            guard_v2_stream_layout_locked(
                program::detail::sqlite_v3::route_run_stream(
                    db, v3_source, owner_scope, child_run_id, nullptr, std::nullopt, v3_sql),
                "run", child_run_id);
            guard_v2_run_associated_lineages_locked(v3_source, owner_scope, child_run_id);
        }
    }

    // Every operation of the store and of the Program transition store bound to it passes here on its way to the
    // connection: the copy that a child made by fork inherited refuses it before the lock is taken.
    [[nodiscard]] std::lock_guard<std::mutex> enter() {
        opened.check("SqliteHarnessRecordStore");
        return std::lock_guard<std::mutex>(mutex);
    }

    // First, so that it is recorded before the connection is opened.
    neograph::detail::OpenedInProcess opened;
    sqlite3*                   db = nullptr;
    std::string                program_coordination_key;
    std::mutex                 mutex;
    SqliteHarnessJournalConfig journal_config;
    std::int64_t               write_format = SqliteHarnessRecordStore::default_write_format();
    std::shared_ptr<const program::detail::sqlite_v3::SqliteV3Statements> v3_sql =
        harness_v3_statements();
    std::unique_ptr<program::detail::sqlite_v3::SqliteV3Codec> v3_codec;
    mutable bool                                               store_header_is_v3 = false;
    mutable std::optional<std::uint64_t>                       store_header_checked_dv;

    class V2ReadBackend final : public program::detail::sqlite_v3::SqliteV2ReadBackend {
    public:
        explicit V2ReadBackend(const Impl& impl) noexcept : impl_(impl) {}

        std::optional<program::ProgramRunPublicationHead> run_publication_head(
            std::string_view owner, std::string_view run_id) const override {
            return impl_.run_publication_head_v2_locked(owner, run_id);
        }
        std::optional<program::ProgramCommandPublicationHead> command_publication_head(
            std::string_view owner, std::string_view run_id) const override {
            return impl_.command_publication_head_v2_locked(owner, run_id);
        }
        std::optional<program::ProgramRunRecord> run(
            std::string_view owner, std::string_view run_id) const override {
            return impl_.run_v2_locked(owner, run_id);
        }
        std::optional<program::ProgramJournalRecord> latest(
            std::string_view owner, std::string_view run_id) const override {
            return impl_.latest_v2_locked(owner, run_id);
        }
        std::vector<program::ProgramEvent> events(
            std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const override {
            return impl_.events_v2_locked(owner, run_id, after_sequence);
        }
        std::vector<program::ProgramEffectOutboxEntry> effects(
            std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const override {
            return impl_.effects_v2_locked(owner, run_id, after_sequence);
        }
        std::vector<program::ProgramJavaScriptCommandJournalEntry> javascript_commands(
            std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const override {
            return impl_.javascript_commands_v2_locked(owner, run_id, after_sequence);
        }
        std::vector<program::ProgramContextPublication> context_publications(
            std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const override {
            return impl_.context_publications_v2_locked(owner, run_id, after_sequence);
        }
        std::vector<program::ProgramChildSynthesisRecord> child_syntheses(
            std::string_view owner, std::string_view run_id) const override {
            return impl_.child_syntheses_v2_locked(owner, run_id);
        }
        std::vector<HookOutboxEntry> hook_outbox_entries(
            std::string_view owner, std::string_view run_id) const override {
            return impl_.hook_outbox_entries_v2_locked(owner, run_id);
        }
        void verify_stored_history(std::string_view owner, std::string_view run_id) const override {
            impl_.verify_stored_history_v2_locked(owner, run_id);
        }
        std::optional<program::MigrationPlan> migration_plan(
            std::string_view owner, std::string_view run_id) const override {
            return impl_.migration_plan_v2_locked(owner, run_id);
        }
        std::optional<program::ProgramRunLineage> lineage(
            std::string_view owner, std::string_view lineage_id) const override {
            return impl_.lineage_v2_locked(owner, lineage_id);
        }
        std::optional<std::string> run_lineage_id(
            std::string_view owner, std::string_view run_id) const override {
            return impl_.run_lineage_id_v2_locked(owner, run_id);
        }
        std::optional<program::ProgramRunLineage> run_lineage(
            std::string_view owner, std::string_view run_id) const override {
            return impl_.run_lineage_v2_locked(owner, run_id);
        }
        std::optional<program::ProgramRunLineage> lineage_head(
            std::string_view owner, std::string_view lineage_id, std::string_view head_id) const override {
            return impl_.lineage_head_v2_locked(owner, lineage_id, head_id);
        }
        std::optional<program::ProgramRunGeneration> generation(
            std::string_view owner, std::string_view lineage_id, std::uint64_t gen) const override {
            return impl_.generation_v2_locked(owner, lineage_id, gen);
        }
        std::optional<program::ProgramTransitionPublication> generation_initial_publication(
            std::string_view owner, std::string_view lineage_id, std::uint64_t gen) const override {
            return impl_.generation_initial_publication_v2_locked(owner, lineage_id, gen);
        }
        std::optional<program::GraphMigrationCapsule> graph_migration_capsule(
            std::string_view owner,
            std::string_view run_id,
            std::string_view source_lineage_head_id) const override {
            return impl_.graph_migration_capsule_v2_locked(owner, run_id, source_lineage_head_id);
        }
        std::optional<program::ProgramExecutionLease> execution_lease(
            std::string_view owner, std::string_view run_id) const override {
            return impl_.execution_lease_v2_locked(owner, run_id);
        }
        std::optional<program::ProgramChildRelationHead> child_relation_head(
            std::string_view owner, std::string_view parent_run_id) const override {
            return impl_.child_relation_head_v2_locked(owner, parent_run_id);
        }
        std::optional<program::ProgramChildRelation> child_relation(
            std::string_view owner,
            std::string_view parent_run_id,
            std::string_view child_run_id) const override {
            return impl_.child_relation_v2_locked(owner, parent_run_id, child_run_id);
        }
        std::vector<program::ProgramChildRelation> child_relations(
            std::string_view owner, std::string_view parent_run_id, bool open_only) const override {
            return impl_.child_relations_v2_locked(owner, parent_run_id, open_only);
        }

    private:
        const Impl& impl_;
    };

    template <typename Fn>
    decltype(auto) with_mixed_reader(Fn&& fn, bool fire_read_callback = true) const {
        V2ReadBackend                                v2(*this);
        program::detail::sqlite_v3::SqliteLayoutSource v3_layout(db, 1, v3_sql);
#ifdef NEOGRAPH_TESTING
        if (fire_read_callback && program_run_read_callback) {
            v3_layout.set_ref_read_observer(
                [this](const program::detail::sqlite_v3::SqliteLayoutSource::RefReadObservation& obs) {
                    if (obs.kind == program::detail::sqlite_v3::SqliteLayoutSource::RefReadKind::Run &&
                        obs.sequence.has_value()) {
                        if (auto callback = std::exchange(program_run_read_callback, {})) {
                            callback();
                        }
                    }
                });
        }
#else
        (void)fire_read_callback;
#endif
        const bool prefer_v3 = refresh_store_header_is_v3_locked();
        const program::detail::sqlite_v3::SqliteMixedReader reader(
            db, v2, *v3_codec, v3_layout,
            /*run_record_cache=*/nullptr,
            /*keep_cold_reads=*/true,
            /*reload_profiles_on_v3=*/true,
            /*prefer_v3_routing=*/prefer_v3,
            /*route_cache=*/nullptr,
            /*empty_v2_cache=*/nullptr,
            v3_sql);
        return std::forward<Fn>(fn)(reader);
    }

    std::optional<HarnessProgramRunRecord> resolve_program_run_locked(
        std::string_view owner_scope,
        std::string_view run_id,
        bool             fire_read_callback = true) const {
        if (owner_scope.empty() || run_id.empty()) return std::nullopt;
        struct ReadTxGuard {
            sqlite3* db;
            bool     active = false;
            explicit ReadTxGuard(sqlite3* handle) : db(handle) {
                if (sqlite3_get_autocommit(db) != 0) {
                    char* err = nullptr;
                    if (sqlite3_exec(db, "BEGIN DEFERRED;", nullptr, nullptr, &err) != SQLITE_OK) {
                        const std::string msg = err ? err : sqlite3_errmsg(db);
                        sqlite3_free(err);
                        throw std::runtime_error(
                            "SqliteHarnessRecordStore: begin deferred failed: " + msg);
                    }
                    active = true;
                }
            }
            ~ReadTxGuard() noexcept {
                if (active && sqlite3_get_autocommit(db) == 0) {
                    (void)sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
                }
            }
            ReadTxGuard(const ReadTxGuard&)            = delete;
            ReadTxGuard& operator=(const ReadTxGuard&) = delete;
            void commit() {
                if (!active) return;
                if (sqlite3_get_autocommit(db) == 0) {
                    char* err = nullptr;
                    if (sqlite3_exec(db, "COMMIT;", nullptr, nullptr, &err) != SQLITE_OK) {
                        const std::string msg = err ? err : sqlite3_errmsg(db);
                        sqlite3_free(err);
                        throw std::runtime_error(
                            "SqliteHarnessRecordStore: commit deferred failed: " + msg);
                    }
                }
                active = false;
            }
        } read_tx(db);

        const program::detail::sqlite_v3::SqliteLayoutSource v3_layout(db, 1, v3_sql);
        const auto layout = program::detail::sqlite_v3::route_run_stream(
            db, v3_layout, owner_scope, run_id, nullptr, std::nullopt, v3_sql);
        if (layout == program::detail::sqlite_v3::SqliteStreamLayout::Absent) {
            read_tx.commit();
            return std::nullopt;
        }
        if (layout == program::detail::sqlite_v3::SqliteStreamLayout::V2) {
            auto result = resolve_program_run_v2_locked(owner_scope, run_id);
            read_tx.commit();
            return result;
        }
        const auto v3_run = with_mixed_reader(
            [&](const auto& reader) { return reader.run(owner_scope, run_id); }, fire_read_callback);
        if (!v3_run) {
            throw std::invalid_argument("Stored v3 Program run is missing");
        }
        Statement query(
            db,
            "SELECT record_json, artifact_id, owner_scope, bundle_id, program_version_id "
            "FROM neograph_harness_runs WHERE owner_scope=? AND run_id=?");
        query.bind_text(1, std::string(owner_scope));
        query.bind_text(2, program_storage_run_id(owner_scope, run_id));
        const auto result = query.step();
        if (result == SQLITE_DONE) {
            read_tx.commit();
            return std::nullopt;
        }
        if (result != SQLITE_ROW) throw_sqlite_error(db, "Program run alias read failed");
        const auto artifact_id = query.text(1);
        const auto stored_art  = load_artifact_locked(artifact_id);
        if (!stored_art) throw std::invalid_argument("Stored Program run artifact is missing");
        const auto stored = parse_own_json(query.text(0));
        if (!stored.is_object() || !stored.contains("projection") ||
            !stored.at("projection").is_object()) {
            throw std::invalid_argument("Stored v3 Program run alias projection is corrupt");
        }
        if ((stored.contains("artifact_id") &&
             (!stored.at("artifact_id").is_string() ||
              stored.at("artifact_id").get<std::string>() != artifact_id)) ||
            (stored.contains("owner_scope") &&
             (!stored.at("owner_scope").is_string() ||
              stored.at("owner_scope").get<std::string>() != query.text(2))) ||
            (stored.contains("run_id") &&
             (!stored.at("run_id").is_string() ||
              stored.at("run_id").get<std::string>() != run_id))) {
            throw std::invalid_argument("Stored v3 Program run alias JSON is corrupt");
        }
        if (v3_run->run_id() != run_id || v3_run->owner_scope() != owner_scope ||
            stored_art->artifact_id() != artifact_id ||
            stored_art->owner_scope() != query.text(2) ||
            v3_run->bundle_id() != query.text(3) ||
            v3_run->program_version_id() != query.text(4) ||
            v3_run->bundle_id() != stored_art->bundle().id() ||
            v3_run->program_version_id() != stored_art->version().id()) {
            throw std::invalid_argument("Stored Program run alias does not match SQLite binding");
        }
        auto wrapper =
            HarnessProgramRunRecord::create(*stored_art, *v3_run, stored.at("projection"));
        wrapper.validate_artifact(*stored_art);
        read_tx.commit();
        return wrapper;
    }

    static constexpr std::string_view sqlite_transaction_reference =
        "https://www.sqlite.org/lang_transaction.html (fetched 2026-07-31)";
    std::optional<SqliteHarnessProgramFaultPoint> program_fault;
    std::optional<SqliteHarnessProgramFaultPoint> program_crash;
#ifdef NEOGRAPH_TESTING
    mutable std::function<void()> program_run_read_callback;
#endif
};

class CodecProfileRollbackGuard final {
public:
    explicit CodecProfileRollbackGuard(program::detail::sqlite_v3::SqliteV3Codec& codec)
        : codec_(codec), saved_codec_(codec.snapshot_profile_state()) {}
    ~CodecProfileRollbackGuard() noexcept {
        if (armed_) {
            codec_.restore_profile_state(std::move(saved_codec_));
        }
    }
    void committed() noexcept { armed_ = false; }
    void rolled_back() noexcept { armed_ = false; }

    CodecProfileRollbackGuard(const CodecProfileRollbackGuard&)            = delete;
    CodecProfileRollbackGuard& operator=(const CodecProfileRollbackGuard&) = delete;

private:
    program::detail::sqlite_v3::SqliteV3Codec&                      codec_;
    program::detail::sqlite_v3::SqliteV3Codec::ProfileStateSnapshot saved_codec_;
    bool                                                            armed_ = true;
};

class SqliteHarnessProgramTransitionStore final : public program::SyncProgramTransitionStore {
public:
    SqliteHarnessProgramTransitionStore(std::shared_ptr<SqliteHarnessRecordStore::Impl> impl,
                                        HarnessProgramArtifactRecord                    artifact)
        : impl_(std::move(impl)), artifact_(std::move(artifact)) {}

    std::string process_coordination_key() const override {
        if (!impl_->program_coordination_key.empty()) return impl_->program_coordination_key;
        return "neograph-harness-sqlite-memory:" +
               std::to_string(reinterpret_cast<std::uintptr_t>(impl_.get()));
    }

    std::optional<program::ProgramRunRecord> load_sync(std::string_view owner_scope,
                                                       std::string_view run_id) const override {
        if (owner_scope.empty() || run_id.empty()) return std::nullopt;
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.run(owner_scope, run_id);
        });
    }

    std::optional<program::ProgramJournalRecord> latest_sync(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (owner_scope.empty() || run_id.empty()) return std::nullopt;
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.latest(owner_scope, run_id);
        });
    }

    std::optional<program::ProgramRunPublicationHead> load_run_publication_head_sync(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (owner_scope.empty() || run_id.empty()) return std::nullopt;
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.run_publication_head(owner_scope, run_id);
        });
    }

    std::optional<program::ProgramCommandPublicationHead> load_command_publication_head_sync(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (owner_scope.empty() || run_id.empty()) return std::nullopt;
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.command_publication_head(owner_scope, run_id);
        });
    }

    std::vector<program::ProgramEvent> load_events_sync(
        std::string_view owner_scope,
        std::string_view run_id,
        std::uint64_t    after_sequence) const override {
        if (owner_scope.empty() || run_id.empty()) return {};
        if (after_sequence > static_cast<std::uint64_t>(INT64_MAX)) {
            throw std::invalid_argument("Program event sequence is out of SQLite range");
        }
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.events(owner_scope, run_id, after_sequence);
        });
    }

    std::vector<program::ProgramEffectOutboxEntry> load_effects_sync(
        std::string_view owner_scope,
        std::string_view run_id,
        std::uint64_t    after_sequence) const override {
        if (owner_scope.empty() || run_id.empty()) return {};
        if (after_sequence > static_cast<std::uint64_t>(INT64_MAX)) {
            throw std::invalid_argument("Program effect sequence is out of SQLite range");
        }
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.effects(owner_scope, run_id, after_sequence);
        });
    }

    std::vector<program::ProgramJavaScriptCommandJournalEntry> load_javascript_commands_sync(
        std::string_view owner_scope,
        std::string_view run_id,
        std::uint64_t    after_sequence) const override {
        if (owner_scope.empty() || run_id.empty()) return {};
        if (after_sequence > static_cast<std::uint64_t>(INT64_MAX)) {
            throw std::invalid_argument(
                "Program JavaScript command sequence is out of SQLite range");
        }
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.javascript_commands(owner_scope, run_id, after_sequence);
        });
    }

    std::vector<program::ProgramContextPublication> load_context_publications_sync(
        std::string_view owner_scope,
        std::string_view run_id,
        std::uint64_t    after_sequence) const override {
        if (owner_scope.empty() || run_id.empty()) return {};
        if (after_sequence > static_cast<std::uint64_t>(INT64_MAX)) {
            throw std::invalid_argument("Program context sequence is out of SQLite range");
        }
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.context_publications(owner_scope, run_id, after_sequence);
        });
    }

    std::vector<program::ProgramChildSynthesisRecord> load_child_syntheses_sync(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (owner_scope.empty() || run_id.empty()) return {};
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.child_syntheses(owner_scope, run_id);
        });
    }

    std::vector<HookOutboxEntry> load_hook_outbox_entries_sync(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (owner_scope.empty() || run_id.empty()) return {};
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.hook_outbox_entries(owner_scope, run_id);
        });
    }

    void verify_stored_history_sync(std::string_view owner_scope,
                                    std::string_view run_id) const override {
        if (owner_scope.empty() || run_id.empty()) return;
        const auto lock = impl_->enter();
        impl_->with_mixed_reader([&](const auto& reader) {
            reader.verify_stored_history(owner_scope, run_id);
        });
    }

    std::optional<program::MigrationPlan> load_migration_plan_sync(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (owner_scope.empty() || run_id.empty()) return std::nullopt;
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.migration_plan(owner_scope, run_id);
        });
    }

    std::optional<program::ProgramRunLineage> load_lineage_sync(
        std::string_view owner_scope, std::string_view lineage_id) const override {
        if (owner_scope.empty() || lineage_id.empty()) return std::nullopt;
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.lineage(owner_scope, lineage_id);
        });
    }

    std::optional<program::ProgramRunLineage> load_run_lineage_sync(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (owner_scope.empty() || run_id.empty()) return std::nullopt;
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.run_lineage(owner_scope, run_id);
        });
    }

    std::optional<program::ProgramRunLineage> load_lineage_head_sync(
        std::string_view owner_scope,
        std::string_view lineage_id,
        std::string_view head_id) const override {
        if (owner_scope.empty() || lineage_id.empty() || head_id.empty()) return std::nullopt;
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.lineage_head(owner_scope, lineage_id, head_id);
        });
    }

    std::optional<program::ProgramRunGeneration> load_generation_sync(
        std::string_view owner_scope,
        std::string_view lineage_id,
        std::uint64_t    generation) const override {
        if (owner_scope.empty() || lineage_id.empty() || generation == 0) return std::nullopt;
        if (generation > static_cast<std::uint64_t>(INT64_MAX)) {
            throw std::invalid_argument("Program generation is out of SQLite range");
        }
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.generation(owner_scope, lineage_id, generation);
        });
    }

    std::optional<program::ProgramTransitionPublication> load_generation_initial_publication_sync(
        std::string_view owner_scope,
        std::string_view lineage_id,
        std::uint64_t    generation) const override {
        if (owner_scope.empty() || lineage_id.empty() || generation == 0) return std::nullopt;
        if (generation > static_cast<std::uint64_t>(INT64_MAX)) {
            throw std::invalid_argument("Program generation is out of SQLite range");
        }
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.generation_initial_publication(owner_scope, lineage_id, generation);
        });
    }

    std::optional<program::GraphMigrationCapsule> load_graph_migration_capsule_sync(
        std::string_view owner_scope,
        std::string_view source_run_id,
        std::string_view source_lineage_head_id) const override {
        if (owner_scope.empty() || source_run_id.empty() || source_lineage_head_id.empty()) {
            return std::nullopt;
        }
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.graph_migration_capsule(
                owner_scope, source_run_id, source_lineage_head_id);
        });
    }

    std::optional<program::ProgramExecutionLease> load_execution_lease_sync(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (owner_scope.empty() || run_id.empty()) return std::nullopt;
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.execution_lease(owner_scope, run_id);
        });
    }

    std::optional<program::ProgramChildRelationHead> load_child_relation_head_sync(
        std::string_view owner_scope, std::string_view parent_run_id) const override {
        if (owner_scope.empty() || parent_run_id.empty()) return std::nullopt;
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.child_relation_head(owner_scope, parent_run_id);
        });
    }

    std::optional<program::ProgramChildRelation> load_child_relation_sync(
        std::string_view owner_scope,
        std::string_view parent_run_id,
        std::string_view child_run_id) const override {
        if (owner_scope.empty() || parent_run_id.empty() || child_run_id.empty()) {
            return std::nullopt;
        }
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.child_relation(owner_scope, parent_run_id, child_run_id);
        });
    }

    std::vector<program::ProgramChildRelation> load_child_relations_sync(
        std::string_view owner_scope, std::string_view parent_run_id, bool open_only) const override {
        if (owner_scope.empty() || parent_run_id.empty()) return {};
        const auto lock = impl_->enter();
        return impl_->with_mixed_reader([&](const auto& reader) {
            return reader.child_relations(owner_scope, parent_run_id, open_only);
        });
    }

    program::ProgramChildRelationOutcome insert_child_relation_sync(
        std::string_view owner_scope, std::string_view parent_run_id,
        std::uint64_t expected_parent_fence, program::ProgramChildRecord child) override {
        const auto terminal_generation = child.terminal_generation;
        return run_relation_write(
            owner_scope, parent_run_id, child.child_run_id, terminal_generation,
            [&](program::detail::transition::TransitionReads& reads) {
                return program::detail::transition::plan_relation_insert(
                    reads, owner_scope, parent_run_id, expected_parent_fence, child, false);
            });
    }

    program::ProgramChildRelationOutcome update_child_relation_sync(
        std::string_view owner_scope, std::string_view parent_run_id,
        std::uint64_t expected_parent_fence, std::optional<std::uint64_t> expected_row_version,
        program::ProgramChildRecord next) override {
        const auto terminal_generation = next.terminal_generation;
        return run_relation_write(
            owner_scope, parent_run_id, next.child_run_id, terminal_generation,
            [&](program::detail::transition::TransitionReads& reads) {
                return program::detail::transition::plan_relation_update(
                    reads, owner_scope, parent_run_id, expected_parent_fence, expected_row_version,
                    next, nullptr);
            });
    }

    program::ProgramTransitionPublishResult compare_publish_sync(
        std::string_view                      owner_scope,
        std::string_view                      expected_journal_head,
        std::uint64_t                         expected_fence,
        program::ProgramTransitionPublication publication) override {
        return compare_publish_impl(owner_scope, expected_journal_head, expected_fence,
                                    std::move(publication), nullptr, nullptr, nullptr, nullptr);
    }

    program::ProgramTransitionPublishResult compare_publish_execution_sync(
        std::string_view owner_scope,
        std::string_view expected_journal_head,
        std::uint64_t expected_fence,
        program::ProgramTransitionPublication publication,
        std::optional<program::ProgramExecutionLease> expected_lease,
        std::optional<program::ProgramExecutionLease> next_lease) override {
        return compare_publish_impl(
            owner_scope, expected_journal_head, expected_fence, std::move(publication), nullptr,
            nullptr,
            expected_lease ? &*expected_lease : nullptr,
            next_lease ? &*next_lease : nullptr);
    }

    program::ProgramTransitionPublishResult compare_publish_graph_safe_point_sync(
        std::string_view owner_scope,
        std::string_view expected_journal_head,
        std::uint64_t expected_fence,
        program::ProgramTransitionPublication publication,
        const program::ProgramGraphSafePointEvidence& evidence,
        const program::GraphMigrationCapsule& capsule,
        const program::ProgramExecutionLease& execution_lease) override {
        return compare_publish_impl(owner_scope, expected_journal_head, expected_fence,
                                    std::move(publication), &evidence, &capsule,
                                    &execution_lease, nullptr);
    }

    program::ProgramTransitionPublishResult compare_publish_takeover_sync(
        std::string_view owner_scope,
        std::string_view run_id,
        std::string_view expected_journal_head,
        std::uint64_t expected_fence) override {
        return compare_publish_takeover_impl(owner_scope, run_id, expected_journal_head,
                                             expected_fence, nullptr);
    }

    program::ProgramTransitionPublishResult compare_publish_takeover_execution_sync(
        std::string_view owner_scope,
        std::string_view run_id,
        std::string_view expected_journal_head,
        std::uint64_t expected_fence,
        program::ProgramExecutionLease expected_lease) override {
        return compare_publish_takeover_impl(owner_scope, run_id, expected_journal_head,
                                             expected_fence, &expected_lease);
    }

    program::ProgramTransitionPublishResult compare_publish_takeover_impl(
        std::string_view                       owner_scope,
        std::string_view                       run_id,
        std::string_view                       expected_journal_head,
        std::uint64_t                          expected_fence,
        const program::ProgramExecutionLease*  expected_lease) {
        if (!program::detail::transition::valid_takeover_request(
                owner_scope, run_id, expected_journal_head, expected_fence)) {
            return program::ProgramTransitionPublishResult::Conflict;
        }
        const auto lock = impl_->enter();
        if (impl_->write_format == program::detail::sqlite_v3::schema::kV3WriteFormat) {
            if (expected_fence >= static_cast<std::uint64_t>(INT64_MAX)) {
                return program::ProgramTransitionPublishResult::Conflict;
            }
            CodecProfileRollbackGuard                       state_guard(*impl_->v3_codec);
            program::detail::sqlite_v3::SqlTransactionGuard tx(impl_->db, true);
            maybe_fail(SqliteHarnessProgramFaultPoint::AfterBegin);
            const auto persisted_artifact = load_artifact_locked(artifact_.artifact_id());
            if (!persisted_artifact ||
                persisted_artifact->serialize().dump() != artifact_.serialize().dump()) {
                tx.rollback();
                state_guard.rolled_back();
                return program::ProgramTransitionPublishResult::Conflict;
            }
            struct TakeoverEval {
                enum class Kind { Proceed, Stale, Conflict } kind = Kind::Conflict;
                std::optional<program::detail::transition::TakeoverPublication> takeover;
                bool                                                            seed_run_from_v2     = false;
                bool                                                            seed_lineage_from_v2 = false;
                std::optional<program::ProgramResult>                           v2_head_terminal_result;
            };
            std::unique_ptr<program::detail::sqlite_v3::SqliteLayoutSource>         base_source;
            std::unique_ptr<program::detail::sqlite_v3::SeededSqliteV3LayoutSource> write_source;
            const auto evaluate_takeover = [&]() -> TakeoverEval {
                write_source.reset();
                base_source = std::make_unique<program::detail::sqlite_v3::SqliteLayoutSource>(
                    impl_->db, 1, impl_->v3_sql);
                write_source =
                    std::make_unique<program::detail::sqlite_v3::SeededSqliteV3LayoutSource>(
                        impl_->db, *base_source, owner_scope, 1, /*cache_segments=*/true,
                        /*empty_v2_cache=*/nullptr);
                impl_->v3_codec->reload_profiles();
                const auto run_layout = program::detail::sqlite_v3::route_run_stream(
                    impl_->db, *write_source, owner_scope, run_id, nullptr, std::nullopt,
                    impl_->v3_sql);
                const SqliteHarnessRecordStore::Impl::V2ReadBackend v2(*impl_);
                const program::detail::sqlite_v3::SqliteMixedReader reader(
                    impl_->db, v2, *impl_->v3_codec, *write_source, nullptr, false, false, false,
                    write_source.get(), nullptr, impl_->v3_sql);
                std::optional<program::ProgramRunRecord>     current_run;
                std::optional<program::ProgramJournalRecord> current_journal;
                bool                                         seed_run_from_v2 = false;
                std::optional<program::ProgramResult>        v2_head_terminal_result;
                if (run_layout == program::detail::sqlite_v3::SqliteStreamLayout::V2) {
                    const auto seeded = load_v2_current_run_for_seeding_locked(
                        owner_scope, run_id, expected_fence);
                    if (seeded.kind == V2SeedLoadResult::Kind::Stale) {
                        return TakeoverEval{TakeoverEval::Kind::Stale};
                    }
                    if (seeded.kind != V2SeedLoadResult::Kind::Found) {
                        return TakeoverEval{TakeoverEval::Kind::Conflict};
                    }
                    if (!program::detail::transition::takeover_lease_binds(
                            owner_scope, seeded.current->run_record,
                            seeded.current->lease ? &*seeded.current->lease : nullptr,
                            expected_lease)) {
                        return TakeoverEval{TakeoverEval::Kind::Conflict};
                    }
                    seed_run_from_v2        = true;
                    v2_head_terminal_result = seeded.v2_head_terminal_result;
                    current_run             = seeded.current->run_record;
                    current_journal         = seeded.current->journal_record;
                } else if (run_layout == program::detail::sqlite_v3::SqliteStreamLayout::V3 ||
                           run_layout == program::detail::sqlite_v3::SqliteStreamLayout::V3Seeded) {
                    if (reader.writer_is_stale(owner_scope, run_id, expected_fence)) {
                        return TakeoverEval{TakeoverEval::Kind::Stale};
                    }
                    const auto current = reader.v3_current_run(owner_scope, run_id, {}, false);
                    if (!current ||
                        !verify_v3_run_alias_locked(owner_scope, run_id, current->run_record) ||
                        !program::detail::transition::takeover_lease_binds(
                            owner_scope, current->run_record,
                            current->lease ? &*current->lease : nullptr, expected_lease)) {
                        return TakeoverEval{TakeoverEval::Kind::Conflict};
                    }
                    current_run     = current->run_record;
                    current_journal = current->journal_record;
                } else {
                    return TakeoverEval{TakeoverEval::Kind::Conflict};
                }

                std::optional<program::ProgramRunLineage> current_lineage;
                const auto owner_ord = write_source->find_owner(owner_scope);
                const auto run_ord =
                    owner_ord ? write_source->find_run(*owner_ord, run_id) : std::nullopt;
                std::optional<std::string> lin_id;
                if (const auto lin_ord =
                        run_ord ? write_source->run_lineage(*run_ord) : std::nullopt) {
                    lin_id = write_source->cached_lineage_id(*lin_ord);
                    if (!lin_id) {
                        lin_id = program::detail::sqlite_v3::lookup_lineage_id_by_ordinal(
                            impl_->db, *lin_ord, impl_->v3_sql);
                    }
                    if (!lin_id) {
                        return TakeoverEval{TakeoverEval::Kind::Conflict};
                    }
                } else if (run_layout == program::detail::sqlite_v3::SqliteStreamLayout::V2 ||
                           run_layout ==
                               program::detail::sqlite_v3::SqliteStreamLayout::V3Seeded) {
                    lin_id = v2.run_lineage_id(owner_scope, run_id);
                }
                bool seed_lineage_from_v2 = false;
                if (lin_id) {
                    const auto lin_layout = program::detail::sqlite_v3::route_lineage_stream(
                        impl_->db, *write_source, owner_scope, *lin_id, nullptr, std::nullopt,
                        impl_->v3_sql);
                    seed_lineage_from_v2 =
                        (lin_layout == program::detail::sqlite_v3::SqliteStreamLayout::V2);
                    current_lineage = reader.lineage(owner_scope, *lin_id);
                    if (!current_lineage) {
                        return TakeoverEval{TakeoverEval::Kind::Conflict};
                    }
                }
                if (current_journal->sequence >= static_cast<std::uint64_t>(INT64_MAX) ||
                    current_run->continuation().fence >= static_cast<std::uint64_t>(INT64_MAX)) {
                    return TakeoverEval{TakeoverEval::Kind::Conflict};
                }
                auto takeover = program::detail::transition::prepare_takeover(
                    owner_scope, run_id, expected_journal_head, expected_fence, *current_run,
                    *current_journal, current_lineage);
                if (!takeover) {
                    return TakeoverEval{TakeoverEval::Kind::Conflict};
                }
                return TakeoverEval{TakeoverEval::Kind::Proceed, std::move(takeover),
                                    seed_run_from_v2, seed_lineage_from_v2,
                                    std::move(v2_head_terminal_result)};
            };

            const auto eval = evaluate_takeover();
            if (eval.kind == TakeoverEval::Kind::Stale) {
                tx.rollback();
                state_guard.rolled_back();
                return program::ProgramTransitionPublishResult::Stale;
            }
            if (eval.kind == TakeoverEval::Kind::Conflict) {
                tx.rollback();
                state_guard.rolled_back();
                return program::ProgramTransitionPublishResult::Conflict;
            }
            program::detail::sqlite_v3::SqliteStage stage(impl_->db, *write_source, 1,
                                                          impl_->v3_sql);
            auto write_plan = program::detail::memory_v3::with_v3_read_scope(
                *write_source, [&](program::detail::memory_v3::V3ScopedLayout scoped_layout) {
                    return program::detail::memory_v3::plan_v3_takeover(
                        stage, scoped_layout, impl_->v3_codec->write_env(),
                        program::detail::memory_v3::TakeoverWrite{
                            owner_scope, expected_journal_head, expected_fence, *eval.takeover,
                            expected_lease, eval.seed_run_from_v2, eval.seed_lineage_from_v2,
                            eval.v2_head_terminal_result});
                });
            const auto commit_result = commit_harness_v3_stage_locked(
                tx, stage, write_plan, write_source.get());
            if (!commit_result.ok()) {
                if (commit_result.verdict.kind ==
                    program::detail::memory_v3::VerdictKind::TargetCollected) {
                    state_guard.rolled_back();
                    return program::ProgramTransitionPublishResult::Collected;
                }
                if (commit_result.verdict.kind ==
                    program::detail::memory_v3::VerdictKind::RetryableConflict) {
                    state_guard.rolled_back();
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                if (commit_result.verdict.kind !=
                    program::detail::memory_v3::VerdictKind::RefMismatch) {
                    throw program::detail::sqlite_v3::SqliteStageRefused(commit_result.verdict);
                }
                program::detail::sqlite_v3::SqlTransactionGuard recheck_tx(impl_->db, true);
                const auto recheck = evaluate_takeover();
                recheck_tx.rollback();
                if (recheck.kind == TakeoverEval::Kind::Stale) {
                    state_guard.rolled_back();
                    return program::ProgramTransitionPublishResult::Stale;
                }
                if (recheck.kind == TakeoverEval::Kind::Conflict) {
                    state_guard.rolled_back();
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                throw program::detail::sqlite_v3::SqliteStageRefused(commit_result.verdict);
            }
            upsert_v3_run_alias_locked(owner_scope, run_id, eval.takeover->run_record, false);
            maybe_fail(SqliteHarnessProgramFaultPoint::BeforeCommit);
            tx.commit();
            impl_->store_header_is_v3 = true;
            state_guard.committed();
            stage.complete_commit();
            return program::ProgramTransitionPublishResult::Published;
        }
        impl_->exec("BEGIN IMMEDIATE;");
        try {
            maybe_fail(SqliteHarnessProgramFaultPoint::AfterBegin);
            const auto persisted_artifact = load_artifact_locked(artifact_.artifact_id());
            if (!persisted_artifact ||
                persisted_artifact->serialize().dump() != artifact_.serialize().dump()) {
                impl_->exec("ROLLBACK;");
                return program::ProgramTransitionPublishResult::Conflict;
            }
            impl_->guard_v2_takeover_streams_locked(owner_scope, run_id);
            Statement current(
                impl_->db,
                "SELECT run_id, owner_scope, artifact_id, bundle_id, program_version_id, "
                "program_run_id, journal_head, record_json, program_publication_json "
                "FROM neograph_harness_runs WHERE run_id=? AND owner_scope=? AND journal_head=? "
                "AND program_run_id<>''");
            current.bind_text(1, program_storage_run_id(owner_scope, run_id));
            current.bind_text(2, std::string(owner_scope));
            current.bind_text(3, std::string(expected_journal_head));
            const auto step_rc = current.step();
            if (step_rc == SQLITE_DONE) {
                impl_->exec("ROLLBACK;");
                return program::ProgramTransitionPublishResult::Conflict;
            }
            if (step_rc != SQLITE_ROW) {
                throw_sqlite_error(impl_->db, "Program takeover CAS read failed");
            }
            const auto storage_run_id = current.text(0);
            if (current.text(1) != owner_scope ||
                current.text(2) != artifact_.artifact_id() ||
                current.text(3) != artifact_.bundle().id() ||
                current.text(4) != artifact_.version().id()) {
                impl_->exec("ROLLBACK;");
                return program::ProgramTransitionPublishResult::Conflict;
            }
            const auto stored_wrapper =
                HarnessProgramRunRecord::parse(parse_own_json(current.text(7)));
            stored_wrapper.validate_artifact(artifact_);
            validate_publication_locked(stored_wrapper, current.text(6), current.text(8));
            const auto& current_run = stored_wrapper.run_record();
            if (current_run.logical_run_id() != run_id) {
                const program::detail::sqlite_v3::SqliteLayoutSource v3_source(
                    impl_->db, 1, impl_->v3_sql);
                impl_->guard_v2_run_associated_lineages_locked(
                    v3_source, owner_scope, current_run.logical_run_id());
            }

            Statement previous_journal_stmt(
                impl_->db,
                "SELECT record_json FROM neograph_harness_program_journal "
                "WHERE run_id=? ORDER BY sequence DESC LIMIT 1");
            previous_journal_stmt.bind_text(1, storage_run_id);
            if (previous_journal_stmt.step() != SQLITE_ROW) {
                throw std::invalid_argument("Stored Program run has no causal journal head");
            }
            const auto current_journal =
                program::ProgramJournalRecord::parse(previous_journal_stmt.text(0));
            if (current_run.journal_head() != expected_journal_head ||
                current_run.run_id() != run_id ||
                current_journal.id != expected_journal_head ||
                (current_run.continuation().state != program::ContinuationState::Running &&
                 current_run.continuation().state != program::ContinuationState::Interrupted) ||
                current_journal.continuation.state != current_run.continuation().state ||
                current_run.continuation().fence != expected_fence ||
                current_journal.continuation.fence != expected_fence ||
                current_journal.sequence >= static_cast<std::uint64_t>(INT64_MAX)) {
                impl_->exec("ROLLBACK;");
                return program::ProgramTransitionPublishResult::Conflict;
            }
            const auto current_lease = load_execution_lease_locked(owner_scope, run_id);
            if (!program::detail::transition::takeover_lease_binds(
                    owner_scope, current_run, current_lease ? &*current_lease : nullptr,
                    expected_lease)) {
                impl_->exec("ROLLBACK;");
                return program::ProgramTransitionPublishResult::Conflict;
            }

            // The lineage this run belongs to, if any: the takeover moves its head to the taken-over record in the
            // same transaction, as every other store does.
            std::optional<std::string> associated_lineage_id;
            {
                Statement association(
                    impl_->db,
                    "SELECT lineage_id FROM neograph_harness_program_lineage_runs "
                    "WHERE owner_scope=? AND program_run_id=?");
                association.bind_text(1, std::string(owner_scope));
                association.bind_text(2, std::string(run_id));
                const auto result = association.step();
                if (result == SQLITE_ROW)
                    associated_lineage_id = association.text(0);
                else if (result != SQLITE_DONE)
                    throw_sqlite_error(impl_->db, "Program lineage association read failed");
            }
            std::optional<program::ProgramRunLineage> current_lineage;
            if (associated_lineage_id) {
                const program::detail::sqlite_v3::SqliteLayoutSource v3_source(
                    impl_->db, 1, impl_->v3_sql);
                impl_->guard_v2_stream_layout_locked(
                    program::detail::sqlite_v3::route_lineage_stream(
                        impl_->db, v3_source, owner_scope, *associated_lineage_id, nullptr,
                        std::nullopt, impl_->v3_sql),
                    "lineage", *associated_lineage_id);
                Statement lineage_query(
                    impl_->db,
                    "SELECT head_id, record_json FROM neograph_harness_program_lineage_heads "
                    "WHERE owner_scope=? AND lineage_id=?");
                lineage_query.bind_text(1, std::string(owner_scope));
                lineage_query.bind_text(2, *associated_lineage_id);
                const auto lineage_result = lineage_query.step();
                if (lineage_result != SQLITE_ROW) {
                    if (lineage_result != SQLITE_DONE)
                        throw_sqlite_error(impl_->db, "Program lineage CAS read failed");
                    throw std::invalid_argument("Stored Program lineage association has no head");
                }
                current_lineage = program::ProgramRunLineage::parse(lineage_query.text(1));
                if (current_lineage->id() != lineage_query.text(0) ||
                    current_lineage->owner_scope() != owner_scope ||
                    current_lineage->lineage_id() != *associated_lineage_id) {
                    throw std::invalid_argument("Stored Program lineage head binding is corrupt");
                }
            }

            auto takeover = program::detail::transition::prepare_takeover(
                owner_scope, run_id, expected_journal_head, expected_fence, current_run,
                current_journal, current_lineage);
            if (!takeover) {
                impl_->exec("ROLLBACK;");
                return program::ProgramTransitionPublishResult::Conflict;
            }
            const auto& next_journal = takeover->journal_record;
            const auto& next_run     = takeover->run_record;
            const auto next_wrapper =
                HarnessProgramRunRecord::create(artifact_, next_run, artifact_.projection());
            const auto serialized_wrapper = next_wrapper.serialize().dump();

            Statement update(
                impl_->db,
                "UPDATE neograph_harness_runs SET program_run_id=?, journal_head=?, record_json=? "
                "WHERE run_id=? AND owner_scope=? AND artifact_id=? AND bundle_id=? "
                "AND program_version_id=? AND program_run_id=? AND journal_head=?");
            update.bind_text(1, next_run.id());
            update.bind_text(2, next_run.journal_head());
            update.bind_text(3, serialized_wrapper);
            update.bind_text(4, storage_run_id);
            update.bind_text(5, std::string(owner_scope));
            update.bind_text(6, artifact_.artifact_id());
            update.bind_text(7, artifact_.bundle().id());
            update.bind_text(8, artifact_.version().id());
            update.bind_text(9, current.text(5));
            update.bind_text(10, std::string(expected_journal_head));
            if (update.step() != SQLITE_DONE) {
                throw_sqlite_error(impl_->db, "Program takeover run update failed");
            }
            if (sqlite3_changes(impl_->db) != 1) {
                impl_->exec("ROLLBACK;");
                return program::ProgramTransitionPublishResult::Conflict;
            }
            if (takeover->run_lineage) {
                Statement update_lineage(
                    impl_->db,
                    "UPDATE neograph_harness_program_lineage_heads "
                    "SET head_id=?, record_json=? WHERE owner_scope=? AND lineage_id=? AND head_id=?");
                update_lineage.bind_text(1, takeover->run_lineage->id());
                update_lineage.bind_text(2, takeover->run_lineage->serialize_canonical());
                update_lineage.bind_text(3, std::string(owner_scope));
                update_lineage.bind_text(4, takeover->run_lineage->lineage_id());
                update_lineage.bind_text(5, current_lineage->id());
                if (update_lineage.step() != SQLITE_DONE || sqlite3_changes(impl_->db) != 1)
                    throw_sqlite_error(impl_->db, "Program takeover lineage head update failed");
                Statement insert_history(
                    impl_->db,
                    "INSERT INTO neograph_harness_program_lineage_history "
                    "(owner_scope, lineage_id, head_id, record_json) VALUES(?, ?, ?, ?)");
                insert_history.bind_text(1, std::string(owner_scope));
                insert_history.bind_text(2, takeover->run_lineage->lineage_id());
                insert_history.bind_text(3, takeover->run_lineage->id());
                insert_history.bind_text(4, takeover->run_lineage->serialize_canonical());
                if (insert_history.step() != SQLITE_DONE)
                    throw_sqlite_error(impl_->db, "Program takeover lineage history insert failed");
            }
            // The lease the takeover was given ends with it, in the same transaction: the new owner holds no lease.
            if (expected_lease) {
                Statement delete_lease(
                    impl_->db,
                    "DELETE FROM neograph_harness_program_execution_leases "
                    "WHERE owner_scope=? AND program_run_id=? AND lease_id=?");
                delete_lease.bind_text(1, expected_lease->owner_scope());
                delete_lease.bind_text(2, expected_lease->run_id());
                delete_lease.bind_text(3, expected_lease->id());
                if (delete_lease.step() != SQLITE_DONE || sqlite3_changes(impl_->db) != 1)
                    throw_sqlite_error(impl_->db, "Program takeover lease delete failed");
            }
            maybe_fail(SqliteHarnessProgramFaultPoint::AfterRunWrite);
            insert_journal(storage_run_id, owner_scope, next_journal);
            maybe_fail(SqliteHarnessProgramFaultPoint::AfterJournalWrite);
            maybe_fail(SqliteHarnessProgramFaultPoint::BeforeCommit);
            impl_->exec("COMMIT;");
            return program::ProgramTransitionPublishResult::Published;
        } catch (...) {
            try {
                impl_->exec("ROLLBACK;");
            } catch (...) {}
            throw;
        }
    }

    program::ProgramTransitionPublishResult compare_publish_impl(
        std::string_view owner_scope,
        std::string_view expected_journal_head,
        std::uint64_t expected_fence,
        program::ProgramTransitionPublication publication,
        const program::ProgramGraphSafePointEvidence* safe_point_evidence,
        const program::GraphMigrationCapsule* safe_point_capsule,
        const program::ProgramExecutionLease* expected_lease,
        const program::ProgramExecutionLease* next_lease) {
        if (impl_->write_format == program::detail::sqlite_v3::schema::kV3WriteFormat) {
            const auto vouched_publication = program::detail::transition::prepare_vouched_transition(
                owner_scope, expected_journal_head, expected_fence, publication,
                safe_point_evidence, safe_point_capsule, expected_lease, next_lease);
            if (!vouched_publication) return program::ProgramTransitionPublishResult::Conflict;
            try {
                (void)HarnessProgramRunRecord::create(artifact_, publication.run_record,
                                                      artifact_.projection());
            } catch (const neograph::detail::JsonLimitExceeded&) {
                throw;
            } catch (const std::invalid_argument&) {
                return program::ProgramTransitionPublishResult::Conflict;
            }
            if (publication.run_record.owner_scope() != owner_scope) {
                return program::ProgramTransitionPublishResult::Conflict;
            }
            const auto exceeds_i64 = [](std::uint64_t value) noexcept {
                return value > static_cast<std::uint64_t>(INT64_MAX);
            };
            if (exceeds_i64(expected_fence) ||
                exceeds_i64(publication.journal_record.sequence) ||
                (publication.run_generation && exceeds_i64(publication.run_generation->generation())) ||
                (publication.run_lineage &&
                 exceeds_i64(publication.run_lineage->active_generation())) ||
                (publication.context_publication &&
                 exceeds_i64(publication.context_publication->epoch.sequence()))) {
                return program::ProgramTransitionPublishResult::Conflict;
            }
            for (const auto& event : publication.events) {
                if (exceeds_i64(event.sequence)) {
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            }
            for (const auto& effect : publication.effects) {
                if (exceeds_i64(effect.sequence())) {
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            }
            for (const auto& command : publication.commands) {
                if (exceeds_i64(command.sequence())) {
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            }
            const std::string_view publication_bytes = vouched_publication->text();
            const std::string      run_id            = publication.run_record.run_id();
            const std::string      storage_run_id    = program_storage_run_id(owner_scope, run_id);

            const auto lock = impl_->enter();
            CodecProfileRollbackGuard                       state_guard(*impl_->v3_codec);
            program::detail::sqlite_v3::SqlTransactionGuard tx(impl_->db, true);
            maybe_fail(SqliteHarnessProgramFaultPoint::AfterBegin);
            const auto persisted_artifact = load_artifact_locked(artifact_.artifact_id());
            if (!persisted_artifact ||
                persisted_artifact->serialize().dump() != artifact_.serialize().dump()) {
                tx.rollback();
                state_guard.rolled_back();
                return program::ProgramTransitionPublishResult::Conflict;
            }

            const program::detail::transition::TransitionRequest base_request{
                owner_scope,
                expected_journal_head,
                expected_fence,
                publication,
                publication_bytes,
                safe_point_evidence,
                safe_point_capsule,
                expected_lease,
                next_lease,
                false,
                &*vouched_publication};
            const auto lock_plan = program::detail::transition::plan_publication_locks(base_request);

            struct V3PubEval {
                enum class Kind { Proceed, Stale, Conflict, AlreadyPresent };
                program::detail::transition::TransitionPlan                            plan;
                std::optional<program::detail::memory_v3::CurrentRun>                  current;
                std::optional<program::ProgramChildRelationHead>                       parent_before;
                std::optional<program::ProgramChildRelationHead>                       own_before;
                bool seed_run_from_v2             = false;
                bool seed_own_lineage_from_v2     = false;
                bool seed_source_lineage_from_v2  = false;
                bool seed_parent_relation_from_v2 = false;
                bool seed_own_relation_from_v2    = false;
                bool own_relation_read_is_v2      = false;
                std::optional<program::ProgramResult>                                  v2_head_terminal_result;
                std::unique_ptr<program::detail::sqlite_v3::SqliteLayoutSource>        base_source;
                std::unique_ptr<program::detail::sqlite_v3::SeededSqliteV3LayoutSource> seeded_source;
            };
            V3PubEval eval;

            const auto evaluate_publication = [&]() -> V3PubEval::Kind {
                eval.seeded_source.reset();
                eval.base_source.reset();
                eval.plan = {};
                eval.current.reset();
                eval.parent_before.reset();
                eval.own_before.reset();
                eval.seed_run_from_v2             = false;
                eval.seed_own_lineage_from_v2     = false;
                eval.seed_source_lineage_from_v2  = false;
                eval.seed_parent_relation_from_v2 = false;
                eval.seed_own_relation_from_v2    = false;
                eval.own_relation_read_is_v2      = false;
                eval.v2_head_terminal_result.reset();

                eval.base_source = std::make_unique<program::detail::sqlite_v3::SqliteLayoutSource>(
                    impl_->db, 1, impl_->v3_sql);
                eval.seeded_source =
                    std::make_unique<program::detail::sqlite_v3::SeededSqliteV3LayoutSource>(
                        impl_->db, *eval.base_source, owner_scope, 1, /*cache_segments=*/true,
                        /*empty_v2_cache=*/nullptr);
                impl_->v3_codec->reload_profiles();
                eval.seeded_source->seed_lock_plan(lock_plan);

                const auto resolve_run_layout = [&](std::string_view rid) {
                    if (const auto cached = eval.seeded_source->cached_run_route(owner_scope, rid)) {
                        return *cached;
                    }
                    return program::detail::sqlite_v3::route_run_stream(
                        impl_->db, *eval.seeded_source, owner_scope, rid, nullptr, std::nullopt,
                        impl_->v3_sql);
                };
                const auto resolve_lineage_layout = [&](std::string_view lid) {
                    if (const auto cached =
                            eval.seeded_source->cached_lineage_route(owner_scope, lid)) {
                        return *cached;
                    }
                    return program::detail::sqlite_v3::route_lineage_stream(
                        impl_->db, *eval.seeded_source, owner_scope, lid, nullptr, std::nullopt,
                        impl_->v3_sql);
                };
                const auto resolve_relation_layout = [&](std::string_view pid) {
                    if (const auto cached =
                            eval.seeded_source->cached_relation_route(owner_scope, pid)) {
                        return *cached;
                    }
                    return program::detail::sqlite_v3::route_relation_stream(
                        impl_->db, *eval.seeded_source, owner_scope, pid, nullptr, std::nullopt,
                        impl_->v3_sql);
                };

                const SqliteHarnessRecordStore::Impl::V2ReadBackend v2(*impl_);
                const program::detail::sqlite_v3::SqliteMixedReader reader(
                    impl_->db, v2, *impl_->v3_codec, *eval.seeded_source, nullptr, false, false,
                    false, eval.seeded_source.get(), nullptr, impl_->v3_sql);
                const auto run_layout = resolve_run_layout(run_id);
                if (run_layout == program::detail::sqlite_v3::SqliteStreamLayout::V2) {
                    auto seeded = load_v2_current_run_for_seeding_locked(
                        owner_scope, run_id, expected_fence);
                    if (seeded.kind == V2SeedLoadResult::Kind::Stale) {
                        return V3PubEval::Kind::Stale;
                    }
                    if (seeded.kind == V2SeedLoadResult::Kind::Conflict ||
                        seeded.kind == V2SeedLoadResult::Kind::Absent) {
                        return V3PubEval::Kind::Conflict;
                    }
                    eval.seed_run_from_v2        = true;
                    eval.v2_head_terminal_result = std::move(seeded.v2_head_terminal_result);
                    eval.current                 = std::move(seeded.current);
                } else if (run_layout == program::detail::sqlite_v3::SqliteStreamLayout::V3 ||
                           run_layout ==
                               program::detail::sqlite_v3::SqliteStreamLayout::V3Seeded) {
                    if (reader.writer_is_stale(owner_scope, run_id, expected_fence)) {
                        return V3PubEval::Kind::Stale;
                    }
                    eval.current = reader.v3_current_run(
                        owner_scope, run_id, publication.journal_record.id,
                        publication.migration_plan.has_value());
                    if (!eval.current) {
                        throw std::invalid_argument("Stored v3 Program run is missing");
                    }
                    if (!verify_v3_run_alias_locked(owner_scope, run_id, eval.current->run_record)) {
                        return V3PubEval::Kind::Conflict;
                    }
                } else {
                    Statement exists_stmt(
                        impl_->db, "SELECT 1 FROM neograph_harness_runs WHERE run_id=?");
                    exists_stmt.bind_text(1, storage_run_id);
                    const int rc = exists_stmt.step();
                    if (rc == SQLITE_ROW) {
                        return V3PubEval::Kind::Conflict;
                    }
                    if (rc != SQLITE_DONE) {
                        throw_sqlite_error(impl_->db, "Program run presence check failed");
                    }
                }

                HarnessV2TransitionReads v2_reads(*impl_, owner_scope);
                program::detail::sqlite_v3::SqliteMixedReads mixed_reads(
                    impl_->db, owner_scope, v2_reads, *impl_->v3_codec, *eval.seeded_source,
                    nullptr, false, false, eval.seeded_source.get(), nullptr, impl_->v3_sql);
                const program::ProgramExecutionLease* current_lease =
                    (eval.current && eval.current->lease) ? &*eval.current->lease : nullptr;
                std::optional<program::detail::transition::CurrentHead> head;
                if (eval.current) {
                    head.emplace(eval.current->head());
                }
                switch (program::detail::transition::validate_transition(
                    base_request, head ? &*head : nullptr, current_lease, mixed_reads,
                    eval.plan)) {
                    case program::detail::transition::TransitionVerdict::Conflict:
                        return V3PubEval::Kind::Conflict;
                    case program::detail::transition::TransitionVerdict::AlreadyPresent:
                        return V3PubEval::Kind::AlreadyPresent;
                    case program::detail::transition::TransitionVerdict::Proceed:
                        break;
                }
                verify_source_runs_for_publication_locked(owner_scope, publication, mixed_reads);
                if (publication.run_lineage) {
                    eval.seed_own_lineage_from_v2 =
                        (resolve_lineage_layout(publication.run_lineage->lineage_id()) ==
                         program::detail::sqlite_v3::SqliteStreamLayout::V2);
                }
                const program::ProgramRunLineage* source_lin =
                    publication.fork_source_lineage
                        ? &*publication.fork_source_lineage
                        : (publication.recorded_replay_source_lineage
                               ? &*publication.recorded_replay_source_lineage
                               : nullptr);
                if (source_lin != nullptr) {
                    eval.seed_source_lineage_from_v2 =
                        (resolve_lineage_layout(source_lin->lineage_id()) ==
                         program::detail::sqlite_v3::SqliteStreamLayout::V2);
                }
                if (eval.plan.closed_relation_head &&
                    exceeds_i64(eval.plan.closed_relation_head->epoch())) {
                    return V3PubEval::Kind::Conflict;
                }
                if (eval.plan.relation_head) {
                    eval.seed_parent_relation_from_v2 =
                        (resolve_relation_layout(eval.plan.relation_head->data().parent_run_id) ==
                         program::detail::sqlite_v3::SqliteStreamLayout::V2);
                    eval.parent_before = mixed_reads.relation_head(
                        eval.plan.relation_head->data().parent_run_id,
                        program::detail::transition::TransitionReads::Lock::None);
                }
                if (eval.plan.closed_relation_head) {
                    eval.seed_own_relation_from_v2 =
                        (resolve_relation_layout(
                             eval.plan.closed_relation_head->data().parent_run_id) ==
                         program::detail::sqlite_v3::SqliteStreamLayout::V2);
                    eval.own_before = mixed_reads.relation_head(
                        eval.plan.closed_relation_head->data().parent_run_id,
                        program::detail::transition::TransitionReads::Lock::None);
                }
                if (eval.plan.own_relation_read && !eval.plan.closed_relation_head) {
                    eval.own_relation_read_is_v2 =
                        (resolve_relation_layout(publication.run_record.logical_run_id()) ==
                         program::detail::sqlite_v3::SqliteStreamLayout::V2);
                }
                return V3PubEval::Kind::Proceed;
            };

            switch (evaluate_publication()) {
                case V3PubEval::Kind::Stale:
                    tx.rollback();
                    state_guard.rolled_back();
                    return program::ProgramTransitionPublishResult::Stale;
                case V3PubEval::Kind::Conflict:
                    tx.rollback();
                    state_guard.rolled_back();
                    return program::ProgramTransitionPublishResult::Conflict;
                case V3PubEval::Kind::AlreadyPresent:
                    tx.rollback();
                    state_guard.rolled_back();
                    return program::ProgramTransitionPublishResult::AlreadyPresent;
                case V3PubEval::Kind::Proceed:
                    break;
            }

            program::detail::sqlite_v3::SqliteStage stage(impl_->db, *eval.seeded_source, 1,
                                                          impl_->v3_sql);
            auto write_plan = program::detail::memory_v3::with_v3_read_scope(
                *eval.seeded_source, [&](program::detail::memory_v3::V3ScopedLayout scoped_layout) {
                    return program::detail::memory_v3::plan_v3_publication(
                        stage, scoped_layout, impl_->v3_codec->write_env(),
                        program::detail::memory_v3::PublicationWrite{
                            base_request,
                            eval.plan,
                            std::move(eval.parent_before),
                            std::move(eval.own_before),
                            eval.seed_run_from_v2,
                            eval.seed_own_lineage_from_v2,
                            eval.seed_source_lineage_from_v2,
                            eval.seed_parent_relation_from_v2,
                            eval.seed_own_relation_from_v2,
                            eval.own_relation_read_is_v2,
                            eval.v2_head_terminal_result});
                });
            const auto commit_result = commit_harness_v3_stage_locked(
                tx, stage, write_plan, eval.seeded_source.get());
            if (!commit_result.ok()) {
                if (commit_result.verdict.kind ==
                    program::detail::memory_v3::VerdictKind::TargetCollected) {
                    state_guard.rolled_back();
                    return program::ProgramTransitionPublishResult::Collected;
                }
                if (commit_result.verdict.kind ==
                    program::detail::memory_v3::VerdictKind::RetryableConflict) {
                    state_guard.rolled_back();
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                if (commit_result.verdict.kind !=
                    program::detail::memory_v3::VerdictKind::RefMismatch) {
                    throw program::detail::sqlite_v3::SqliteStageRefused(commit_result.verdict);
                }
                program::detail::sqlite_v3::SqlTransactionGuard recheck_tx(impl_->db, true);
                const auto                                      recheck = evaluate_publication();
                recheck_tx.rollback();
                if (recheck == V3PubEval::Kind::Stale) {
                    state_guard.rolled_back();
                    return program::ProgramTransitionPublishResult::Stale;
                }
                if (recheck == V3PubEval::Kind::Conflict) {
                    state_guard.rolled_back();
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                if (recheck == V3PubEval::Kind::AlreadyPresent) {
                    state_guard.rolled_back();
                    return program::ProgramTransitionPublishResult::AlreadyPresent;
                }
                throw program::detail::sqlite_v3::SqliteStageRefused(commit_result.verdict);
            }
            upsert_v3_run_alias_locked(owner_scope, run_id, publication.run_record,
                                       !eval.current.has_value());
            maybe_fail(SqliteHarnessProgramFaultPoint::BeforeCommit);
            tx.commit();
            impl_->store_header_is_v3 = true;
            state_guard.committed();
            stage.complete_commit();
            return program::ProgramTransitionPublishResult::Published;
        }
        std::string                            publication_bytes;
        std::optional<HarnessProgramRunRecord> wrapper;
        if (!expected_journal_head.empty() && !is_program_identity(expected_journal_head)) {
            return program::ProgramTransitionPublishResult::Conflict;
        }
        if (expected_fence == 0 ||
            publication.run_record.continuation().fence != expected_fence ||
            publication.journal_record.continuation.fence != expected_fence) {
            return program::ProgramTransitionPublishResult::Conflict;
        }
        try {
            if (static_cast<bool>(safe_point_evidence) !=
                static_cast<bool>(safe_point_capsule) ||
                (safe_point_evidence && (!expected_lease || next_lease)) ||
                !valid_effect_outbox_binding(publication.run_record, publication.effects)) {
                return program::ProgramTransitionPublishResult::Conflict;
            }
            publication_bytes = publication.serialize_canonical();
            wrapper.emplace(HarnessProgramRunRecord::create(artifact_, publication.run_record,
                                                            artifact_.projection()));
            if (publication.journal_record.sequence > static_cast<std::uint64_t>(INT64_MAX)) {
                return program::ProgramTransitionPublishResult::Conflict;
            }
            if ((publication.run_generation &&
                 publication.run_generation->generation() >
                     static_cast<std::uint64_t>(INT64_MAX)) ||
                (publication.run_lineage &&
                 publication.run_lineage->active_generation() >
                     static_cast<std::uint64_t>(INT64_MAX))) {
                return program::ProgramTransitionPublishResult::Conflict;
            }
            for (const auto& event : publication.events) {
                if (event.sequence > static_cast<std::uint64_t>(INT64_MAX)) {
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            }
            for (const auto& effect : publication.effects) {
                if (effect.sequence() > static_cast<std::uint64_t>(INT64_MAX)) {
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            }
            for (const auto& command : publication.commands) {
                if (command.sequence() > static_cast<std::uint64_t>(INT64_MAX)) {
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            }
            if (publication.context_publication &&
                publication.context_publication->epoch.sequence() >
                    static_cast<std::uint64_t>(INT64_MAX)) {
                return program::ProgramTransitionPublishResult::Conflict;
            }
        } catch (const neograph::detail::JsonLimitExceeded&) {
            // A publication over a stored document's limits is refused as the typed limit, never as a Conflict.
            throw;
        } catch (const std::invalid_argument&) {
            return program::ProgramTransitionPublishResult::Conflict;
        }
        if (publication.run_record.owner_scope() != owner_scope) {
            return program::ProgramTransitionPublishResult::Conflict;
        }

        const auto      run_id             = publication.run_record.run_id();
        const auto      storage_run_id     = program_storage_run_id(owner_scope, run_id);
        const auto      serialized_wrapper = wrapper->serialize().dump();
        const auto lock = impl_->enter();
        impl_->exec("BEGIN IMMEDIATE;");
        try {
            maybe_fail(SqliteHarnessProgramFaultPoint::AfterBegin);
            const auto persisted_artifact = load_artifact_locked(artifact_.artifact_id());
            if (!persisted_artifact ||
                persisted_artifact->serialize().dump() != artifact_.serialize().dump()) {
                impl_->exec("ROLLBACK;");
                return program::ProgramTransitionPublishResult::Conflict;
            }
            const auto lock_plan = program::detail::transition::plan_publication_locks(
                program::detail::transition::TransitionRequest{
                    owner_scope, expected_journal_head, expected_fence, publication,
                    publication_bytes, safe_point_evidence, safe_point_capsule, expected_lease,
                    next_lease, false, nullptr});
            impl_->guard_v2_publication_streams_locked(
                owner_scope, run_id, publication.run_record.logical_run_id(), lock_plan);

            Statement current(impl_->db,
                              "SELECT owner_scope, artifact_id, bundle_id, program_version_id, "
                              "program_run_id, journal_head, record_json, program_publication_json "
                              "FROM neograph_harness_runs WHERE run_id=?");
            current.bind_text(1, storage_run_id);
            const auto current_result = current.step();
            const bool exists         = current_result == SQLITE_ROW;
            if (current_result != SQLITE_ROW && current_result != SQLITE_DONE) {
                throw_sqlite_error(impl_->db, "Program run CAS read failed");
            }
            if (exists && current.text(4).empty()) {
                impl_->exec("ROLLBACK;");
                return program::ProgramTransitionPublishResult::Conflict;
            }
            if (safe_point_evidence && !exists) {
                impl_->exec("ROLLBACK;");
                return program::ProgramTransitionPublishResult::Conflict;
            }
            const auto current_lease = load_execution_lease_locked(owner_scope, run_id);
            if (exists) {
                try {
                    const auto previous_publication =
                        program::ProgramTransitionPublication::parse(current.text(7));
                    if (previous_publication.migration_plan) {
                        if (publication.migration_plan &&
                            publication.migration_plan->id() !=
                                previous_publication.migration_plan->id()) {
                            impl_->exec("ROLLBACK;");
                            return program::ProgramTransitionPublishResult::Conflict;
                        }
                        publication.migration_plan = previous_publication.migration_plan;
                        publication_bytes = publication.serialize_canonical();
                    } else if (publication.migration_plan) {
                        impl_->exec("ROLLBACK;");
                        return program::ProgramTransitionPublishResult::Conflict;
                    }
                } catch (const neograph::detail::JsonLimitExceeded&) {
                    throw;  // the outer handler rolls back; the limit reaches the caller as the typed error
                } catch (const std::invalid_argument&) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            }
            if (exists) {
                const auto stored_wrapper =
                    HarnessProgramRunRecord::parse(parse_own_json(current.text(6)));
                if (stored_wrapper.run_record().run_id() != run_id) {
                    throw std::invalid_argument("Stored Program run alias is corrupt");
                }
                if (current.text(0) != stored_wrapper.owner_scope() ||
                    current.text(1) != stored_wrapper.artifact_id() ||
                    current.text(2) != stored_wrapper.run_record().bundle_id() ||
                    current.text(3) != stored_wrapper.run_record().program_version_id() ||
                    current.text(4) != stored_wrapper.run_record().id() ||
                    current.text(5) != stored_wrapper.run_record().journal_head()) {
                    throw std::invalid_argument("Stored Program run SQLite binding is corrupt");
                }
                stored_wrapper.validate_artifact(artifact_);
                validate_publication_locked(stored_wrapper, current.text(5), current.text(7));
                if (stored_wrapper.run_record().continuation().fence != expected_fence) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            }
            if (exists && current.text(5) == publication.journal_record.id &&
                current.text(7) == publication_bytes) {
                if (safe_point_capsule) {
                    const auto stored = load_graph_migration_capsule_locked(
                        owner_scope, publication.run_record.run_id(),
                        safe_point_capsule->source_lineage_head_id());
                    if (!stored || stored->id() != safe_point_capsule->id()) {
                        impl_->exec("ROLLBACK;");
                        return program::ProgramTransitionPublishResult::Conflict;
                    }
                }
                const bool lease_result_matches = next_lease
                    ? current_lease && current_lease->id() == next_lease->id()
                    : !expected_lease || !current_lease;
                if (!lease_result_matches) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                impl_->exec("ROLLBACK;");
                return expected_journal_head == publication.journal_record.previous_id
                           ? program::ProgramTransitionPublishResult::AlreadyPresent
                            : program::ProgramTransitionPublishResult::Conflict;
            }
            if (expected_lease) {
                if (!current_lease || current_lease->id() != expected_lease->id() || !exists ||
                    expected_lease->owner_scope() != owner_scope ||
                    expected_lease->run_id() != run_id ||
                    expected_lease->attempt() !=
                        program::ProgramTransitionPublication::parse(current.text(7))
                            .run_record.continuation().attempt ||
                    expected_lease->program_version_id() != current.text(3) ||
                    expected_lease->bundle_id() != current.text(2)) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            } else if (current_lease) {
                impl_->exec("ROLLBACK;");
                return program::ProgramTransitionPublishResult::Conflict;
            }
            if (next_lease &&
                !program::does_program_execution_lease_bind(*next_lease, publication, expected_lease)) {
                impl_->exec("ROLLBACK;");
                return program::ProgramTransitionPublishResult::Conflict;
            }
            if (!exists && publication.fork_source_lineage) {
                const auto fork = publication.run_record.fork_receipt();
                if (!fork || fork->storage_schema_version() <
                                 program::ForkCompatibilityReceipt::STORAGE_SCHEMA_VERSION) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            }

            std::optional<std::string> associated_lineage_id;
            {
                Statement association(
                    impl_->db,
                    "SELECT lineage_id FROM neograph_harness_program_lineage_runs "
                    "WHERE owner_scope=? AND program_run_id=?");
                association.bind_text(1, std::string(owner_scope));
                association.bind_text(2, run_id);
                const auto result = association.step();
                if (result == SQLITE_ROW)
                    associated_lineage_id = association.text(0);
                else if (result != SQLITE_DONE)
                    throw_sqlite_error(impl_->db, "Program lineage association read failed");
            }
            if (exists && associated_lineage_id) {
                if (!publication.run_lineage ||
                    *associated_lineage_id != publication.run_lineage->lineage_id()) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            } else if (!exists && associated_lineage_id) {
                throw std::invalid_argument("Stored Program lineage association is orphaned");
            }

            std::optional<program::ProgramRunLineage> current_lineage;
            if (publication.run_lineage) {
                Statement lineage_query(
                    impl_->db,
                    "SELECT head_id, record_json FROM neograph_harness_program_lineage_heads "
                    "WHERE owner_scope=? AND lineage_id=?");
                lineage_query.bind_text(1, std::string(owner_scope));
                lineage_query.bind_text(2, publication.run_lineage->lineage_id());
                const auto lineage_result = lineage_query.step();
                if (lineage_result == SQLITE_ROW) {
                    current_lineage = program::ProgramRunLineage::parse(lineage_query.text(1));
                    if (current_lineage->id() != lineage_query.text(0) ||
                        current_lineage->owner_scope() != owner_scope ||
                        current_lineage->lineage_id() != publication.run_lineage->lineage_id()) {
                        throw std::invalid_argument("Stored Program lineage head binding is corrupt");
                    }
                } else if (lineage_result != SQLITE_DONE) {
                    throw_sqlite_error(impl_->db, "Program lineage CAS read failed");
                }

                const bool adopting_legacy = exists && !associated_lineage_id;
                if (!current_lineage) {
                    if (!publication.run_generation ||
                        !program::is_valid_program_run_lineage_initial(
                            *publication.run_lineage, *publication.run_generation)) {
                        impl_->exec("ROLLBACK;");
                        return program::ProgramTransitionPublishResult::Conflict;
                    }
                } else if (adopting_legacy ||
                           !program::is_valid_program_run_lineage_transition(
                               *current_lineage, *publication.run_lineage,
                               publication.run_generation)) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }

                if (current_lineage && !publication.run_generation) {
                    Statement generation_query(
                        impl_->db,
                        "SELECT generation_id, record_json FROM "
                        "neograph_harness_program_generations "
                        "WHERE owner_scope=? AND lineage_id=? AND generation=?");
                    generation_query.bind_text(1, std::string(owner_scope));
                    generation_query.bind_text(2, publication.run_lineage->lineage_id());
                    generation_query.bind_int64(
                        3, static_cast<std::int64_t>(publication.run_lineage->active_generation()));
                    if (generation_query.step() != SQLITE_ROW) {
                        throw std::invalid_argument("Stored Program lineage has no active generation");
                    }
                    const auto active =
                        program::ProgramRunGeneration::parse(generation_query.text(1));
                    if (active.id() != generation_query.text(0) ||
                        !program::does_program_run_generation_bind(
                            active, *publication.run_lineage, publication.run_record)) {
                        impl_->exec("ROLLBACK;");
                        return program::ProgramTransitionPublishResult::Conflict;
                    }
                }
                if (current_lineage && publication.run_generation) {
                    Statement previous_generation_query(
                        impl_->db,
                        "SELECT record_json FROM neograph_harness_program_generations "
                        "WHERE owner_scope=? AND lineage_id=? AND generation=?");
                    previous_generation_query.bind_text(1, std::string(owner_scope));
                    previous_generation_query.bind_text(2,
                                                        publication.run_lineage->lineage_id());
                    previous_generation_query.bind_int64(
                        3, static_cast<std::int64_t>(current_lineage->active_generation()));
                    if (previous_generation_query.step() != SQLITE_ROW) {
                        throw std::invalid_argument("Stored Program predecessor generation is missing");
                    }
                    const auto previous_generation = program::ProgramRunGeneration::parse(
                        previous_generation_query.text(0));
                    {
                        const program::detail::sqlite_v3::SqliteLayoutSource v3_source(
                            impl_->db, 1, impl_->v3_sql);
                        impl_->guard_v2_stream_layout_locked(
                            program::detail::sqlite_v3::route_run_stream(
                                impl_->db, v3_source, owner_scope, previous_generation.run_id(),
                                nullptr, std::nullopt, impl_->v3_sql),
                            "run", previous_generation.run_id());
                        impl_->guard_v2_run_associated_lineages_locked(
                            v3_source, owner_scope, previous_generation.run_id());
                    }
                    if (previous_generation.child_depth() !=
                        publication.run_generation->child_depth()) {
                        impl_->exec("ROLLBACK;");
                        return program::ProgramTransitionPublishResult::Conflict;
                    }
                    const auto source_wrapper =
                        load_wrapper_locked(owner_scope, previous_generation.run_id());
                    if (!source_wrapper) {
                        impl_->exec("ROLLBACK;");
                        return program::ProgramTransitionPublishResult::Conflict;
                    }
                    const auto& source = source_wrapper->run_record();
                    const auto graph_migration =
                        publication.run_generation->graph_migration_receipt();
                    const auto source_contexts = load_context_publications_locked(
                        owner_scope, previous_generation.run_id(), 0);
                    const auto source_hooks = load_hook_outbox_entries_locked(
                        owner_scope, previous_generation.run_id());
                    bool valid_successor = program::is_valid_program_runtime_state_transfer(
                        publication.run_generation->runtime_state_transfer_receipt(),
                        previous_generation, *current_lineage, source, source_contexts,
                        source_hooks, *publication.run_generation, publication.run_record,
                        publication.context_publication);
                    if (valid_successor && graph_migration) {
                        Statement command_query(
                            impl_->db,
                            "SELECT 1 FROM neograph_harness_program_javascript_commands "
                            "WHERE run_id=? LIMIT 1");
                        command_query.bind_text(
                            1, program_storage_run_id(owner_scope,
                                                      previous_generation.run_id()));
                        const auto command_result = command_query.step();
                        if (command_result != SQLITE_ROW && command_result != SQLITE_DONE) {
                            throw_sqlite_error(
                                impl_->db, "Program migration command read failed");
                        }
                        const bool has_command = command_result == SQLITE_ROW;
                        const auto durable_capsule = load_graph_migration_capsule_locked(
                            owner_scope, previous_generation.run_id(), current_lineage->id());
                        valid_successor = durable_capsule && next_lease && !has_command &&
                            publication.commands.empty() &&
                            publication.effects.empty() && publication.events.size() == 1 &&
                            program::does_program_graph_migration_started_event_bind(
                                publication.events.front(), publication.run_record) &&
                            publication.run_record.event_sequence() == 1 &&
                            publication.migration_plan &&
                            program::is_valid_program_graph_migration_transition(
                                previous_generation, *current_lineage, source,
                                *durable_capsule, *publication.migration_plan,
                                *publication.run_generation,
                                *publication.run_lineage, publication.run_record);
                    } else if (valid_successor) {
                        Statement checkpoint_query(
                            impl_->db,
                            "SELECT record_json, owner_scope, bundle_id, coordinate_id, record_id "
                            "FROM neograph_harness_program_javascript_commands "
                            "WHERE run_id=? ORDER BY sequence DESC LIMIT 1");
                        checkpoint_query.bind_text(
                            1, program_storage_run_id(owner_scope,
                                                      previous_generation.run_id()));
                        if (checkpoint_query.step() == SQLITE_ROW) {
                            const auto checkpoint =
                                program::ProgramJavaScriptCommandJournalEntry::parse(
                                    checkpoint_query.text(0));
                            valid_successor = checkpoint_query.text(1) == owner_scope &&
                                checkpoint_query.text(2) == checkpoint.bundle_id() &&
                                checkpoint_query.text(3) == checkpoint.coordinate_id() &&
                                checkpoint_query.text(4) == checkpoint.id() &&
                                program::is_valid_program_replacement_transition(
                                    previous_generation, *current_lineage, source,
                                    checkpoint, *publication.run_generation,
                                    *publication.run_lineage, publication.run_record);
                        }
                    }
                    if (!valid_successor) {
                        impl_->exec("ROLLBACK;");
                        return program::ProgramTransitionPublishResult::Conflict;
                    }
                    Statement duplicate_generation(
                        impl_->db,
                        "SELECT 1 FROM neograph_harness_program_generations "
                        "WHERE owner_scope=? AND lineage_id=? AND generation=?");
                    duplicate_generation.bind_text(1, std::string(owner_scope));
                    duplicate_generation.bind_text(2, publication.run_lineage->lineage_id());
                    duplicate_generation.bind_int64(
                        3, static_cast<std::int64_t>(publication.run_generation->generation()));
                    if (duplicate_generation.step() == SQLITE_ROW) {
                        impl_->exec("ROLLBACK;");
                        return program::ProgramTransitionPublishResult::Conflict;
                    }
                }
            }

            std::optional<program::ProgramRunLineage> current_fork_source;
            if (publication.fork_source_lineage) {
                Statement source_lineage_query(
                    impl_->db,
                    "SELECT head_id, record_json FROM neograph_harness_program_lineage_heads "
                    "WHERE owner_scope=? AND lineage_id=?");
                source_lineage_query.bind_text(1, std::string(owner_scope));
                source_lineage_query.bind_text(
                    2, publication.fork_source_lineage->lineage_id());
                if (source_lineage_query.step() != SQLITE_ROW) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                current_fork_source =
                    program::ProgramRunLineage::parse(source_lineage_query.text(1));
                if (current_fork_source->id() != source_lineage_query.text(0) ||
                    !program::is_valid_program_run_lineage_transition(
                        *current_fork_source, *publication.fork_source_lineage) ||
                    !fork_allocation_fits(*current_fork_source,
                                          *publication.fork_source_lineage,
                                          publication.journal_record.remaining_budget)) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }

                Statement source_generation_query(
                    impl_->db,
                    "SELECT record_json FROM neograph_harness_program_generations "
                    "WHERE owner_scope=? AND lineage_id=? AND generation=?");
                source_generation_query.bind_text(1, std::string(owner_scope));
                source_generation_query.bind_text(2, current_fork_source->lineage_id());
                source_generation_query.bind_int64(
                    3, static_cast<std::int64_t>(current_fork_source->active_generation()));
                if (source_generation_query.step() != SQLITE_ROW) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                const auto source_generation = program::ProgramRunGeneration::parse(
                    source_generation_query.text(0));
                {
                    const program::detail::sqlite_v3::SqliteLayoutSource v3_source(
                        impl_->db, 1, impl_->v3_sql);
                    impl_->guard_v2_stream_layout_locked(
                        program::detail::sqlite_v3::route_run_stream(
                            impl_->db, v3_source, owner_scope, source_generation.run_id(),
                            nullptr, std::nullopt, impl_->v3_sql),
                        "run", source_generation.run_id());
                }
                Statement source_run_query(
                    impl_->db,
                    "SELECT record_json FROM neograph_harness_runs "
                    "WHERE run_id=? AND owner_scope=?");
                source_run_query.bind_text(
                    1, program_storage_run_id(owner_scope, source_generation.run_id()));
                source_run_query.bind_text(2, std::string(owner_scope));
                if (source_run_query.step() != SQLITE_ROW) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                const auto source = HarnessProgramRunRecord::parse(
                    parse_own_json(source_run_query.text(0))).run_record();
                const auto source_contexts = load_context_publications_locked(
                    owner_scope, source_generation.run_id(), 0);
                const auto fork       = publication.run_record.fork_receipt();
                const auto checkpoint = source.exact_checkpoint();
                const auto resume_binds = [&]() noexcept {
                    if (!fork || fork->storage_schema_version() <
                                     program::ForkCompatibilityReceipt::STORAGE_SCHEMA_VERSION) {
                        return true;
                    }
                    try {
                        if (const auto source_pending = source.pending_input()) {
                            const auto target_pending = publication.run_record.pending_input();
                            const auto result =
                                target_pending ? target_pending->consumed_result() : std::nullopt;
                            if (!target_pending || !result ||
                                publication.run_record.pending_effect() ||
                                !fork->matches_initial_resume(target_pending->call_id(), *result)) {
                                return false;
                            }
                            const auto applied = source_pending->submit(
                                target_pending->call_id(), *result,
                                static_cast<std::uint64_t>(publication.run_record.created_at_ms()));
                            return applied.disposition ==
                                       program::ProgramPendingDisposition::Applied &&
                                   applied.value == *target_pending;
                        }
                        if (const auto source_pending = source.pending_effect()) {
                            const auto target_pending = publication.run_record.pending_effect();
                            const auto result =
                                target_pending ? target_pending->reconciled_result() : std::nullopt;
                            if (!target_pending || !result ||
                                publication.run_record.pending_input() ||
                                !fork->matches_initial_resume(target_pending->call_id(), *result)) {
                                return false;
                            }
                            const auto applied = source_pending->submit(
                                target_pending->call_id(), target_pending->effect_id(), *result,
                                static_cast<std::uint64_t>(publication.run_record.created_at_ms()));
                            return applied.disposition ==
                                       program::ProgramPendingDisposition::Applied &&
                                   applied.value == *target_pending;
                        }
                        return !publication.run_record.pending_input() &&
                               !publication.run_record.pending_effect() &&
                               fork->initial_resume_binding() &&
                               !fork->initial_resume_binding()->target_pending_id;
                    } catch (const std::exception&) {
                        return false;
                    }
                };
                if (!fork || !checkpoint || source.run_id() == publication.run_record.run_id() ||
                    has_blocking_hook_obligation(load_hook_outbox_entries_locked(
                        owner_scope, source_generation.run_id())) ||
                    !program::is_valid_program_runtime_context_clone(
                        source_contexts, publication.run_record,
                        publication.context_publication) ||
                    source.child_depth() != 0 || !source.invocation().parent_run_id.empty() ||
                    publication.run_record.created_at_ms() < source.updated_at_ms() ||
                    source.continuation().state != program::ContinuationState::Interrupted ||
                    current_fork_source->committed_descendant_budget() != program::RunBudget{} ||
                    !fork->compatible() ||
                    fork->owner_scope() != owner_scope ||
                    fork->source_run_id() != source_generation.run_id() ||
                    fork->source_program_version_id() !=
                        source_generation.program_version_id() ||
                    fork->source_checkpoint_id() != checkpoint->checkpoint_id ||
                    fork->target_program_version_id() !=
                        publication.run_record.program_version_id() ||
                    !resume_binds() || source.id() != current_fork_source->active_run_record_id() ||
                    source.journal_head() != current_fork_source->active_journal_head()) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            } else if (!exists && publication.run_record.fork_receipt()) {
                impl_->exec("ROLLBACK;");
                return program::ProgramTransitionPublishResult::Conflict;
            }
            if (publication.recorded_replay_source) {
                const auto& receipt = *publication.recorded_replay_source;
                Statement source_lineage_query(
                    impl_->db,
                    "SELECT head_id, record_json FROM neograph_harness_program_lineage_heads "
                    "WHERE owner_scope=? AND lineage_id=?");
                source_lineage_query.bind_text(1, std::string(owner_scope));
                source_lineage_query.bind_text(
                    2, publication.recorded_replay_source_lineage->lineage_id());
                if (exists || source_lineage_query.step() != SQLITE_ROW) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                const auto lineage = program::ProgramRunLineage::parse(source_lineage_query.text(1));
                Statement source_run_query(
                    impl_->db, "SELECT record_json FROM neograph_harness_runs "
                               "WHERE run_id=? AND owner_scope=?");
                source_run_query.bind_text(1, program_storage_run_id(owner_scope, receipt.run_id));
                source_run_query.bind_text(2, std::string(owner_scope));
                if (source_run_query.step() != SQLITE_ROW) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                const auto source = HarnessProgramRunRecord::parse(
                    parse_own_json(source_run_query.text(0))).run_record();
                const auto contexts = load_context_publications_locked(owner_scope, receipt.run_id, 0);
                if (lineage.id() != source_lineage_query.text(0) ||
                    has_blocking_hook_obligation(load_hook_outbox_entries_locked(
                        owner_scope, receipt.run_id)) ||
                    !program::is_valid_program_runtime_context_clone(
                        contexts, publication.run_record, publication.context_publication) ||
                    !program::is_valid_program_recorded_replay_allocation(publication, lineage, source)) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            }

            program::detail::transition::TransitionPlan relation_plan;
            {
                RelationReads relation_reads(*this, owner_scope);
                if (!program::detail::transition::relation_parts_bind(
                        relation_reads, owner_scope, exists, publication, relation_plan)) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            }

            const auto new_terminal = publication.run_record.terminal_result();
            const bool publishes_terminal_event =
                !publication.events.empty() &&
                publication.events.back().kind == program::ProgramEventKind::Terminal;

            if (!exists) {
                if (!expected_journal_head.empty() ||
                    !publication.journal_record.previous_id.empty() ||
                    publication.journal_record.sequence != 1 ||
                    !budget_is_empty(publication.journal_record.inflight_reservation) ||
                    publication.events.empty() ||
                    publication.events.front().kind != program::ProgramEventKind::Started ||
                    publication.run_record.event_sequence() != publication.events.size() ||
                    publication.run_record.effect_sequence() != publication.effects.size() ||
                    publication.events.front().sequence != 1 ||
                    (!publication.effects.empty() && publication.effects.front().sequence() != 1) ||
                    !program::detail::transition::valid_command_history_append(
                        publication.run_record, {}, publication.commands) ||
                    !program::is_valid_program_context_history_append(
                        {}, publication.context_publication) ||
                    (new_terminal && !publishes_terminal_event) ||
                    (publication.run_record.fork_receipt() && !publication.migration_plan)) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            } else {
                if (current.text(0) != owner_scope || current.text(1) != artifact_.artifact_id() ||
                    current.text(2) != artifact_.bundle().id() ||
                    current.text(3) != artifact_.version().id() ||
                    current.text(5) != expected_journal_head ||
                    publication.journal_record.previous_id != expected_journal_head) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                const auto previous_wrapper =
                    HarnessProgramRunRecord::parse(parse_own_json(current.text(6)));
                previous_wrapper.validate_artifact(artifact_);
                const auto previous_run = previous_wrapper.run_record();
                const auto old_terminal = previous_run.terminal_result();
                const auto old_fork     = previous_run.fork_receipt();
                const auto new_fork     = publication.run_record.fork_receipt();
                const bool same_fork    = old_fork.has_value() == new_fork.has_value() &&
                                       (!old_fork || old_fork->id() == new_fork->id());
                const auto old_state = previous_run.continuation().state;
                const bool old_is_final =
                    old_state != program::ContinuationState::Running &&
                    old_state != program::ContinuationState::Interrupted &&
                    old_state != program::ContinuationState::AmbiguousEffect;
                if ((old_terminal && old_is_final && !new_terminal) ||
                    (new_terminal && (!old_terminal || old_terminal->id() != new_terminal->id()) &&
                     !publishes_terminal_event)) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                if (publication.run_record.exact_checkpoint() ==
                        previous_run.exact_checkpoint() &&
                    publication.run_record.exact_checkpoint_content_id() !=
                        previous_run.exact_checkpoint_content_id()) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                Statement previous_journal(
                    impl_->db,
                    "SELECT record_json FROM neograph_harness_program_journal "
                    "WHERE run_id=? ORDER BY sequence DESC LIMIT 1");
                previous_journal.bind_text(1, storage_run_id);
                if (previous_journal.step() != SQLITE_ROW) {
                    throw std::invalid_argument("Stored Program run has no causal journal head");
                }
                const auto previous =
                    program::ProgramJournalRecord::parse(previous_journal.text(0));
                {
                    // A spend leaves enough for the children already granted. The store hosts no child run,
                    // so its relation head is absent and the check passes; it is made here so that the
                    // rule holds for every store that has rows.
                    const std::optional<program::MigrationPlan> no_plan;
                    const program::detail::transition::CurrentHead current_head{previous_run, previous,
                                                                                no_plan, {}};
                    RelationReads spend_reads(*this, owner_scope);
                    if (!program::detail::transition::spend_keeps_children_funded(
                            spend_reads, &current_head, publication)) {
                        impl_->exec("ROLLBACK;");
                        return program::ProgramTransitionPublishResult::Conflict;
                    }
                }
                std::vector<program::ProgramEffectOutboxEntry> previous_effects;
                Statement previous_effect_rows(
                    impl_->db,
                    "SELECT record_json FROM neograph_harness_program_effects "
                          "WHERE run_id=? ORDER BY sequence");
                previous_effect_rows.bind_text(1, storage_run_id);
                while (true) {
                    const auto effect_result = previous_effect_rows.step();
                    if (effect_result == SQLITE_DONE) break;
                    if (effect_result != SQLITE_ROW) {
                        throw_sqlite_error(impl_->db, "Program effect history read failed");
                    }
                    previous_effects.push_back(
                        program::ProgramEffectOutboxEntry::parse(previous_effect_rows.text(0)));
                }
                if (!effect_ids_are_unique(previous_effects, publication.effects)) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                std::optional<program::ProgramJavaScriptCommandJournalEntry> last_command;
                Statement last_command_row(impl_->db,
                                           "SELECT record_json FROM "
                                           "neograph_harness_program_javascript_commands "
                                           "WHERE run_id=? ORDER BY sequence DESC LIMIT 1");
                last_command_row.bind_text(1, storage_run_id);
                const int last_command_rc = last_command_row.step();
                if (last_command_rc == SQLITE_ROW) {
                    last_command.emplace(program::ProgramJavaScriptCommandJournalEntry::parse(
                        last_command_row.text(0)));
                } else if (last_command_rc != SQLITE_DONE) {
                    throw_sqlite_error(impl_->db,
                                       "Program JavaScript command history read failed");
                }
                const auto previous_context =
                    load_context_publications_locked(owner_scope, run_id, 0);
                if (!program::is_valid_program_context_history_append(
                        previous_context, publication.context_publication)) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                const auto previous_hooks = load_hook_outbox_entries_locked(owner_scope, run_id);
                if (!program::is_valid_program_hook_history_append(
                        previous_hooks, publication.hook_outbox_entries,
                        publication.run_record)) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                // A publication that carries a graph-safe-point capsule or its evidence must be a valid graph safe
                // point, whatever else it carries, as on every transition store: the capsule binds this run and owner.
                if ((safe_point_evidence || safe_point_capsule) &&
                    (!safe_point_evidence || !safe_point_capsule || !expected_lease ||
                     !program::is_valid_program_graph_safe_point_transition(
                         previous_run, previous, publication, *safe_point_evidence, *safe_point_capsule,
                         *expected_lease))) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                if (!program::detail::transition::valid_command_history_append_after(
                        previous_run, last_command, publication.commands) ||
                    !program::detail::transition::valid_command_reservation_transition(
                        previous_run, previous, publication.journal_record,
                        last_command, publication, safe_point_evidence,
                        safe_point_capsule, expected_lease)) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
                if (previous.id != expected_journal_head ||
                    previous.continuation.fence != expected_fence ||
                    previous_run.continuation().fence != expected_fence ||
                    publication.run_record.created_at_ms() != previous_run.created_at_ms() ||
                    publication.run_record.updated_at_ms() < previous_run.updated_at_ms() ||
                    publication.run_record.binding_fingerprint() !=
                        previous_run.binding_fingerprint() ||
                    !same_fork ||
                    publication.run_record.recorded_binding_set_fingerprint() !=
                        previous_run.recorded_binding_set_fingerprint() ||
                    publication.run_record.invocation() != previous_run.invocation() ||
                    publication.run_record.event_sequence() !=
                        previous_run.event_sequence() + publication.events.size() ||
                    publication.run_record.effect_sequence() !=
                        previous_run.effect_sequence() + publication.effects.size() ||
                    (!publication.events.empty() &&
                     publication.events.front().sequence != previous_run.event_sequence() + 1) ||
                    (!publication.effects.empty() && publication.effects.front().sequence() !=
                                                         previous_run.effect_sequence() + 1)) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            }

            if (!exists) {
                Statement insert(
                    impl_->db,
                    "INSERT INTO neograph_harness_runs "
                    "(run_id, artifact_id, revision_digest, protocol_version, profile, status, "
                    "source_run_id, source_checkpoint_id, owner_scope, bundle_id, "
                    "program_version_id, program_run_id, journal_head, "
                    "program_publication_json, record_json, updated_at_ms) "
                    "VALUES (?, ?, ?, 'program-v1', ?, ?, '', '', ?, ?, ?, ?, ?, ?, ?, ?)");
                insert.bind_text(1, storage_run_id);
                insert.bind_text(2, artifact_.artifact_id());
                insert.bind_text(3, artifact_.version().id());
                insert.bind_text(4, artifact_.version().admission_profile().fingerprint());
                insert.bind_text(
                    5,
                    std::string(program::to_string(publication.run_record.continuation().state)));
                insert.bind_text(6, std::string(owner_scope));
                insert.bind_text(7, artifact_.bundle().id());
                insert.bind_text(8, artifact_.version().id());
                insert.bind_text(9, publication.run_record.id());
                insert.bind_text(10, publication.run_record.journal_head());
                insert.bind_text(11, publication_bytes);
                insert.bind_text(12, serialized_wrapper);
                insert.bind_int64(13, publication.run_record.updated_at_ms());
                if (insert.step() != SQLITE_DONE) {
                    throw_sqlite_error(impl_->db, "Program run insert failed");
                }
            } else {
                Statement update(
                    impl_->db,
                    "UPDATE neograph_harness_runs SET status=?, program_run_id=?, "
                    "journal_head=?, program_publication_json=?, record_json=?, updated_at_ms=? "
                    "WHERE run_id=? AND owner_scope=? AND artifact_id=? AND bundle_id=? "
                    "AND program_version_id=? AND program_run_id=? AND journal_head=?");
                update.bind_text(
                    1,
                    std::string(program::to_string(publication.run_record.continuation().state)));
                update.bind_text(2, publication.run_record.id());
                update.bind_text(3, publication.run_record.journal_head());
                update.bind_text(4, publication_bytes);
                update.bind_text(5, serialized_wrapper);
                update.bind_int64(6, publication.run_record.updated_at_ms());
                update.bind_text(7, storage_run_id);
                update.bind_text(8, std::string(owner_scope));
                update.bind_text(9, artifact_.artifact_id());
                update.bind_text(10, artifact_.bundle().id());
                update.bind_text(11, artifact_.version().id());
                update.bind_text(12, current.text(4));
                update.bind_text(13, std::string(expected_journal_head));
                if (update.step() != SQLITE_DONE) {
                    throw_sqlite_error(impl_->db, "Program run update failed");
                }
                if (sqlite3_changes(impl_->db) != 1) {
                    impl_->exec("ROLLBACK;");
                    return program::ProgramTransitionPublishResult::Conflict;
                }
            }
            if (publication.run_lineage) {
                if (current_lineage) {
                    Statement update_lineage(
                        impl_->db,
                        "UPDATE neograph_harness_program_lineage_heads "
                        "SET head_id=?, record_json=? WHERE owner_scope=? AND lineage_id=?");
                    update_lineage.bind_text(1, publication.run_lineage->id());
                    update_lineage.bind_text(2, publication.run_lineage->serialize_canonical());
                    update_lineage.bind_text(3, std::string(owner_scope));
                    update_lineage.bind_text(4, publication.run_lineage->lineage_id());
                    if (update_lineage.step() != SQLITE_DONE || sqlite3_changes(impl_->db) != 1)
                        throw_sqlite_error(impl_->db, "Program lineage head update failed");
                } else {
                    Statement insert_lineage(
                        impl_->db,
                        "INSERT INTO neograph_harness_program_lineage_heads "
                        "(owner_scope, lineage_id, head_id, record_json) VALUES(?, ?, ?, ?)");
                    insert_lineage.bind_text(1, std::string(owner_scope));
                    insert_lineage.bind_text(2, publication.run_lineage->lineage_id());
                    insert_lineage.bind_text(3, publication.run_lineage->id());
                    insert_lineage.bind_text(4, publication.run_lineage->serialize_canonical());
                    if (insert_lineage.step() != SQLITE_DONE)
                        throw_sqlite_error(impl_->db, "Program lineage head insert failed");
                }
                Statement insert_history(
                    impl_->db,
                    "INSERT INTO neograph_harness_program_lineage_history "
                    "(owner_scope, lineage_id, head_id, record_json) VALUES(?, ?, ?, ?)");
                insert_history.bind_text(1, std::string(owner_scope));
                insert_history.bind_text(2, publication.run_lineage->lineage_id());
                insert_history.bind_text(3, publication.run_lineage->id());
                insert_history.bind_text(4, publication.run_lineage->serialize_canonical());
                if (insert_history.step() != SQLITE_DONE)
                    throw_sqlite_error(impl_->db, "Program lineage history insert failed");
                if (publication.run_generation) {
                    Statement insert_generation(
                        impl_->db,
                        "INSERT INTO neograph_harness_program_generations "
                        "(owner_scope, lineage_id, generation, generation_id, record_json) "
                        "VALUES(?, ?, ?, ?, ?)");
                    insert_generation.bind_text(1, std::string(owner_scope));
                    insert_generation.bind_text(2, publication.run_lineage->lineage_id());
                    insert_generation.bind_int64(
                        3, static_cast<std::int64_t>(publication.run_generation->generation()));
                    insert_generation.bind_text(4, publication.run_generation->id());
                    insert_generation.bind_text(5,
                                                publication.run_generation->serialize_canonical());
                    if (insert_generation.step() != SQLITE_DONE)
                        throw_sqlite_error(impl_->db, "Program generation insert failed");
                    Statement insert_generation_publication(
                        impl_->db,
                        "INSERT INTO neograph_harness_program_generation_publications "
                        "(owner_scope, lineage_id, generation, generation_id, publication_json) "
                        "VALUES(?, ?, ?, ?, ?)");
                    insert_generation_publication.bind_text(1, std::string(owner_scope));
                    insert_generation_publication.bind_text(
                        2, publication.run_lineage->lineage_id());
                    insert_generation_publication.bind_int64(
                        3, static_cast<std::int64_t>(publication.run_generation->generation()));
                    insert_generation_publication.bind_text(
                        4, publication.run_generation->id());
                    insert_generation_publication.bind_text(5, publication_bytes);
                    if (insert_generation_publication.step() != SQLITE_DONE) {
                        throw_sqlite_error(impl_->db,
                                           "Program generation publication insert failed");
                    }
                }
                if (!associated_lineage_id) {
                    Statement insert_association(
                        impl_->db,
                        "INSERT INTO neograph_harness_program_lineage_runs "
                        "(owner_scope, program_run_id, lineage_id) VALUES(?, ?, ?)");
                    insert_association.bind_text(1, std::string(owner_scope));
                    insert_association.bind_text(2, run_id);
                    insert_association.bind_text(3, publication.run_lineage->lineage_id());
                    if (insert_association.step() != SQLITE_DONE)
                        throw_sqlite_error(impl_->db, "Program lineage association insert failed");
                }
            }
            if (publication.fork_source_lineage) {
                Statement update_source_lineage(
                    impl_->db,
                    "UPDATE neograph_harness_program_lineage_heads "
                    "SET head_id=?, record_json=? WHERE owner_scope=? AND lineage_id=?");
                update_source_lineage.bind_text(1, publication.fork_source_lineage->id());
                update_source_lineage.bind_text(
                    2, publication.fork_source_lineage->serialize_canonical());
                update_source_lineage.bind_text(3, std::string(owner_scope));
                update_source_lineage.bind_text(
                    4, publication.fork_source_lineage->lineage_id());
                if (update_source_lineage.step() != SQLITE_DONE ||
                    sqlite3_changes(impl_->db) != 1) {
                    throw_sqlite_error(impl_->db, "Program fork source lineage update failed");
                }
                Statement insert_source_history(
                    impl_->db,
                    "INSERT INTO neograph_harness_program_lineage_history "
                    "(owner_scope, lineage_id, head_id, record_json) VALUES(?, ?, ?, ?)");
                insert_source_history.bind_text(1, std::string(owner_scope));
                insert_source_history.bind_text(
                    2, publication.fork_source_lineage->lineage_id());
                insert_source_history.bind_text(3, publication.fork_source_lineage->id());
                insert_source_history.bind_text(
                    4, publication.fork_source_lineage->serialize_canonical());
                if (insert_source_history.step() != SQLITE_DONE)
                    throw_sqlite_error(impl_->db, "Program fork source history insert failed");
            }
            if (publication.recorded_replay_source_lineage) {
                const auto& debit = *publication.recorded_replay_source_lineage;
                Statement update_source_lineage(
                    impl_->db, "UPDATE neograph_harness_program_lineage_heads "
                               "SET head_id=?, record_json=? WHERE owner_scope=? AND lineage_id=? AND head_id=?");
                update_source_lineage.bind_text(1, debit.id());
                update_source_lineage.bind_text(2, debit.serialize_canonical());
                update_source_lineage.bind_text(3, std::string(owner_scope));
                update_source_lineage.bind_text(4, debit.lineage_id());
                update_source_lineage.bind_text(5, publication.recorded_replay_source->lineage_head_id);
                if (update_source_lineage.step() != SQLITE_DONE || sqlite3_changes(impl_->db) != 1)
                    throw_sqlite_error(impl_->db, "Recorded replay source lineage CAS failed");
                Statement insert_source_history(
                    impl_->db, "INSERT INTO neograph_harness_program_lineage_history "
                               "(owner_scope, lineage_id, head_id, record_json) VALUES(?, ?, ?, ?)");
                insert_source_history.bind_text(1, std::string(owner_scope));
                insert_source_history.bind_text(2, debit.lineage_id());
                insert_source_history.bind_text(3, debit.id());
                insert_source_history.bind_text(4, debit.serialize_canonical());
                if (insert_source_history.step() != SQLITE_DONE)
                    throw_sqlite_error(impl_->db, "Recorded replay source lineage history insert failed");
            }
            apply_relation_writes_locked(relation_plan.relation_row, relation_plan.relation_head,
                                         relation_plan.closed_relation_head);
            maybe_fail(SqliteHarnessProgramFaultPoint::AfterRunWrite);

            insert_journal(storage_run_id, owner_scope, publication.journal_record);
            maybe_fail(SqliteHarnessProgramFaultPoint::AfterJournalWrite);
            for (const auto& event : publication.events) {
                insert_event(storage_run_id, owner_scope, event);
            }
            maybe_fail(SqliteHarnessProgramFaultPoint::AfterEventWrite);
            for (const auto& effect : publication.effects) {
                insert_effect(storage_run_id, owner_scope, effect);
            }
            maybe_fail(SqliteHarnessProgramFaultPoint::AfterEffectWrite);
            if (publication.context_publication) {
                insert_context_publication(storage_run_id, owner_scope,
                                           *publication.context_publication);
            }
            for (const auto& entry : publication.hook_outbox_entries)
                insert_hook_outbox_entry(storage_run_id, owner_scope, entry);
            maybe_fail(SqliteHarnessProgramFaultPoint::AfterHookWrite);
            maybe_fail(SqliteHarnessProgramFaultPoint::AfterContextWrite);
            for (const auto& command : publication.commands) {
                insert_javascript_command(storage_run_id, owner_scope, command);
            }
            if (safe_point_capsule) {
                Statement insert_capsule(
                    impl_->db,
                    "INSERT INTO neograph_harness_program_graph_migration_capsules "
                    "(owner_scope, source_run_id, source_lineage_head_id, capsule_id, "
                    "capsule_json) VALUES(?, ?, ?, ?, ?)");
                insert_capsule.bind_text(1, safe_point_capsule->owner_scope());
                insert_capsule.bind_text(2, safe_point_capsule->source_run_id());
                insert_capsule.bind_text(3, safe_point_capsule->source_lineage_head_id());
                insert_capsule.bind_text(4, safe_point_capsule->id());
                insert_capsule.bind_text(5, safe_point_capsule->serialize_canonical());
                if (insert_capsule.step() != SQLITE_DONE) {
                    throw_sqlite_error(impl_->db,
                                       "Program graph migration capsule insert failed");
                }
            }
            if (next_lease) {
                Statement insert_lease(
                    impl_->db,
                    "INSERT INTO neograph_harness_program_execution_leases "
                    "(owner_scope, program_run_id, lease_id, lease_json) VALUES(?, ?, ?, ?) "
                    "ON CONFLICT(owner_scope, program_run_id) DO UPDATE SET "
                    "lease_id=excluded.lease_id, lease_json=excluded.lease_json");
                insert_lease.bind_text(1, next_lease->owner_scope());
                insert_lease.bind_text(2, next_lease->run_id());
                insert_lease.bind_text(3, next_lease->id());
                insert_lease.bind_text(4, next_lease->serialize_canonical());
                if (insert_lease.step() != SQLITE_DONE) {
                    throw_sqlite_error(impl_->db, "Program execution lease insert failed");
                }
            } else if (expected_lease) {
                Statement delete_lease(
                    impl_->db,
                    "DELETE FROM neograph_harness_program_execution_leases "
                    "WHERE owner_scope=? AND program_run_id=? AND lease_id=?");
                delete_lease.bind_text(1, expected_lease->owner_scope());
                delete_lease.bind_text(2, expected_lease->run_id());
                delete_lease.bind_text(3, expected_lease->id());
                if (delete_lease.step() != SQLITE_DONE || sqlite3_changes(impl_->db) != 1) {
                    throw_sqlite_error(impl_->db, "Program execution lease delete failed");
                }
            }
            maybe_fail(SqliteHarnessProgramFaultPoint::BeforeCommit);
            impl_->exec("COMMIT;");
            return program::ProgramTransitionPublishResult::Published;
        } catch (...) {
            try {
                impl_->exec("ROLLBACK;");
            } catch (...) {}
            throw;
        }
    }

private:
    std::optional<program::ProgramChildRelationHead> load_relation_head_locked(
        std::string_view owner_scope, std::string_view parent_run_id) const {
        return impl_->load_relation_head_locked(owner_scope, parent_run_id);
    }

    std::optional<program::ProgramChildRelation> load_relation_row_locked(
        std::string_view owner_scope,
        std::string_view parent_run_id,
        std::string_view child_run_id) const {
        return impl_->load_relation_row_locked(owner_scope, parent_run_id, child_run_id);
    }

    void write_relation_head_locked(const program::ProgramChildRelationHead& head) {
        impl_->write_relation_head(head);
    }

    void write_relation_row_locked(const program::ProgramChildRelation& row) { impl_->write_relation_row(row); }

    // The writes a relation plan names, in the transaction that validated it: the head first, which the rows reference.
    void apply_relation_writes_locked(const std::optional<program::ProgramChildRelation>&     row,
                                      const std::optional<program::ProgramChildRelationHead>& head,
                                      const std::optional<program::ProgramChildRelationHead>& closed_head) {
        if (row && head) {
            write_relation_head_locked(*head);
            write_relation_row_locked(*row);
        }
        if (closed_head) write_relation_head_locked(*closed_head);
    }

    struct V2SeedLoadResult {
        enum class Kind { Absent, Stale, Conflict, Found } kind = Kind::Absent;
        std::optional<program::detail::memory_v3::CurrentRun> current;
        std::optional<program::ProgramResult>                 v2_head_terminal_result;
    };

    V2SeedLoadResult load_v2_current_run_for_seeding_locked(std::string_view owner_scope,
                                                            std::string_view run_id,
                                                            std::uint64_t    expected_fence) const {
        auto pair = impl_->latest_with_wrapper_v2_locked(owner_scope, run_id);
        if (!pair) {
            Statement exists_stmt(impl_->db,
                                  "SELECT 1 FROM neograph_harness_runs WHERE run_id=?");
            exists_stmt.bind_text(1, program_storage_run_id(owner_scope, run_id));
            const int rc = exists_stmt.step();
            if (rc == SQLITE_ROW) {
                return V2SeedLoadResult{V2SeedLoadResult::Kind::Conflict};
            }
            if (rc != SQLITE_DONE) {
                throw_sqlite_error(impl_->db, "Program run presence check failed");
            }
            return V2SeedLoadResult{V2SeedLoadResult::Kind::Absent};
        }
        auto& wrapper = pair->first;
        auto& journal = pair->second;
        if (wrapper.owner_scope() != owner_scope ||
            wrapper.artifact_id() != artifact_.artifact_id() ||
            wrapper.run_record().bundle_id() != artifact_.bundle().id() ||
            wrapper.run_record().program_version_id() != artifact_.version().id()) {
            return V2SeedLoadResult{V2SeedLoadResult::Kind::Conflict};
        }
        wrapper.validate_artifact(artifact_);
        if (program::detail::transition::writer_fence_is_below_stored(
                expected_fence, wrapper.run_record().continuation().fence)) {
            return V2SeedLoadResult{V2SeedLoadResult::Kind::Stale};
        }
        Statement pub_stmt(impl_->db,
                           "SELECT program_publication_json FROM neograph_harness_runs "
                           "WHERE owner_scope=? AND run_id=? AND program_run_id<>''");
        pub_stmt.bind_text(1, std::string(owner_scope));
        pub_stmt.bind_text(2, program_storage_run_id(owner_scope, run_id));
        const int rc = pub_stmt.step();
        if (rc != SQLITE_ROW) {
            if (rc != SQLITE_DONE) {
                throw_sqlite_error(impl_->db, "Program publication read failed");
            }
            throw std::invalid_argument("Stored Program publication is missing");
        }
        const std::string raw_pub_json = pub_stmt.text(0);
        const auto        parsed_pub   = program::ProgramTransitionPublication::parse(raw_pub_json);
        if (parsed_pub.serialize_canonical() != raw_pub_json) {
            throw std::invalid_argument("Stored Program publication is corrupt");
        }
        std::string last_pub_bytes =
            (parsed_pub.journal_record.id == journal.id) ? raw_pub_json : std::string{};
        auto       lease           = impl_->execution_lease_v2_locked(owner_scope, run_id);
        const auto terminal_result = wrapper.run_record().terminal_result();
        return V2SeedLoadResult{
            V2SeedLoadResult::Kind::Found,
            program::detail::memory_v3::CurrentRun{
                wrapper.run_record(),
                std::move(journal),
                parsed_pub.migration_plan,
                std::move(last_pub_bytes),
                std::move(lease)},
            terminal_result};
    }

    bool verify_v3_run_alias_locked(std::string_view                 owner_scope,
                                    std::string_view                 run_id,
                                    const program::ProgramRunRecord& current_run) const {
        Statement query(impl_->db,
                        "SELECT owner_scope, artifact_id, bundle_id, program_version_id, record_json "
                        "FROM neograph_harness_runs WHERE run_id=?");
        query.bind_text(1, program_storage_run_id(owner_scope, run_id));
        const int rc = query.step();
        if (rc == SQLITE_DONE) {
            throw std::invalid_argument("Stored v3 Program run alias is missing");
        }
        if (rc != SQLITE_ROW) {
            throw_sqlite_error(impl_->db, "Stored v3 Program run alias read failed");
        }
        const auto row_owner    = query.text(0);
        const auto row_artifact = query.text(1);
        const auto row_bundle   = query.text(2);
        const auto row_version  = query.text(3);
        const auto stored_json  = parse_own_json(query.text(4));
        const auto stored_art   = load_artifact_locked(row_artifact);
        if (!stored_art) {
            throw std::invalid_argument("Stored Program run artifact is missing");
        }
        if (!stored_json.is_object() || !stored_json.contains("projection") ||
            !stored_json.at("projection").is_object()) {
            throw std::invalid_argument("Stored v3 Program run alias projection is corrupt");
        }
        if ((stored_json.contains("artifact_id") &&
             (!stored_json.at("artifact_id").is_string() ||
              stored_json.at("artifact_id").get<std::string>() != row_artifact)) ||
            (stored_json.contains("owner_scope") &&
             (!stored_json.at("owner_scope").is_string() ||
              stored_json.at("owner_scope").get<std::string>() != row_owner)) ||
            (stored_json.contains("run_id") &&
             (!stored_json.at("run_id").is_string() ||
              stored_json.at("run_id").get<std::string>() != run_id))) {
            throw std::invalid_argument("Stored v3 Program run alias JSON is corrupt");
        }
        if (row_owner != owner_scope || current_run.run_id() != run_id ||
            current_run.owner_scope() != owner_scope ||
            stored_art->artifact_id() != row_artifact ||
            stored_art->owner_scope() != row_owner ||
            current_run.bundle_id() != row_bundle ||
            current_run.program_version_id() != row_version ||
            current_run.bundle_id() != stored_art->bundle().id() ||
            current_run.program_version_id() != stored_art->version().id()) {
            throw std::invalid_argument("Stored Program run alias does not match SQLite binding");
        }
        auto wrapper = HarnessProgramRunRecord::create(*stored_art, current_run,
                                                       stored_json.at("projection"));
        wrapper.validate_artifact(*stored_art);
        if (row_artifact != artifact_.artifact_id() ||
            current_run.bundle_id() != artifact_.bundle().id() ||
            current_run.program_version_id() != artifact_.version().id()) {
            return false;
        }
        if (stored_json.at("projection") != artifact_.projection()) {
            throw std::invalid_argument("Stored v3 Program run alias projection does not match artifact");
        }
        return true;
    }

    void upsert_v3_run_alias_locked(std::string_view                 owner_scope,
                                    std::string_view                 run_id,
                                    const program::ProgramRunRecord& run_record,
                                    bool                             is_new_run) {
        const auto storage_run_id = program_storage_run_id(owner_scope, run_id);
        const auto status_text    = std::string(program::to_string(run_record.continuation().state));
        if (is_new_run) {
            const json alias_json{{"artifact_id", artifact_.artifact_id()},
                                  {"owner_scope", std::string(owner_scope)},
                                  {"run_id", std::string(run_id)},
                                  {"projection", artifact_.projection()}};
            Statement insert(
                impl_->db,
                "INSERT INTO neograph_harness_runs "
                "(run_id, artifact_id, revision_digest, protocol_version, profile, status, "
                "source_run_id, source_checkpoint_id, owner_scope, bundle_id, "
                "program_version_id, program_run_id, journal_head, "
                "program_publication_json, record_json, updated_at_ms) "
                "VALUES (?, ?, ?, 'program-v1', ?, ?, '', '', ?, ?, ?, '', '', '', ?, ?)");
            insert.bind_text(1, storage_run_id);
            insert.bind_text(2, artifact_.artifact_id());
            insert.bind_text(3, artifact_.version().id());
            insert.bind_text(4, artifact_.version().admission_profile().fingerprint());
            insert.bind_text(5, status_text);
            insert.bind_text(6, std::string(owner_scope));
            insert.bind_text(7, artifact_.bundle().id());
            insert.bind_text(8, artifact_.version().id());
            insert.bind_text(9, alias_json.dump());
            insert.bind_int64(10, run_record.updated_at_ms());
            if (insert.step() != SQLITE_DONE) {
                throw_sqlite_error(impl_->db, "Program v3 run alias insert failed");
            }
        } else {
            Statement update(
                impl_->db,
                "UPDATE neograph_harness_runs SET status=?, updated_at_ms=? "
                "WHERE run_id=? AND owner_scope=? AND artifact_id=? AND bundle_id=? "
                "AND program_version_id=?");
            update.bind_text(1, status_text);
            update.bind_int64(2, run_record.updated_at_ms());
            update.bind_text(3, storage_run_id);
            update.bind_text(4, std::string(owner_scope));
            update.bind_text(5, artifact_.artifact_id());
            update.bind_text(6, artifact_.bundle().id());
            update.bind_text(7, artifact_.version().id());
            if (update.step() != SQLITE_DONE) {
                throw_sqlite_error(impl_->db, "Program v3 run alias update failed");
            }
            if (sqlite3_changes(impl_->db) != 1) {
                throw std::invalid_argument("Stored v3 Program run alias is missing or mismatched");
            }
        }
    }

    void verify_source_runs_for_publication_locked(
        std::string_view                           owner_scope,
        const program::ProgramTransitionPublication& publication,
        program::detail::transition::TransitionReads& mixed_reads) const {
        const auto require_source_alias = [&](std::string_view source_run_id, const char* label) {
            if (!impl_->resolve_program_run_locked(owner_scope, source_run_id, false)) {
                throw std::invalid_argument(std::string("Stored Program ") + label +
                                            " run alias is missing");
            }
        };
        if (publication.run_lineage && publication.run_generation &&
            publication.run_generation->generation() > 1) {
            const auto current_lin = mixed_reads.lineage_head(
                publication.run_lineage->lineage_id(),
                program::detail::transition::TransitionReads::Lock::None);
            if (!current_lin) {
                throw std::invalid_argument("Stored Program predecessor lineage is missing");
            }
            const auto prev_gen = mixed_reads.generation(
                current_lin->lineage_id(), current_lin->active_generation());
            if (!prev_gen) {
                throw std::invalid_argument("Stored Program predecessor generation is missing");
            }
            require_source_alias(prev_gen->run_id(), "predecessor");
        }
        if (publication.fork_source_lineage) {
            const auto src_lin = mixed_reads.lineage_head(
                publication.fork_source_lineage->lineage_id(),
                program::detail::transition::TransitionReads::Lock::None);
            if (!src_lin) {
                throw std::invalid_argument("Stored Program fork source lineage is missing");
            }
            const auto src_gen =
                mixed_reads.generation(src_lin->lineage_id(), src_lin->active_generation());
            if (!src_gen) {
                throw std::invalid_argument("Stored Program fork source generation is missing");
            }
            require_source_alias(src_gen->run_id(), "fork source");
        }
        if (publication.recorded_replay_source) {
            require_source_alias(publication.recorded_replay_source->run_id,
                                 "recorded replay source");
        }
    }

    program::detail::sqlite_v3::SqliteCommitResult commit_harness_v3_stage_locked(
        program::detail::sqlite_v3::SqlTransactionGuard&  tx,
        program::detail::sqlite_v3::SqliteStage&          stage,
        const program::detail::memory_v3::WritePlan&      write_plan,
        const program::detail::memory_v3::V3LayoutSource* seeded_layout) {
        program::detail::memory_v3::apply_v3_write_plan(stage, write_plan);
        program::detail::sqlite_v3::SqliteWriteOptions options;
        options.manage_transaction       = false;
        options.raise_store_write_format = !impl_->store_header_is_v3;
        options.seeded_layout            = seeded_layout;
        options.sql                      = impl_->v3_sql;
        options.rollback_transaction     = [&] { tx.rollback(); };
        options.on_step = [&](program::detail::sqlite_v3::SqliteWriteStep step) {
            if (step != program::detail::sqlite_v3::SqliteWriteStep::BeforeCommit) {
                impl_->maybe_fail_locked(harness_fault_point_for_write_step(step));
            }
        };
        return program::detail::sqlite_v3::commit_sqlite_stage(impl_->db, stage, options);
    }

    class HarnessV2TransitionReads final : public program::detail::transition::TransitionReads {
    public:
        HarnessV2TransitionReads(const SqliteHarnessRecordStore::Impl& impl,
                                 std::string_view                      owner_scope) noexcept
            : impl_(impl), owner_scope_(owner_scope) {}

        std::optional<program::GraphMigrationCapsule> graph_migration_capsule(
            std::string_view run_id, std::string_view lineage_head_id) override {
            return impl_.graph_migration_capsule_v2_locked(owner_scope_, run_id, lineage_head_id);
        }
        bool effect_id_published(std::string_view run_id, std::string_view effect_id) override {
            const auto effects = impl_.effects_v2_locked(owner_scope_, run_id, 0);
            return std::any_of(effects.begin(), effects.end(), [&](const auto& entry) {
                return entry.effect().effect_id() == effect_id;
            });
        }
        program::detail::transition::Borrowed<
            std::vector<program::ProgramJavaScriptCommandJournalEntry>>
        command_log(std::string_view run_id) override {
            return program::detail::transition::Borrowed<
                std::vector<program::ProgramJavaScriptCommandJournalEntry>>(
                impl_.javascript_commands_v2_locked(owner_scope_, run_id, 0));
        }
        std::optional<program::ProgramJavaScriptCommandJournalEntry> latest_command(
            std::string_view run_id) override {
            const auto cmds = impl_.javascript_commands_v2_locked(owner_scope_, run_id, 0);
            if (cmds.empty()) return std::nullopt;
            return cmds.back();
        }
        std::optional<program::ProgramRunRecord> run_record(std::string_view run_id,
                                                            Lock) override {
            return impl_.run_v2_locked(owner_scope_, run_id);
        }
        std::optional<program::ProgramRunLineage> lineage_head(std::string_view lineage_id,
                                                               Lock) override {
            return impl_.lineage_v2_locked(owner_scope_, lineage_id);
        }
        std::optional<program::ProgramRunGeneration> generation(std::string_view lineage_id,
                                                                std::uint64_t    ordinal) override {
            if (ordinal == 0 || ordinal > static_cast<std::uint64_t>(INT64_MAX)) {
                return std::nullopt;
            }
            return impl_.generation_v2_locked(owner_scope_, lineage_id, ordinal);
        }
        std::optional<std::string> run_lineage_id(std::string_view run_id) override {
            return impl_.run_lineage_id_v2_locked(owner_scope_, run_id);
        }
        program::detail::transition::Borrowed<std::vector<program::ProgramContextPublication>>
        context_history(std::string_view run_id) override {
            return program::detail::transition::Borrowed<
                std::vector<program::ProgramContextPublication>>(
                impl_.context_publications_v2_locked(owner_scope_, run_id, 0));
        }
        bool context_history_is_intact(
            const std::vector<program::ProgramContextPublication>& history) override {
            return program::detail::transition::context_chain_is_intact(history);
        }
        program::detail::transition::Borrowed<std::vector<program::ProgramChildSynthesisRecord>>
        synthesis_heads(std::string_view run_id) override {
            return program::detail::transition::Borrowed<
                std::vector<program::ProgramChildSynthesisRecord>>(
                impl_.child_syntheses_v2_locked(owner_scope_, run_id));
        }
        program::detail::transition::Borrowed<std::vector<HookOutboxEntry>> hook_heads(
            std::string_view run_id, const program::ProgramRunRecord&) override {
            return program::detail::transition::Borrowed<std::vector<HookOutboxEntry>>(
                impl_.hook_outbox_entries_v2_locked(owner_scope_, run_id));
        }
        std::optional<program::ProgramJournalRecord> journal_record(std::string_view run_id,
                                                                    Lock) override {
            return impl_.latest_v2_locked(owner_scope_, run_id);
        }
        std::optional<program::ProgramChildRelationHead> relation_head(
            std::string_view parent_run_id, Lock) override {
            return impl_.child_relation_head_v2_locked(owner_scope_, parent_run_id);
        }
        std::optional<program::ProgramChildRelation> relation_row(
            std::string_view parent_run_id, std::string_view child_run_id, Lock) override {
            return impl_.child_relation_v2_locked(owner_scope_, parent_run_id, child_run_id);
        }

    private:
        const SqliteHarnessRecordStore::Impl& impl_;
        std::string_view                      owner_scope_;
    };

    // The part of the read set the relation planner uses; the other reads are not reachable from it.
    class RelationReads final : public program::detail::transition::TransitionReads {
    public:
        RelationReads(const SqliteHarnessProgramTransitionStore& store, std::string_view owner_scope)
            : store_(store), owner_scope_(owner_scope) {}

        std::optional<program::GraphMigrationCapsule> graph_migration_capsule(
            std::string_view, std::string_view) override { unsupported(); }
        bool effect_id_published(std::string_view, std::string_view) override { unsupported(); }
        program::detail::transition::Borrowed<std::vector<program::ProgramJavaScriptCommandJournalEntry>>
        command_log(std::string_view) override { unsupported(); }
        std::optional<program::ProgramJavaScriptCommandJournalEntry> latest_command(
            std::string_view) override { unsupported(); }
        std::optional<program::ProgramRunRecord> run_record(std::string_view run_id, Lock) override {
            auto wrapper = store_.load_wrapper_locked(owner_scope_, run_id);
            if (!wrapper) return std::nullopt;
            return wrapper->run_record();
        }
        std::optional<program::ProgramRunLineage> lineage_head(std::string_view lineage_id,
                                                               Lock) override {
            Statement query(store_.impl_->db,
                            "SELECT head_id, record_json FROM neograph_harness_program_lineage_heads "
                            "WHERE owner_scope=? AND lineage_id=?");
            query.bind_text(1, std::string(owner_scope_));
            query.bind_text(2, std::string(lineage_id));
            const auto result = query.step();
            if (result == SQLITE_DONE) return std::nullopt;
            if (result != SQLITE_ROW)
                throw_sqlite_error(store_.impl_->db, "Program lineage head read failed");
            auto lineage = program::ProgramRunLineage::parse(query.text(1));
            if (lineage.id() != query.text(0) || lineage.owner_scope() != owner_scope_ ||
                lineage.lineage_id() != lineage_id)
                throw std::invalid_argument("Stored Program lineage head binding is corrupt");
            return lineage;
        }
        std::optional<program::ProgramRunGeneration> generation(std::string_view lineage_id,
                                                                std::uint64_t    ordinal) override {
            if (ordinal == 0 || ordinal > static_cast<std::uint64_t>(INT64_MAX)) {
                return std::nullopt;
            }
            Statement query(store_.impl_->db,
                            "SELECT generation_id, record_json FROM neograph_harness_program_generations "
                            "WHERE owner_scope=? AND lineage_id=? AND generation=?");
            query.bind_text(1, std::string(owner_scope_));
            query.bind_text(2, std::string(lineage_id));
            query.bind_int64(3, static_cast<std::int64_t>(ordinal));
            const auto result = query.step();
            if (result == SQLITE_DONE) return std::nullopt;
            if (result != SQLITE_ROW)
                throw_sqlite_error(store_.impl_->db, "Program generation read failed");
            auto generation = program::ProgramRunGeneration::parse(query.text(1));
            if (generation.id() != query.text(0) || generation.owner_scope() != owner_scope_ ||
                generation.lineage_id() != lineage_id || generation.generation() != ordinal)
                throw std::invalid_argument("Stored Program generation binding is corrupt");
            return generation;
        }
        std::optional<std::string> run_lineage_id(std::string_view) override { unsupported(); }
        program::detail::transition::Borrowed<std::vector<program::ProgramContextPublication>>
        context_history(std::string_view) override { unsupported(); }
        program::detail::transition::Borrowed<std::vector<program::ProgramChildSynthesisRecord>>
        synthesis_heads(std::string_view) override { unsupported(); }
        program::detail::transition::Borrowed<std::vector<neograph::HookOutboxEntry>> hook_heads(
            std::string_view, const program::ProgramRunRecord&) override { unsupported(); }
        std::optional<program::ProgramJournalRecord> journal_record(std::string_view run_id,
                                                                    Lock) override {
            Statement query(store_.impl_->db,
                            "SELECT record_json FROM neograph_harness_program_journal "
                            "WHERE run_id=? ORDER BY sequence DESC LIMIT 1");
            query.bind_text(1, program_storage_run_id(owner_scope_, run_id));
            const auto result = query.step();
            if (result == SQLITE_DONE) return std::nullopt;
            if (result != SQLITE_ROW)
                throw_sqlite_error(store_.impl_->db, "Program journal read failed");
            return program::ProgramJournalRecord::parse(query.text(0));
        }
        std::optional<program::ProgramChildRelationHead> relation_head(std::string_view parent_run_id,
                                                                       Lock) override {
            return store_.load_relation_head_locked(owner_scope_, parent_run_id);
        }
        std::optional<program::ProgramChildRelation> relation_row(std::string_view parent_run_id,
                                                                  std::string_view child_run_id,
                                                                  Lock) override {
            return store_.load_relation_row_locked(owner_scope_, parent_run_id, child_run_id);
        }

    private:
        [[noreturn]] static void unsupported() {
            throw std::logic_error("Harness relation reads do not serve this read");
        }
        const SqliteHarnessProgramTransitionStore& store_;
        std::string_view                           owner_scope_;
    };

    // One standalone relation write: a transaction that plans from the stored state and writes what the plan names.
    template <typename PlanWrite>
    program::ProgramChildRelationOutcome run_relation_write(std::string_view owner_scope,
                                                            std::string_view parent_run_id,
                                                            std::string_view child_run_id,
                                                            std::uint64_t    terminal_generation,
                                                            PlanWrite&&      plan_write) {
        if (owner_scope.empty() || parent_run_id.empty())
            return program::ProgramChildRelationOutcome{program::ProgramChildRelationStatus::Refused,
                                                        program::ProgramChildRelationRefusal::Invalid,
                                                        std::nullopt, std::nullopt};
        const auto lock = impl_->enter();
        if (impl_->write_format == program::detail::sqlite_v3::schema::kV3WriteFormat) {
            CodecProfileRollbackGuard                       state_guard(*impl_->v3_codec);
            program::detail::sqlite_v3::SqlTransactionGuard tx(impl_->db, true);
            maybe_fail(SqliteHarnessProgramFaultPoint::AfterBegin);
            std::unique_ptr<program::detail::sqlite_v3::SqliteLayoutSource>         base_source;
            std::unique_ptr<program::detail::sqlite_v3::SeededSqliteV3LayoutSource> write_source;
            const auto evaluate_relation = [&]() {
                write_source.reset();
                base_source = std::make_unique<program::detail::sqlite_v3::SqliteLayoutSource>(
                    impl_->db, 1, impl_->v3_sql);
                write_source =
                    std::make_unique<program::detail::sqlite_v3::SeededSqliteV3LayoutSource>(
                        impl_->db, *base_source, owner_scope, 1, /*cache_segments=*/true,
                        /*empty_v2_cache=*/nullptr);
                impl_->v3_codec->reload_profiles();
                (void)program::detail::sqlite_v3::route_run_stream(
                    impl_->db, *write_source, owner_scope, parent_run_id, nullptr, std::nullopt,
                    impl_->v3_sql);
                const auto rel_layout = program::detail::sqlite_v3::route_relation_stream(
                    impl_->db, *write_source, owner_scope, parent_run_id, nullptr, std::nullopt,
                    impl_->v3_sql);
                (void)program::detail::sqlite_v3::route_lineage_stream(
                    impl_->db, *write_source, owner_scope,
                    program::program_run_lineage_id(owner_scope, parent_run_id), nullptr,
                    std::nullopt, impl_->v3_sql);
                if (!child_run_id.empty()) {
                    (void)program::detail::sqlite_v3::route_run_stream(
                        impl_->db, *write_source, owner_scope, child_run_id, nullptr,
                        std::nullopt, impl_->v3_sql);
                    if (terminal_generation != 0) {
                        (void)program::detail::sqlite_v3::route_lineage_stream(
                            impl_->db, *write_source, owner_scope,
                            program::program_run_lineage_id(owner_scope, child_run_id), nullptr,
                            std::nullopt, impl_->v3_sql);
                    }
                }
                HarnessV2TransitionReads v2_reads(*impl_, owner_scope);
                program::detail::sqlite_v3::SqliteMixedReads mixed_reads(
                    impl_->db, owner_scope, v2_reads, *impl_->v3_codec, *write_source, nullptr,
                    false, false, write_source.get(), nullptr, impl_->v3_sql);
                auto planned = plan_write(mixed_reads);
                if (planned.status == program::ProgramChildRelationStatus::Applied &&
                    planned.head &&
                    planned.head->epoch() > static_cast<std::uint64_t>(INT64_MAX)) {
                    const auto stored_row =
                        child_run_id.empty()
                            ? std::nullopt
                            : mixed_reads.relation_row(
                                  parent_run_id, child_run_id,
                                  program::detail::transition::TransitionReads::Lock::None);
                    const auto stored_head = mixed_reads.relation_head(
                        parent_run_id, program::detail::transition::TransitionReads::Lock::None);
                    planned = program::detail::transition::RelationPlan{
                        program::ProgramChildRelationStatus::Refused,
                        program::ProgramChildRelationRefusal::Invalid,
                        stored_row, stored_head, std::nullopt};
                }
                std::optional<program::ProgramChildRelationHead> head_before;
                bool                                             parent_run_is_v2 = false;
                if (planned.status == program::ProgramChildRelationStatus::Applied) {
                    head_before = mixed_reads.relation_head(
                        parent_run_id, program::detail::transition::TransitionReads::Lock::None);
                    if (planned.parent_read) {
                        const auto active_parent_layout =
                            program::detail::sqlite_v3::route_run_stream(
                                impl_->db, *write_source, owner_scope, planned.parent_read->run_id,
                                nullptr, std::nullopt, impl_->v3_sql);
                        parent_run_is_v2 =
                            (active_parent_layout ==
                             program::detail::sqlite_v3::SqliteStreamLayout::V2);
                    }
                }
                return std::tuple{
                    std::move(planned),
                    std::move(head_before),
                    rel_layout == program::detail::sqlite_v3::SqliteStreamLayout::V2,
                    parent_run_is_v2};
            };

            auto [planned, head_before, seed_relation_from_v2, parent_run_is_v2] =
                evaluate_relation();
            if (planned.status != program::ProgramChildRelationStatus::Applied) {
                tx.rollback();
                state_guard.rolled_back();
                return program::ProgramChildRelationOutcome{planned.status, planned.refusal,
                                                            std::move(planned.row),
                                                            std::move(planned.head)};
            }
            program::detail::sqlite_v3::SqliteStage stage(impl_->db, *write_source, 1,
                                                          impl_->v3_sql);
            auto write_plan = program::detail::memory_v3::with_v3_read_scope(
                *write_source, [&](program::detail::memory_v3::V3ScopedLayout scoped_layout) {
                    return program::detail::memory_v3::plan_v3_relation(
                        stage, scoped_layout, impl_->v3_codec->write_env(),
                        program::detail::memory_v3::RelationWrite{
                            owner_scope, *planned.row, *planned.head, std::move(head_before),
                            std::move(planned.parent_read), seed_relation_from_v2,
                            parent_run_is_v2});
                });
            const auto commit_result = commit_harness_v3_stage_locked(
                tx, stage, write_plan, write_source.get());
            if (!commit_result.ok()) {
                if (commit_result.verdict.kind ==
                    program::detail::memory_v3::VerdictKind::RetryableConflict) {
                    state_guard.rolled_back();
                    return program::ProgramChildRelationOutcome{
                        program::ProgramChildRelationStatus::Refused,
                        program::ProgramChildRelationRefusal::RowConflict, std::nullopt, std::nullopt};
                }
                if (commit_result.verdict.kind !=
                        program::detail::memory_v3::VerdictKind::RefMismatch &&
                    commit_result.verdict.kind !=
                        program::detail::memory_v3::VerdictKind::TargetCollected) {
                    throw program::detail::sqlite_v3::SqliteStageRefused(commit_result.verdict);
                }
                program::detail::sqlite_v3::SqlTransactionGuard recheck_tx(impl_->db, true);
                auto [recheck_planned, recheck_head, recheck_seed_rel, recheck_parent_v2] =
                    evaluate_relation();
                (void)recheck_head;
                (void)recheck_seed_rel;
                (void)recheck_parent_v2;
                recheck_tx.rollback();
                if (recheck_planned.status != program::ProgramChildRelationStatus::Applied) {
                    state_guard.rolled_back();
                    return program::ProgramChildRelationOutcome{recheck_planned.status,
                                                                recheck_planned.refusal,
                                                                std::move(recheck_planned.row),
                                                                std::move(recheck_planned.head)};
                }
                throw program::detail::sqlite_v3::SqliteStageRefused(commit_result.verdict);
            }
            maybe_fail(SqliteHarnessProgramFaultPoint::BeforeCommit);
            tx.commit();
            impl_->store_header_is_v3 = true;
            state_guard.committed();
            stage.complete_commit();
            return program::ProgramChildRelationOutcome{planned.status, planned.refusal,
                                                        std::move(planned.row),
                                                        std::move(planned.head)};
        }
        (void)terminal_generation;
        impl_->exec("BEGIN IMMEDIATE;");
        try {
            impl_->guard_v2_relation_streams_locked(owner_scope, parent_run_id, child_run_id);
            RelationReads reads(*this, owner_scope);
            auto          planned = plan_write(reads);
            if (planned.status == program::ProgramChildRelationStatus::Applied)
                apply_relation_writes_locked(planned.row, planned.head, std::nullopt);
            impl_->exec("COMMIT;");
            return program::ProgramChildRelationOutcome{planned.status, planned.refusal,
                                                        std::move(planned.row),
                                                        std::move(planned.head)};
        } catch (...) {
            try {
                impl_->exec("ROLLBACK;");
            } catch (...) {}
            throw;
        }
    }

    std::optional<program::ProgramExecutionLease> load_execution_lease_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        return impl_->load_execution_lease_locked(owner_scope, run_id);
    }

    std::optional<program::GraphMigrationCapsule> load_graph_migration_capsule_locked(
        std::string_view owner_scope,
        std::string_view source_run_id,
        std::string_view source_lineage_head_id) const {
        return impl_->load_graph_migration_capsule_locked(
            owner_scope, source_run_id, source_lineage_head_id);
    }

    void maybe_fail(SqliteHarnessProgramFaultPoint point) { impl_->maybe_fail_locked(point); }

    std::optional<HarnessProgramArtifactRecord> load_artifact_locked(
        const std::string& artifact_id) const {
        return impl_->load_artifact_locked(artifact_id);
    }

    void validate_publication_locked(const HarnessProgramRunRecord& wrapper,
                                     std::string_view               row_journal_head,
                                     std::string_view               publication_bytes) const {
        impl_->validate_publication_locked(wrapper, row_journal_head, publication_bytes);
    }

    std::optional<HarnessProgramRunRecord> load_wrapper_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        return impl_->load_wrapper_locked(owner_scope, run_id);
    }

    std::vector<program::ProgramContextPublication> load_context_publications_locked(
        std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const {
        return impl_->load_context_publications_locked(owner_scope, run_id, after_sequence);
    }

    std::vector<HookOutboxEntry> load_hook_outbox_entries_locked(
        std::string_view owner_scope, std::string_view run_id) const {
        return impl_->load_hook_outbox_entries_locked(owner_scope, run_id);
    }

    void insert_journal(const std::string&                   run_id,
                        std::string_view                     owner_scope,
                        const program::ProgramJournalRecord& record) {
        Statement insert(
            impl_->db,
            "INSERT INTO neograph_harness_program_journal "
            "(run_id, sequence, owner_scope, bundle_id, program_version_id, record_id, "
            "record_json) VALUES (?, ?, ?, ?, ?, ?, ?)");
        insert.bind_text(1, run_id);
        insert.bind_int64(2, static_cast<std::int64_t>(record.sequence));
        insert.bind_text(3, std::string(owner_scope));
        insert.bind_text(4, record.bundle_id);
        insert.bind_text(5, record.program_version_id);
        insert.bind_text(6, record.id);
        insert.bind_text(7, record.serialize_canonical());
        if (insert.step() != SQLITE_DONE) {
            throw_sqlite_error(impl_->db, "Program journal insert failed");
        }
    }

    void insert_event(const std::string&           run_id,
                      std::string_view             owner_scope,
                      const program::ProgramEvent& event) {
        Statement insert(
            impl_->db,
            "INSERT INTO neograph_harness_program_events "
            "(run_id, sequence, owner_scope, bundle_id, program_version_id, record_id, "
            "record_json) VALUES (?, ?, ?, ?, ?, ?, ?)");
        insert.bind_text(1, run_id);
        insert.bind_int64(2, static_cast<std::int64_t>(event.sequence));
        insert.bind_text(3, std::string(owner_scope));
        insert.bind_text(4, event.bundle_id);
        insert.bind_text(5, event.program_version_id);
        insert.bind_text(6, event.id);
        insert.bind_text(7, event.serialize_canonical());
        if (insert.step() != SQLITE_DONE) {
            throw_sqlite_error(impl_->db, "Program event insert failed");
        }
    }

    void insert_effect(const std::string&                       run_id,
                       std::string_view                         owner_scope,
                       const program::ProgramEffectOutboxEntry& effect) {
        Statement insert(impl_->db,
                         "INSERT INTO neograph_harness_program_effects "
                         "(run_id, sequence, owner_scope, record_id, record_json) "
                         "VALUES (?, ?, ?, ?, ?)");
        insert.bind_text(1, run_id);
        insert.bind_int64(2, static_cast<std::int64_t>(effect.sequence()));
        insert.bind_text(3, std::string(owner_scope));
        insert.bind_text(4, effect.id());
        insert.bind_text(5, effect.serialize_canonical());
        if (insert.step() != SQLITE_DONE) {
            throw_sqlite_error(impl_->db, "Program effect insert failed");
        }
    }
    void insert_hook_outbox_entry(const std::string& run_id, std::string_view owner_scope,
                                  const HookOutboxEntry& entry) {
        Statement insert(impl_->db, "INSERT INTO neograph_harness_program_hook_outbox "
                                   "(run_id, owner_scope, invocation_id, head_id, record_json) "
                                   "VALUES (?, ?, ?, ?, ?)");
        insert.bind_text(1, run_id); insert.bind_text(2, std::string(owner_scope));
        insert.bind_text(3, entry.data().invocation.id()); insert.bind_text(4, entry.id());
        insert.bind_text(5, entry.serialize_canonical());
        if (insert.step() != SQLITE_DONE) throw_sqlite_error(impl_->db, "Program hook outbox insert failed");
    }
    void insert_javascript_command(const std::string&                                   run_id,
                                   std::string_view                                     owner_scope,
                                   const program::ProgramJavaScriptCommandJournalEntry& command) {
        Statement insert(
            impl_->db,
            "INSERT INTO neograph_harness_program_javascript_commands "
            "(run_id, sequence, owner_scope, bundle_id, coordinate_id, record_id, record_json) "
            "VALUES (?, ?, ?, ?, ?, ?, ?)");
        insert.bind_text(1, run_id);
        insert.bind_int64(2, static_cast<std::int64_t>(command.sequence()));
        insert.bind_text(3, std::string(owner_scope));
        insert.bind_text(4, command.bundle_id());
        insert.bind_text(5, command.coordinate_id());
        insert.bind_text(6, command.id());
        insert.bind_text(7, command.serialize_canonical());
        if (insert.step() != SQLITE_DONE) {
            throw_sqlite_error(impl_->db, "Program JavaScript command insert failed");
        }
    }

    void insert_context_publication(const std::string& run_id, std::string_view owner_scope,
                                    const program::ProgramContextPublication& context) {
        json artifacts = json::array();
        for (const auto& artifact : context.artifacts) {
            artifacts.push_back(program::detail::parse_json_strict(artifact.serialize_canonical()));
        }
        const auto encoded = program::detail::canonical_json_bytes(json{
            {"epoch", program::detail::parse_json_strict(context.epoch.serialize_canonical())},
            {"artifacts", std::move(artifacts)},
            {"assembly_receipt", program::detail::parse_json_strict(
                context.assembly_receipt.serialize_canonical())}});
        Statement insert(impl_->db,
                         "INSERT INTO neograph_harness_program_context_publications "
                         "(run_id, sequence, owner_scope, record_json) VALUES (?, ?, ?, ?)");
        insert.bind_text(1, run_id);
        insert.bind_int64(2, static_cast<std::int64_t>(context.epoch.sequence()));
        insert.bind_text(3, std::string(owner_scope));
        insert.bind_text(4, encoded);
        if (insert.step() != SQLITE_DONE) {
            throw_sqlite_error(impl_->db, "Program context insert failed");
        }
    }

    std::shared_ptr<SqliteHarnessRecordStore::Impl> impl_;
    HarnessProgramArtifactRecord                    artifact_;
};

std::int64_t SqliteHarnessRecordStore::default_write_format() noexcept {
    return program::detail::sqlite_v3::schema::kV3WriteFormat;
}

SqliteHarnessRecordStore::SqliteHarnessRecordStore(const std::string& db_path)
    : SqliteHarnessRecordStore(db_path, Options{}) {}

SqliteHarnessRecordStore::SqliteHarnessRecordStore(const std::string& db_path, Options options)
    // The last owner of the implementation object (this store or a transition store bound to it) destroys it, unless
    // the process is a child that inherited it: then nothing is closed and no lock is taken (see
    // detail::release_if_inherited).
    : impl_(new Impl(db_path, std::move(options)),
            [](Impl* impl) {
                if (!impl->opened.inherited()) delete impl;
            }) {}

SqliteHarnessRecordStore::SqliteHarnessRecordStore(const std::string&        db_path,
                                                   std::chrono::milliseconds busy_timeout)
    : SqliteHarnessRecordStore(db_path, Options{busy_timeout, {}, default_write_format()}) {}

SqliteHarnessRecordStore::SqliteHarnessRecordStore(const std::string&         db_path,
                                                   std::chrono::milliseconds  busy_timeout,
                                                   SqliteHarnessJournalConfig journal_config)
    : SqliteHarnessRecordStore(
          db_path, Options{busy_timeout, std::move(journal_config), default_write_format()}) {}

SqliteHarnessRecordStore::~SqliteHarnessRecordStore() = default;

#ifdef NEOGRAPH_TESTING
void SqliteHarnessRecordStore::after_next_program_run_read_for_testing(
    std::function<void()> callback) {
    const auto lock = impl_->enter();
    impl_->program_run_read_callback = std::move(callback);
}

void SqliteHarnessRecordStore::fail_next_program_transition_for_testing(
    SqliteHarnessProgramFaultPoint point) {
    const auto lock = impl_->enter();
    impl_->program_fault = point;
}

void SqliteHarnessRecordStore::crash_next_program_transition_for_testing(
    SqliteHarnessProgramFaultPoint point) {
    const auto lock = impl_->enter();
    impl_->program_crash = point;
}

sqlite3* SqliteHarnessRecordStore::connection_for_testing() const noexcept { return impl_->db; }
#endif

void SqliteHarnessRecordStore::save_artifact(const std::string& artifact_id, const json& record) {
    validate_id(artifact_id);
    if (record.value("artifact_id", "") != artifact_id) {
        throw std::invalid_argument("Harness artifact record id mismatch");
    }
    const auto      serialized = record.dump();
    const auto lock = impl_->enter();
    Statement       insert(impl_->db,
                           "INSERT INTO neograph_harness_artifacts "
                                 "(artifact_id, record_json, created_at_ms) VALUES (?, ?, ?) "
                                 "ON CONFLICT(artifact_id) DO NOTHING");
    insert.bind_text(1, artifact_id);
    insert.bind_text(2, serialized);
    insert.bind_int64(3, unix_millis());
    if (insert.step() != SQLITE_DONE) throw_sqlite_error(impl_->db, "artifact write failed");
    if (sqlite3_changes(impl_->db) == 1) return;

    Statement existing(impl_->db,
                       "SELECT record_json FROM neograph_harness_artifacts WHERE artifact_id = ?");
    existing.bind_text(1, artifact_id);
    if (existing.step() != SQLITE_ROW || existing.text(0) != serialized) {
        throw std::invalid_argument("Harness artifacts are immutable");
    }
}

std::optional<json> SqliteHarnessRecordStore::load_artifact(const std::string& artifact_id) {
    return impl_->load("neograph_harness_artifacts", "artifact_id", artifact_id);
}

void SqliteHarnessRecordStore::save_run(const std::string& run_id, const json& record) {
    validate_id(run_id);
    if (record.value("run_id", "") != run_id || !record.contains("artifact_id") ||
        !record["artifact_id"].is_string()) {
        throw std::invalid_argument("Harness run record id or artifact id mismatch");
    }
    const auto artifact_id = record["artifact_id"].get<std::string>();
    validate_id(artifact_id);
    const auto revision_digest      = record.value("revision_digest", "");
    const auto protocol_version     = record.value("protocol_version", "");
    const auto profile              = record.value("profile", "");
    const auto status               = record.value("status", "");
    const auto source_run_id        = record.value("source_run_id", "");
    const auto source_checkpoint_id = record.value("source_checkpoint_id", "");
    if (!source_run_id.empty()) {
        validate_id(source_run_id);
        if (source_run_id == run_id) {
            throw std::invalid_argument("Harness run cannot reference itself as a source");
        }
    }
    if (!source_checkpoint_id.empty()) validate_id(source_checkpoint_id);
    const auto lock = impl_->enter();
    Statement       save(
        impl_->db,
        "INSERT INTO neograph_harness_runs "
              "(run_id, artifact_id, revision_digest, protocol_version, profile, "
              "status, source_run_id, source_checkpoint_id, record_json, "
              "updated_at_ms) SELECT ?, ?, ?, ?, ?, ?, ?, ?, ?, ? "
              "WHERE ?='' OR EXISTS (SELECT 1 FROM neograph_harness_runs "
              "WHERE run_id=?) "
              "ON CONFLICT(run_id) DO UPDATE SET "
              "revision_digest=CASE WHEN neograph_harness_runs.revision_digest='' "
              "THEN excluded.revision_digest ELSE neograph_harness_runs.revision_digest END, "
              "protocol_version=CASE WHEN neograph_harness_runs.protocol_version='' "
              "THEN excluded.protocol_version ELSE neograph_harness_runs.protocol_version END, "
              "profile=CASE WHEN neograph_harness_runs.profile='' THEN excluded.profile "
              "ELSE neograph_harness_runs.profile END, "
              "status=excluded.status, "
              "source_run_id=CASE WHEN neograph_harness_runs.source_run_id='' "
              "THEN excluded.source_run_id ELSE neograph_harness_runs.source_run_id END, "
              "source_checkpoint_id=CASE WHEN "
              "neograph_harness_runs.source_checkpoint_id='' "
              "THEN excluded.source_checkpoint_id ELSE "
              "neograph_harness_runs.source_checkpoint_id END, "
              "record_json=excluded.record_json, updated_at_ms=excluded.updated_at_ms "
              "WHERE neograph_harness_runs.artifact_id=excluded.artifact_id "
              "AND (neograph_harness_runs.revision_digest='' OR "
              "neograph_harness_runs.revision_digest=excluded.revision_digest) "
              "AND (neograph_harness_runs.protocol_version='' OR "
              "neograph_harness_runs.protocol_version=excluded.protocol_version) "
              "AND (neograph_harness_runs.profile='' OR "
              "neograph_harness_runs.profile=excluded.profile) "
              "AND (neograph_harness_runs.source_run_id='' OR "
              "neograph_harness_runs.source_run_id=excluded.source_run_id) "
              "AND (neograph_harness_runs.source_checkpoint_id='' OR "
              "neograph_harness_runs.source_checkpoint_id="
              "excluded.source_checkpoint_id) "
              "AND neograph_harness_runs.program_run_id='' "
              "AND neograph_harness_runs.run_id NOT LIKE 'program/%'");
    save.bind_text(1, run_id);
    save.bind_text(2, artifact_id);
    save.bind_text(3, revision_digest);
    save.bind_text(4, protocol_version);
    save.bind_text(5, profile);
    save.bind_text(6, status);
    save.bind_text(7, source_run_id);
    save.bind_text(8, source_checkpoint_id);
    save.bind_text(9, record.dump());
    save.bind_int64(10, unix_millis());
    save.bind_text(11, source_run_id);
    save.bind_text(12, source_run_id);
    if (save.step() != SQLITE_DONE) throw_sqlite_error(impl_->db, "run write failed");
    if (sqlite3_changes(impl_->db) == 0) {
        throw std::invalid_argument(
            "Harness run binding is immutable or its source run is unavailable");
    }
}

std::optional<json> SqliteHarnessRecordStore::load_run(const std::string& run_id) {
    return impl_->load("neograph_harness_runs", "run_id", run_id);
}

void SqliteHarnessRecordStore::append_event(const json& event) {
    if (!event.is_object()) throw std::invalid_argument("Harness journal event must be an object");
    const auto required_string = [&](const char* key) {
        if (!event.contains(key) || !event[key].is_string() ||
            event[key].get<std::string>().empty()) {
            throw std::invalid_argument(std::string("Harness journal event requires ") + key);
        }
        return event[key].get<std::string>();
    };
    const auto run_id           = required_string("run_id");
    const auto artifact_id      = required_string("artifact_id");
    const auto revision_digest  = required_string("revision_digest");
    const auto protocol_version = required_string("protocol_version");
    const auto profile          = required_string("profile");
    const auto event_type       = required_string("event_type");
    validate_id(run_id);
    validate_id(artifact_id);

    json payload = event.value("payload", json::object());
    if (impl_->journal_config.mode == HarnessJournalPayloadMode::METADATA_ONLY) {
        payload = json::object();
    } else if (impl_->journal_config.mode == HarnessJournalPayloadMode::REDACTED) {
        std::set<std::string> keys;
        for (const auto& key : impl_->journal_config.redacted_keys)
            keys.insert(lowercase(key));
        payload = redacted_json(payload, keys);
    }

    const auto lock = impl_->enter();
    impl_->exec("BEGIN IMMEDIATE;");
    try {
        Statement next(impl_->db,
                       "SELECT COALESCE(MAX(sequence), 0) + 1 "
                       "FROM neograph_harness_journal WHERE run_id = ?");
        next.bind_text(1, run_id);
        if (next.step() != SQLITE_ROW)
            throw_sqlite_error(impl_->db, "journal sequence read failed");
        const auto sequence = next.int64(0);

        Statement insert(
            impl_->db,
            "INSERT INTO neograph_harness_journal "
            "(run_id, sequence, artifact_id, revision_digest, protocol_version, profile, "
            "event_type, correlation_id, node_id, worker_id, attempt, payload_json, "
            "created_at_ms) "
            "SELECT ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ? "
            "FROM neograph_harness_runs WHERE run_id=? AND artifact_id=? "
            "AND revision_digest=? AND protocol_version=? AND profile=?");
        insert.bind_text(1, run_id);
        insert.bind_int64(2, sequence);
        insert.bind_text(3, artifact_id);
        insert.bind_text(4, revision_digest);
        insert.bind_text(5, protocol_version);
        insert.bind_text(6, profile);
        insert.bind_text(7, event_type);
        insert.bind_text(8, event.value("correlation_id", ""));
        insert.bind_text(9, event.value("node_id", ""));
        insert.bind_text(10, event.value("worker_id", ""));
        insert.bind_int64(11, event.value("attempt", int64_t{0}));
        insert.bind_text(12, payload.dump());
        insert.bind_int64(13, event.value("created_at_ms", unix_millis()));
        insert.bind_text(14, run_id);
        insert.bind_text(15, artifact_id);
        insert.bind_text(16, revision_digest);
        insert.bind_text(17, protocol_version);
        insert.bind_text(18, profile);
        if (insert.step() != SQLITE_DONE) throw_sqlite_error(impl_->db, "journal write failed");
        if (sqlite3_changes(impl_->db) != 1) {
            throw std::invalid_argument("Harness journal metadata does not match its run binding");
        }
        impl_->exec("COMMIT;");
    } catch (...) {
        try {
            impl_->exec("ROLLBACK;");
        } catch (...) {}
        throw;
    }
}

std::vector<json> SqliteHarnessRecordStore::list_events(const std::string& run_id,
                                                        std::size_t        after_sequence,
                                                        std::size_t        limit) {
    validate_id(run_id);
    if (limit == 0 || limit > 10000 || after_sequence > static_cast<std::size_t>(INT64_MAX)) {
        throw std::invalid_argument("Harness journal pagination is out of range");
    }
    const auto lock = impl_->enter();
    Statement       list(impl_->db,
                         "SELECT sequence, artifact_id, revision_digest, protocol_version, profile, "
                               "event_type, correlation_id, node_id, worker_id, attempt, payload_json, "
                               "created_at_ms FROM neograph_harness_journal "
                               "WHERE run_id=? AND sequence>? ORDER BY sequence LIMIT ?");
    list.bind_text(1, run_id);
    list.bind_int64(2, static_cast<int64_t>(after_sequence));
    list.bind_int64(3, static_cast<int64_t>(limit));
    std::vector<json> events;
    while (true) {
        const auto result = list.step();
        if (result == SQLITE_DONE) break;
        if (result != SQLITE_ROW) throw_sqlite_error(impl_->db, "journal read failed");
        json event = {
            {"run_id", run_id},
            {"sequence", list.int64(0)},
            {"artifact_id", list.text(1)},
            {"revision_digest", list.text(2)},
            {"protocol_version", list.text(3)},
            {"profile", list.text(4)},
            {"event_type", list.text(5)},
            {"payload", parse_own_json(list.text(10))},
            {"created_at_ms", list.int64(11)},
        };
        if (!list.text(6).empty()) event["correlation_id"] = list.text(6);
        if (!list.text(7).empty()) event["node_id"] = list.text(7);
        if (!list.text(8).empty()) event["worker_id"] = list.text(8);
        if (list.int64(9) > 0) event["attempt"] = list.int64(9);
        events.push_back(std::move(event));
    }
    return events;
}

HarnessRetentionResult SqliteHarnessRecordStore::cleanup_retained(
    const HarnessRetentionPolicy& policy) {
    if (!policy.namespace_prefix.empty()) validate_id(policy.namespace_prefix);
    std::set<std::string> protected_runs;
    std::set<std::string> protected_artifacts;
    for (const auto& run_id : policy.protected_run_ids) {
        validate_id(run_id);
        protected_runs.insert(run_id);
    }
    for (const auto& artifact_id : policy.protected_artifact_ids) {
        validate_id(artifact_id);
        protected_artifacts.insert(artifact_id);
    }

    HarnessRetentionResult result;
    const auto lock = impl_->enter();
    impl_->exec("BEGIN IMMEDIATE;");
    try {
        const auto count = [&](const char* table, const char* id_column) {
            const std::string sql = std::string("SELECT COUNT(*) FROM ") + table +
                                    " WHERE substr(" + id_column + ", 1, length(?)) = ?";
            Statement statement(impl_->db, sql.c_str());
            statement.bind_text(1, policy.namespace_prefix);
            statement.bind_text(2, policy.namespace_prefix);
            if (statement.step() != SQLITE_ROW) {
                throw_sqlite_error(impl_->db, "retention count failed");
            }
            return static_cast<std::size_t>(statement.int64(0));
        };

        auto run_count = count("neograph_harness_runs", "run_id");
        while (run_count > policy.max_runs) {
            Statement candidates(
                impl_->db,
                "SELECT candidate.run_id FROM neograph_harness_runs AS candidate "
                "WHERE candidate.status IN "
                "('completed','failed','cancelled','timeout','expired','max_steps_exhausted') "
                "AND candidate.program_run_id='' "
                "AND candidate.run_id NOT LIKE 'program/%' "
                "AND substr(candidate.run_id, 1, length(?)) = ? "
                "AND NOT EXISTS (SELECT 1 FROM neograph_harness_runs AS dependent "
                "WHERE dependent.source_run_id=candidate.run_id) "
                "ORDER BY candidate.updated_at_ms, candidate.run_id");
            candidates.bind_text(1, policy.namespace_prefix);
            candidates.bind_text(2, policy.namespace_prefix);
            std::string run_id;
            while (true) {
                const auto step = candidates.step();
                if (step == SQLITE_DONE) break;
                if (step != SQLITE_ROW) {
                    throw_sqlite_error(impl_->db, "retention run scan failed");
                }
                const auto candidate = candidates.text(0);
                if (!protected_runs.contains(candidate)) {
                    run_id = candidate;
                    break;
                }
            }
            if (run_id.empty()) break;

            Statement delete_journal(impl_->db,
                                     "DELETE FROM neograph_harness_journal WHERE run_id=?");
            delete_journal.bind_text(1, run_id);
            if (delete_journal.step() != SQLITE_DONE) {
                throw_sqlite_error(impl_->db, "retention journal delete failed");
            }
            Statement delete_run(impl_->db, "DELETE FROM neograph_harness_runs WHERE run_id=?");
            delete_run.bind_text(1, run_id);
            if (delete_run.step() != SQLITE_DONE) {
                throw_sqlite_error(impl_->db, "retention run delete failed");
            }
            if (sqlite3_changes(impl_->db) != 1) {
                throw std::runtime_error("SqliteHarnessRecordStore: retention lost run candidate");
            }
            result.run_ids.push_back(std::move(run_id));
            --run_count;
        }

        auto artifact_count = count("neograph_harness_artifacts", "artifact_id");
        while (artifact_count > policy.max_artifacts) {
            Statement candidates(
                impl_->db,
                "SELECT artifact.artifact_id FROM neograph_harness_artifacts AS artifact "
                "WHERE COALESCE(json_extract(artifact.record_json, '$.format'), '') "
                "<> 'neograph-harness-program-adapter-artifact' "
                "AND substr(artifact.artifact_id, 1, length(?)) = ? "
                "AND NOT EXISTS (SELECT 1 FROM neograph_harness_runs AS run "
                "WHERE run.artifact_id=artifact.artifact_id) "
                "ORDER BY artifact.created_at_ms, artifact.artifact_id");
            candidates.bind_text(1, policy.namespace_prefix);
            candidates.bind_text(2, policy.namespace_prefix);
            std::string artifact_id;
            while (true) {
                const auto step = candidates.step();
                if (step == SQLITE_DONE) break;
                if (step != SQLITE_ROW) {
                    throw_sqlite_error(impl_->db, "retention artifact scan failed");
                }
                const auto candidate = candidates.text(0);
                if (!protected_artifacts.contains(candidate)) {
                    artifact_id = candidate;
                    break;
                }
            }
            if (artifact_id.empty()) break;

            Statement delete_artifact(impl_->db,
                                      "DELETE FROM neograph_harness_artifacts WHERE artifact_id=?");
            delete_artifact.bind_text(1, artifact_id);
            if (delete_artifact.step() != SQLITE_DONE) {
                throw_sqlite_error(impl_->db, "retention artifact delete failed");
            }
            if (sqlite3_changes(impl_->db) != 1) {
                throw std::runtime_error(
                    "SqliteHarnessRecordStore: retention lost artifact candidate");
            }
            result.artifact_ids.push_back(std::move(artifact_id));
            --artifact_count;
        }
        impl_->exec("COMMIT;");
    } catch (...) {
        try {
            impl_->exec("ROLLBACK;");
        } catch (...) {}
        throw;
    }
    return result;
}

std::shared_ptr<program::ProgramTransitionStore> SqliteHarnessRecordStore::bind_program_transitions(
    HarnessProgramArtifactRecord artifact) {
    const auto stored = load_artifact(artifact.artifact_id());
    if (!stored) {
        throw std::invalid_argument(
            "Harness Program transition binding requires a persisted adapter artifact");
    }
    const auto reparsed = HarnessProgramArtifactRecord::parse(*stored);
    if (reparsed.serialize().dump() != artifact.serialize().dump()) {
        throw std::invalid_argument("Harness Program transition artifact binding mismatch");
    }
    return std::make_shared<SqliteHarnessProgramTransitionStore>(impl_, std::move(artifact));
}

void SqliteHarnessRecordStore::save_contract_run(
    const HarnessProgramArtifactRecord& artifact,
    const program::ProgramRunRecord&     run_record,
    const program::ContractRun&           contract_run) {
    validate_contract_run_binding(artifact, run_record, contract_run);
    const auto stored_artifact = load_artifact(artifact.artifact_id());
    if (!stored_artifact || stored_artifact->dump() != artifact.serialize().dump()) {
        throw std::invalid_argument("Harness contract artifact persistence binding mismatch");
    }
    const auto storage_id = program_storage_run_id(run_record.owner_scope(), run_record.run_id());
    const auto serialized = contract_run.serialize_canonical();

    const auto lock = impl_->enter();
    impl_->exec("BEGIN IMMEDIATE;");
    try {
        const auto wrapper = impl_->resolve_program_run_locked(
            run_record.owner_scope(), run_record.run_id(), false);
        if (!wrapper) {
            throw std::invalid_argument("Harness contract requires a persisted Program run");
        }
        if (wrapper->owner_scope() != run_record.owner_scope() ||
            wrapper->artifact_id() != artifact.artifact_id() ||
            wrapper->run_record().owner_scope() != run_record.owner_scope() ||
            wrapper->run_record().run_id() != run_record.run_id() ||
            wrapper->run_record().bundle_id() != run_record.bundle_id() ||
            wrapper->run_record().program_version_id() != run_record.program_version_id() ||
            wrapper->run_record().binding_fingerprint() != run_record.binding_fingerprint()) {
            throw std::invalid_argument("Harness contract Program run binding is corrupt");
        }
        wrapper->validate_artifact(artifact);
        // The Program transition can advance between the caller's snapshot and
        // this transaction. Validate the contract against the authoritative
        // record instead of requiring byte equality with a stale snapshot.
        validate_contract_run_binding(artifact, wrapper->run_record(), contract_run);

        Statement existing(
            impl_->db,
            "SELECT owner_scope, artifact_id, bundle_id, program_version_id, manifest_hash, "
            "record_json FROM neograph_harness_contract_runs WHERE run_id=?");
        existing.bind_text(1, storage_id);
        const auto existing_result = existing.step();
        if (existing_result != SQLITE_DONE && existing_result != SQLITE_ROW) {
            throw_sqlite_error(impl_->db, "contract run read failed");
        }
        if (existing_result == SQLITE_ROW) {
            if (existing.text(0) != artifact.owner_scope() ||
                existing.text(1) != artifact.artifact_id() ||
                existing.text(2) != run_record.bundle_id() ||
                existing.text(3) != run_record.program_version_id() ||
                existing.text(4) != contract_run.manifest().content_hash()) {
                throw std::invalid_argument("Stored Harness contract SQLite binding is corrupt");
            }
            const auto stored = program::ContractRun::parse(existing.text(5));
            validate_contract_run_binding(artifact, wrapper->run_record(), stored);
            if (stored.serialize_canonical() != existing.text(5)) {
                throw std::invalid_argument("Stored Harness contract canonical bytes are corrupt");
            }
            if (existing.text(5) == serialized) {
                impl_->exec("COMMIT;");
                return;
            }
            Statement update(
                impl_->db,
                "UPDATE neograph_harness_contract_runs SET manifest_hash=?, record_json=?, "
                "updated_at_ms=? WHERE run_id=? AND owner_scope=? AND artifact_id=? "
                "AND bundle_id=? AND program_version_id=?");
            update.bind_text(1, contract_run.manifest().content_hash());
            update.bind_text(2, serialized);
            update.bind_int64(3, unix_millis());
            update.bind_text(4, storage_id);
            update.bind_text(5, artifact.owner_scope());
            update.bind_text(6, artifact.artifact_id());
            update.bind_text(7, run_record.bundle_id());
            update.bind_text(8, run_record.program_version_id());
            if (update.step() != SQLITE_DONE || sqlite3_changes(impl_->db) != 1) {
                throw_sqlite_error(impl_->db, "contract run update failed");
            }
        } else {
            Statement insert(
                impl_->db,
                "INSERT INTO neograph_harness_contract_runs "
                "(run_id, owner_scope, artifact_id, bundle_id, program_version_id, "
                "manifest_hash, record_json, updated_at_ms) VALUES (?, ?, ?, ?, ?, ?, ?, ?)");
            insert.bind_text(1, storage_id);
            insert.bind_text(2, artifact.owner_scope());
            insert.bind_text(3, artifact.artifact_id());
            insert.bind_text(4, run_record.bundle_id());
            insert.bind_text(5, run_record.program_version_id());
            insert.bind_text(6, contract_run.manifest().content_hash());
            insert.bind_text(7, serialized);
            insert.bind_int64(8, unix_millis());
            if (insert.step() != SQLITE_DONE) {
                throw_sqlite_error(impl_->db, "contract run insert failed");
            }
        }
        impl_->exec("COMMIT;");
    } catch (...) {
        try {
            impl_->exec("ROLLBACK;");
        } catch (...) {}
        throw;
    }
}

std::optional<program::ContractRun> SqliteHarnessRecordStore::load_contract_run(
    const HarnessProgramArtifactRecord& artifact,
    const program::ProgramRunRecord&     run_record) const {
    (void)contract_manifest_for_artifact(artifact);
    const auto storage_id = program_storage_run_id(run_record.owner_scope(), run_record.run_id());
    const auto lock = impl_->enter();
    Statement query(
        impl_->db,
        "SELECT owner_scope, artifact_id, bundle_id, program_version_id, manifest_hash, "
        "record_json FROM neograph_harness_contract_runs WHERE run_id=?");
    query.bind_text(1, storage_id);
    const auto result = query.step();
    if (result == SQLITE_DONE) return std::nullopt;
    if (result != SQLITE_ROW) throw_sqlite_error(impl_->db, "contract run read failed");
    if (query.text(0) != artifact.owner_scope() || query.text(1) != artifact.artifact_id() ||
        query.text(2) != run_record.bundle_id() ||
        query.text(3) != run_record.program_version_id()) {
        throw std::invalid_argument("Stored Harness contract SQLite binding is corrupt");
    }
    if (query.text(4) != contract_manifest_for_artifact(artifact).content_hash()) {
        throw std::invalid_argument("Stored Harness contract manifest hash is corrupt");
    }
    const auto contract_run = program::ContractRun::parse(query.text(5));
    if (contract_run.serialize_canonical() != query.text(5)) {
        throw std::invalid_argument("Stored Harness contract canonical bytes are corrupt");
    }
    validate_contract_run_binding(artifact, run_record, contract_run);
    return contract_run;
}

std::optional<HarnessProgramRunRecord> SqliteHarnessRecordStore::resolve_program_run(
    std::string_view owner_scope, std::string_view run_id) const {
    if (owner_scope.empty() || run_id.empty()) return std::nullopt;
    const auto lock = impl_->enter();
    return impl_->resolve_program_run_locked(owner_scope, run_id, true);
}

namespace {

program::ProgramTransitionGcResult collect_harness_v3_garbage(
    sqlite3*                                                         db,
    std::int64_t                                                     write_format,
    const std::shared_ptr<const program::detail::sqlite_v3::SqliteV3Statements>& sql,
    program::detail::sqlite_v3::SqliteV3Codec*                       codec,
    std::string_view                                                 owner_scope,
    const program::ProgramTransitionGcOptions&                       options,
    const program::detail::sqlite_v3::SqliteV3GcHooks&               hooks) {
    if (write_format != program::detail::sqlite_v3::schema::kV3WriteFormat || codec == nullptr ||
        db == nullptr || sql == nullptr) {
        program::ProgramTransitionGcResult blocked;
        blocked.status = program::ProgramTransitionGcStatus::BlockedByLegacyWriter;
        blocked.detail = "GC blocked by live v2 writer mode on harness store";
        return blocked;
    }
    bool   mutated = false;
    struct KeptDropGuard {
        program::detail::sqlite_v3::SqliteV3Codec* codec;
        bool&                                      mutated;
        ~KeptDropGuard() {
            if (mutated && codec != nullptr) {
                codec->drop_kept_scopes();
            }
        }
    } drop_guard{codec, mutated};
    const auto result = program::detail::sqlite_v3::run_sqlite_v3_gc(
        db, sql, *codec, owner_scope, options, hooks, &mutated);
    if ((result.status == program::ProgramTransitionGcStatus::Collected ||
         result.status == program::ProgramTransitionGcStatus::NothingToCollect) &&
        (result.deleted_run_segments > 0 || !options.retire_run_ids.empty())) {
        program::detail::sqlite_v3::SqlTransactionGuard cleanup_tx(db, true);
        std::optional<std::uint64_t>                    owner_ord;
        {
            Statement owner_stmt(db, sql->select_owner_ordinal_by_scope.c_str());
            owner_stmt.bind_text(1, std::string(owner_scope));
            const int rc = owner_stmt.step();
            if (rc == SQLITE_ROW) {
                owner_ord = static_cast<std::uint64_t>(owner_stmt.int64(0));
            } else if (rc != SQLITE_DONE) {
                throw_sqlite_error(db, "Harness v3 owner lookup during alias prune failed");
            }
        }
        std::set<std::uint64_t> active_or_surviving_runs;
        std::set<std::uint64_t> active_or_surviving_rels;
        if (owner_ord.has_value()) {
            const auto collect_col_u64 = [&](const std::string& stmt_sql, int col, std::set<std::uint64_t>& out_set) {
                Statement stmt(db, stmt_sql.c_str());
                stmt.bind_int64(1, static_cast<sqlite3_int64>(*owner_ord));
                while (true) {
                    const int rc = stmt.step();
                    if (rc == SQLITE_ROW) {
                        out_set.insert(static_cast<std::uint64_t>(stmt.int64(col)));
                    } else if (rc == SQLITE_DONE) {
                        break;
                    } else {
                        throw_sqlite_error(db, "Harness v3 active stream scan during alias prune failed");
                    }
                }
            };
            collect_col_u64(sql->select_owner_run_refs, 1, active_or_surviving_runs);
            collect_col_u64(sql->select_owner_run_segments, 0, active_or_surviving_runs);
            collect_col_u64(sql->select_owner_relation_refs, 1, active_or_surviving_rels);
            collect_col_u64(sql->select_owner_relation_segments, 0, active_or_surviving_rels);
        }
        std::vector<std::pair<std::string, std::string>> candidates;
        {
            Statement scan(
                db,
                "SELECT run_id, record_json FROM neograph_harness_runs "
                "WHERE owner_scope=? AND run_id LIKE 'program/%' "
                "AND program_run_id='' AND journal_head=''");
            scan.bind_text(1, std::string(owner_scope));
            while (true) {
                const int rc = scan.step();
                if (rc == SQLITE_ROW) {
                    candidates.emplace_back(scan.text(0), scan.text(1));
                } else if (rc == SQLITE_DONE) {
                    break;
                } else {
                    throw_sqlite_error(db, "Harness v3 alias scan during prune failed");
                }
            }
        }
        for (const auto& [storage_run_id, record_json] : candidates) {
            std::string logical_run_id;
            try {
                const json alias_json = parse_own_json(record_json);
                if (!alias_json.is_object() || !alias_json.contains("run_id") ||
                    !alias_json["run_id"].is_string()) {
                    continue;
                }
                logical_run_id = alias_json["run_id"].get<std::string>();
            } catch (...) {
                continue;
            }
            if (program_storage_run_id(owner_scope, logical_run_id) != storage_run_id) {
                continue;
            }
            if (owner_ord.has_value()) {
                Statement run_stmt(db, sql->select_run_ordinal_by_id.c_str());
                run_stmt.bind_int64(1, static_cast<sqlite3_int64>(*owner_ord));
                run_stmt.bind_text(2, logical_run_id);
                const int rc = run_stmt.step();
                if (rc == SQLITE_ROW) {
                    const auto r_ord = static_cast<std::uint64_t>(run_stmt.int64(0));
                    if (active_or_surviving_runs.count(r_ord) != 0 ||
                        active_or_surviving_rels.count(r_ord) != 0) {
                        continue;
                    }
                } else if (rc != SQLITE_DONE) {
                    throw_sqlite_error(db, "Harness v3 run ordinal lookup during alias prune failed");
                }
            }
            Statement del(
                db,
                "DELETE FROM neograph_harness_runs "
                "WHERE run_id=?1 AND owner_scope=?2 AND program_run_id='' AND journal_head='' "
                "AND NOT EXISTS (SELECT 1 FROM neograph_harness_contract_runs WHERE run_id=?1) "
                "AND NOT EXISTS (SELECT 1 FROM neograph_harness_journal WHERE run_id=?1) "
                "AND NOT EXISTS (SELECT 1 FROM neograph_harness_program_journal WHERE run_id=?1) "
                "AND NOT EXISTS (SELECT 1 FROM neograph_harness_program_events WHERE run_id=?1) "
                "AND NOT EXISTS (SELECT 1 FROM neograph_harness_program_effects WHERE run_id=?1) "
                "AND NOT EXISTS (SELECT 1 FROM neograph_harness_program_javascript_commands WHERE run_id=?1) "
                "AND NOT EXISTS (SELECT 1 FROM neograph_harness_program_context_publications WHERE run_id=?1) "
                "AND NOT EXISTS (SELECT 1 FROM neograph_harness_program_hook_outbox WHERE run_id=?1) "
                "AND NOT EXISTS (SELECT 1 FROM neograph_harness_runs other "
                "WHERE other.source_run_id=?1 AND other.run_id<>?1)");
            del.bind_text(1, storage_run_id);
            del.bind_text(2, std::string(owner_scope));
            if (del.step() != SQLITE_DONE) {
                throw_sqlite_error(db, "Harness v3 run alias prune failed");
            }
        }
        cleanup_tx.commit();
    }
    return result;
}

}  // namespace

program::ProgramTransitionGcResult SqliteHarnessRecordStore::collect_program_garbage(
    std::string_view                           owner_scope,
    const program::ProgramTransitionGcOptions& options) {
    const auto lock = impl_->enter();
    return collect_harness_v3_garbage(
        impl_->db, impl_->write_format, impl_->v3_sql, impl_->v3_codec.get(), owner_scope, options, {});
}

namespace detail {

std::shared_ptr<const program::detail::sqlite_v3::SqliteV3Statements>
SqliteHarnessV3Access::statements() {
    return harness_v3_statements();
}

program::detail::sqlite_v3::SqliteV3Codec& SqliteHarnessV3Access::v3_codec(
    SqliteHarnessRecordStore& store) {
    store.impl_->opened.check("SqliteHarnessRecordStore");
    return *store.impl_->v3_codec;
}

const program::detail::sqlite_v3::SqliteV3Codec& SqliteHarnessV3Access::v3_codec(
    const SqliteHarnessRecordStore& store) {
    store.impl_->opened.check("SqliteHarnessRecordStore");
    return *store.impl_->v3_codec;
}

std::int64_t SqliteHarnessV3Access::write_format(const SqliteHarnessRecordStore& store) {
    store.impl_->opened.check("SqliteHarnessRecordStore");
    return store.impl_->write_format;
}

bool SqliteHarnessV3Access::store_header_is_v3(const SqliteHarnessRecordStore& store) {
    const auto lock = store.impl_->enter();
    return store.impl_->refresh_store_header_is_v3_locked();
}

void SqliteHarnessV3Access::register_writer_generation(sqlite3* db) {
    program::detail::sqlite_v3::register_sqlite_v3_writer_generation_function(db);
}

#ifdef NEOGRAPH_TESTING
void SqliteHarnessV3Access::set_next_open_pragma_hook(std::string_view database_path,
                                                       OpenPragmaHook   hook) {
    const auto      key = normalize_harness_open_hook_key(database_path);
    std::lock_guard lock(harness_open_hook_mutex());
    if (hook) {
        harness_open_pragma_hook_slots()[key] = std::move(hook);
    } else {
        harness_open_pragma_hook_slots().erase(key);
    }
}

void SqliteHarnessV3Access::clear_open_hooks(std::string_view database_path) noexcept {
    try {
        const auto      key = normalize_harness_open_hook_key(database_path);
        std::lock_guard lock(harness_open_hook_mutex());
        harness_open_pragma_hook_slots().erase(key);
    } catch (...) {
    }
}

program::detail::sqlite_v3::SqliteCommitResult
SqliteHarnessV3Access::apply_v3_write_plan_for_testing(
    SqliteHarnessRecordStore&                    store,
    program::detail::sqlite_v3::SqliteStage&     stage,
    const program::detail::memory_v3::WritePlan& plan,
    bool                                         raise_store_write_format) {
    const auto lock = store.impl_->enter();
    program::detail::sqlite_v3::SqlTransactionGuard tx(store.impl_->db, true);
    store.impl_->maybe_fail_locked(SqliteHarnessProgramFaultPoint::AfterBegin);
    program::detail::memory_v3::apply_v3_write_plan(stage, plan);
    program::detail::sqlite_v3::SqliteWriteOptions options;
    options.manage_transaction       = false;
    options.raise_store_write_format = raise_store_write_format;
    options.sql                      = store.impl_->v3_sql;
    options.on_step = [&](program::detail::sqlite_v3::SqliteWriteStep step) {
        store.impl_->maybe_fail_locked(harness_fault_point_for_write_step(step));
    };
    options.rollback_transaction = [&] { tx.rollback(); };
    const auto result =
        program::detail::sqlite_v3::commit_sqlite_stage(store.impl_->db, stage, options);
    if (result.ok()) {
        tx.commit();
        stage.complete_commit();
        if (raise_store_write_format) {
            store.impl_->store_header_is_v3 = true;
        }
    }
    return result;
}

program::ProgramTransitionGcResult SqliteHarnessV3Access::collect_garbage_with_hooks(
    SqliteHarnessRecordStore&                         store,
    std::string_view                                  owner_scope,
    const program::ProgramTransitionGcOptions&        options,
    const program::detail::sqlite_v3::SqliteV3GcHooks& hooks) {
    const auto lock = store.impl_->enter();
    return collect_harness_v3_garbage(
        store.impl_->db, store.impl_->write_format, store.impl_->v3_sql, store.impl_->v3_codec.get(),
        owner_scope, options, hooks);
}
#endif

}  // namespace detail

}  // namespace neograph::mcp

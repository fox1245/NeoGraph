/**
 * @file mcp/sqlite_harness_store.h
 * @brief SQLite-backed durable storage for Harness artifacts and runs.
 */
#pragma once

#include <neograph/api.h>
#include <neograph/mcp/harness.h>
#include <neograph/mcp/harness_program_store.h>
#include <neograph/program/transition_store.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#ifdef NEOGRAPH_TESTING
struct sqlite3;
#endif

namespace neograph::mcp {

namespace detail {
struct SqliteHarnessV3Access;
}

enum class HarnessJournalPayloadMode {
    REDACTED,
    METADATA_ONLY,
    FULL,
};

struct SqliteHarnessJournalConfig {
    HarnessJournalPayloadMode mode = HarnessJournalPayloadMode::REDACTED;
    std::vector<std::string> redacted_keys = {
        "api_key", "authorization", "content", "messages", "output",
        "password", "result", "secret", "token",
    };
};

/**
 * @brief One-shot failure points for durable Program transition tests.
 *
 * These hooks are intentionally test-only in name and semantics. They let a
 * test abort a transaction after each durable row family is written on the
 * legacy v2 path, or after each v3 commit boundary (`AfterBegin`,
 * `AfterSegment`, `AfterIndexRows`, `AfterRefMove`, `BeforeCommit`), and then
 * verify that reconnecting observes the previous complete publication.
 */
enum class SqliteHarnessProgramFaultPoint : std::uint8_t {
    AfterBegin,
    AfterRunWrite,
    AfterJournalWrite,
    AfterEventWrite,
    AfterEffectWrite,
    AfterContextWrite,
    AfterHookWrite,
    BeforeCommit,
    AfterSegment,
    AfterIndexRows,
    AfterRefMove,
};

/**
 * Local SQLite implementation of Harness snapshots and the causal journal.
 *
 * A child made by fork opens a store of its own: the copy it inherited refuses every operation with
 * StoreOpenedInAnotherProcess, and destroying the copy leaves the parent's connection alone. The Program transition
 * store that bind_program_transitions() returns shares the connection of the store it came from, so it behaves the
 * same: its operations, synchronous and awaitable, are refused in the child, and the connection is released only by
 * the process that opened it, whichever of the two is destroyed last.
 */
class SqliteHarnessProgramTransitionStore;
class NEOGRAPH_API SqliteHarnessRecordStore final : public HarnessRecordStore,
                                                    public HarnessJournal,
                                                    public HarnessRetentionStore,
                                                    public HarnessProgramAdapterStore,
                                                    public HarnessContractRunStore {
public:
    /// Default record storage layout format written by this store.
    static std::int64_t default_write_format() noexcept;

    /// Store-level configuration options.
    struct Options {
        std::chrono::milliseconds  busy_timeout   = std::chrono::seconds(5);
        SqliteHarnessJournalConfig journal_config = {};
        std::int64_t               write_format   = default_write_format();
    };

    /// Open or create a store with a five-second SQLite busy timeout.
    explicit SqliteHarnessRecordStore(const std::string& db_path);
    /// Open or create a store with explicit configuration options.
    SqliteHarnessRecordStore(const std::string& db_path, Options options);
    /// Open or create a store with an explicit competing-writer wait budget.
    SqliteHarnessRecordStore(const std::string& db_path, std::chrono::milliseconds busy_timeout);
    /// Open or create a store with explicit journal payload handling.
    SqliteHarnessRecordStore(const std::string&         db_path,
                             std::chrono::milliseconds  busy_timeout,
                             SqliteHarnessJournalConfig journal_config);
    ~SqliteHarnessRecordStore() override;

    SqliteHarnessRecordStore(const SqliteHarnessRecordStore&)            = delete;
    SqliteHarnessRecordStore& operator=(const SqliteHarnessRecordStore&) = delete;

    void                save_artifact(const std::string& artifact_id, const json& record) override;
    std::optional<json> load_artifact(const std::string& artifact_id) override;
    void                save_run(const std::string& run_id, const json& record) override;
    std::optional<json> load_run(const std::string& run_id) override;
    void                append_event(const json& event) override;
    std::vector<json>   list_events(const std::string& run_id,
                                    std::size_t        after_sequence = 0,
                                    std::size_t        limit = 1000) override;
    HarnessRetentionResult cleanup_retained(const HarnessRetentionPolicy& policy) override;
    std::shared_ptr<program::ProgramTransitionStore>
    bind_program_transitions(HarnessProgramArtifactRecord artifact) override;

    void save_contract_run(const HarnessProgramArtifactRecord& artifact,
                           const program::ProgramRunRecord&     run_record,
                           const program::ContractRun&           contract_run) override;
    std::optional<program::ContractRun>
    load_contract_run(const HarnessProgramArtifactRecord& artifact,
                      const program::ProgramRunRecord&     run_record) const override;

#ifdef NEOGRAPH_TESTING
    /// Run once with the next Program run read snapshot held. The callback must
    /// use another store connection if it accesses the database.
    void after_next_program_run_read_for_testing(std::function<void()> callback);
    /// Fail one subsequent Program transition at the requested transaction point.
    void fail_next_program_transition_for_testing(SqliteHarnessProgramFaultPoint point);
    /// Crash the current process once at the requested transition point.
    /// This is test-only and is used to prove reconnect recovery after SIGKILL.
    void crash_next_program_transition_for_testing(SqliteHarnessProgramFaultPoint point);
    /// The store's database connection, for tests that watch what the store does with it.
    sqlite3* connection_for_testing() const noexcept;
#endif
    std::optional<HarnessProgramRunRecord>
    resolve_program_run(std::string_view owner_scope, std::string_view run_id) const override;

    /// Collects unreferenced segment frames and orphaned segments under `owner_scope` after applying any requested
    /// stream retirements, guarded by durable `gc_epoch` fencing and legacy-writer / checked-edge gates.
    [[nodiscard]] program::ProgramTransitionGcResult collect_program_garbage(
        std::string_view                          owner_scope,
        const program::ProgramTransitionGcOptions& options = {});

private:
    struct Impl;
    friend class SqliteHarnessProgramTransitionStore;
    friend struct detail::SqliteHarnessV3Access;
    std::shared_ptr<Impl> impl_;
};

}  // namespace neograph::mcp

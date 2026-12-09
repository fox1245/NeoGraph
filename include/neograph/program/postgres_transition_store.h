/**
 * @file program/postgres_transition_store.h
 * @brief PostgreSQL-backed atomic Program transition publication.
 */
#pragma once

#include <neograph/program/transition_store.h>
#include <neograph/store_opened_in_another_process.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::program {

namespace detail {

struct PostgresStoreTestAccess;

/**
 * Points in a publication at which a test runs code, and faults it makes. For tests only: no product code
 * sets them, and none of them waits. An unset member does nothing.
 */
struct PublicationTestHooks {
    /// After the read groups were read and before the validator runs.
    std::function<void()> after_reads;
    /// After the publication was validated and before its write statements are built.
    std::function<void()> before_write;
    /// After the write statements are built and before they and the COMMIT are sent.
    std::function<void()> before_commit;
    /// After the batch or statement that contains the publication's COMMIT was sent and before its answer is read,
    /// with PQsocket of the connection.
    std::function<void(int socket)> after_send;
    /// Statements inserted at the start of the next publication's writes, after BEGIN and the reads.
    std::vector<std::string> extra_write_statements;
    /// The write statements of the next publications contain one statement the server refuses.
    bool fail_write = false;
    /// Sending or flushing the batch or statement that contains COMMIT fails after COMMIT was handed to libpq, while
    /// the connection stays CONNECTION_OK.
    bool fail_commit_send = false;
    /// The next pipeline leaves the connection in pipeline mode instead of exiting it.
    bool fail_pipeline_leave = false;
    /// The publication does not take the owner-scope lock: the writer a peer process without it would be.
    bool skip_owner_lock = false;
    /// A write of the binary layout takes the owner-scope lock after its transaction's snapshot (the older layout's
    /// order) instead of before it.
    bool owner_lock_after_snapshot = false;
    /// The outcome check after a lost COMMIT treats the old session's identity as unknown.
    bool unknown_session_identity = false;
    /// The outcome check after a lost COMMIT sends a terminate statement the server refuses.
    bool fail_recheck_terminate = false;
    /// The outcome check of a write of the binary layout after a lost COMMIT does not end the old session (as when it
    /// has not ended yet): only the owner scope's lock tells it the old transaction is over.
    bool recheck_skip_terminate = false;
    /// The same check does not wait for the owner scope's lock either (the status may then be read while the old
    /// transaction is still at work).
    bool recheck_skip_lock = false;
    /// The same check sees the old session as waiting for a synchronous standby to acknowledge its COMMIT.
    bool recheck_old_session_waits_for_sync_replication = false;
    /// The status the check after a lost COMMIT of a write of the binary layout reads for the old transaction,
    /// replaced by this value.
    std::optional<std::string> recheck_transaction_status;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    /// Statements a write of the binary layout sends in its first batch right after the session-level hold of the
    /// owner's lock and before its transaction begins. Only in a testing build.
    std::vector<std::string> first_batch_after_session_hold;
#endif
    /// A write of the binary layout runs this after its rows were sent (without a pipeline) or queued (with one) and
    /// before its COMMIT is.
    std::function<void()> before_commit_statement;
};

}  // namespace detail

/**
 * Durable owner-scoped ProgramTransitionStore backed by PostgreSQL.
 *
 * Every publication executes in one PostgreSQL transaction and locks the
 * affected run/lineage heads before validating their compare-and-swap state.
 * Exact retries are idempotent and a failed validation or SQL operation leaves
 * every prior head, log, generation, capsule, and lease unchanged.
 *
 * Roles. A role that writes the older record format needs SELECT, INSERT, UPDATE and DELETE on the tables of that
 * format and creates them when they are missing (so it needs CREATE on the schema the first time only). Opening such a
 * store never creates a table of the newer layout, but when the database already holds those tables the role needs
 * SELECT on the newer layout's header and codec-profile tables too: without it the open is refused with a typed error
 * that names the privilege, instead of a raw server message. A role that writes the newer format also needs
 * CREATE on the schema the first time, to create the tables, and DML on every one of them.
 *
 * Connection. A store of the newer write format holds a session-level advisory lock from just before its write's
 * transaction begins until the transaction has taken the same lock at transaction level, so that the transaction's
 * snapshot is taken after the lock is granted; both must reach one server session. The connection string must name
 * a server session of the store's own: a direct connection, or a pooler in session mode. A pooler in transaction mode
 * (or statement mode) may send the two to different server sessions and is not supported for that format.
 *
 * A child made by fork opens a store of its own: the copy it inherited refuses
 * every operation, synchronous or awaitable, with StoreOpenedInAnotherProcess,
 * and destroying or assigning to the copy leaves the parent's connection alone.
 */
class NEOGRAPH_PROGRAM_API PostgreSQLProgramTransitionStore final
    : public SyncProgramTransitionStore {
public:
    static std::int64_t default_write_format() noexcept;

    /** Store-level configuration options. */
    struct Options {
        /**
         * Maximum number of runs whose last parsed ProgramRunRecord is kept in
         * memory while its stored bytes are unchanged. Least-recently-used
         * entries are evicted when the cache is full; 0 disables the cache.
         */
        std::size_t run_record_cache_capacity = 256;

        /**
         * Maximum number of runs whose last published head this instance remembers for
         * ProgramTransitionStore::own_head_hint; 0 disables the hint. Least-recently-used entries are
         * evicted when the table is full.
         */
        std::size_t own_head_hint_capacity = 256;

        /**
         * Maximum number of run generations kept in memory. A stored generation never changes, and a reader
         * compares what it takes from the cache with the lineage head that names it; 0 disables the cache.
         */
        std::size_t generation_cache_capacity = 256;

        /**
         * A publication reads the rows it will lock (lineage heads, run heads with their execution lease, relation
         * heads and rows) in at most four ordered statements before it validates, and the validator finds them
         * already read. A row that the publication's typed parts do not name is read, locked, when the validator asks,
         * as before; late_lock_count() counts those reads. False sends one statement per question, as earlier
         * versions did; for intact stored rows the verdicts and the stored rows are the same either way. On either path,
         * a transaction that ends with the connection still in pipeline mode, or not idle outside a transaction,
         * resets the connection.
         */
        bool batched_publication = true;

        /**
         * With batched_publication, the statements of a publication are sent in two pipelines (libpq pipeline mode,
         * libpq 14 or later): BEGIN, the owner lock and the read groups; then the writes and COMMIT, each pipeline
         * with one synchronization point and one round trip. A statement that fails rolls the transaction back and
         * throws, and so does a COMMIT that the server answered as a rollback. The COMMIT goes out with the writes,
         * before any write is answered: when the connection is lost, or sending or flushing fails without a server
         * statement error, after a publication began sending its COMMIT and before the answer was read, the store
         * fences the old session on a new session, takes the owner lock, and checks the outcome once with the
         * validator (AlreadyPresent returns Published, Conflict returns Conflict, Proceed throws because the
         * publication did not commit, and an undecided check throws ProgramTransitionOutcomeUnknown).
         * False, or a libpq without pipeline mode, sends the same statements one after the other, with the same
         * results.
         */
        bool use_pipeline = true;

        /**
         * With batched_publication, how many times a publication is decided again after another writer inserted a row
         * it inserts because it found it absent (the owner lock makes that unreachable; a writer without it can reach
         * it). The transaction is rolled back and the publication runs again against what is stored; when it loses
         * the race this many times it returns Conflict, which the caller answers by reading the stored head again. 0
         * returns Conflict at the first loss.
         */
        std::size_t lost_race_replans = 1;

        /**
         * Record storage layout format written by this store instance. Defaults to `default_write_format()`.
         */
        std::int64_t write_format = default_write_format();
    };

    explicit PostgreSQLProgramTransitionStore(std::string connection_string);
    PostgreSQLProgramTransitionStore(std::string connection_string, Options options);
    PostgreSQLProgramTransitionStore(PostgreSQLProgramTransitionStore&&) noexcept;
    PostgreSQLProgramTransitionStore& operator=(PostgreSQLProgramTransitionStore&&) noexcept;
    PostgreSQLProgramTransitionStore(const PostgreSQLProgramTransitionStore&) = delete;
    PostgreSQLProgramTransitionStore& operator=(const PostgreSQLProgramTransitionStore&) = delete;
    ~PostgreSQLProgramTransitionStore() override;

    /// For tests only: sets the hooks a publication of this store runs. Pass null to remove them.
    void set_publication_test_hooks(std::shared_ptr<detail::PublicationTestHooks> hooks);

    /// The number of statements this store has sent on its connection, one per statement.
    std::uint64_t statements_sent() const noexcept;
    /// The number of pipeline synchronization points this store has flushed on its connection.
    std::uint64_t pipeline_syncs_sent() const noexcept;
    /// The number of reads that took a row lock the publication's read groups had not taken: the lock order of
    /// batched_publication was not the whole order of that publication.
    std::uint64_t late_lock_count() const noexcept;
    /// The server process id of the store's open connection (empty when it has none), for a test that looks it up in
    /// pg_locks or pg_stat_activity.
    std::vector<int> connection_backend_pids() const;

    std::string process_coordination_key() const override;
    std::optional<ProgramOwnHeadHint> own_head_hint(std::string_view owner_scope,
                                                    std::string_view run_id) const override;
    void forget_own_head(std::string_view owner_scope, std::string_view run_id) const noexcept override;

    std::optional<ProgramRunPublicationHead> load_run_publication_head_sync(
        std::string_view owner_scope, std::string_view run_id) const override;
    std::optional<ProgramCommandPublicationHead> load_command_publication_head_sync(
        std::string_view owner_scope, std::string_view run_id) const override;

    std::optional<ProgramRunRecord> load_sync(std::string_view owner_scope,
                                         std::string_view run_id) const override;
    std::optional<ProgramJournalRecord> latest_sync(std::string_view owner_scope,
                                                std::string_view run_id) const override;
    std::vector<ProgramEvent> load_events_sync(std::string_view owner_scope,
                                           std::string_view run_id,
                                           std::uint64_t after_sequence = 0) const override;
    std::vector<ProgramEffectOutboxEntry> load_effects_sync(
        std::string_view owner_scope,
        std::string_view run_id,
        std::uint64_t after_sequence = 0) const override;
    std::vector<ProgramJavaScriptCommandJournalEntry> load_javascript_commands_sync(
        std::string_view owner_scope,
        std::string_view run_id,
        std::uint64_t after_sequence = 0) const override;
    std::vector<ProgramContextPublication> load_context_publications_sync(
        std::string_view owner_scope,
        std::string_view run_id,
        std::uint64_t after_sequence = 0) const override;
    std::vector<HookOutboxEntry> load_hook_outbox_entries_sync(
        std::string_view owner_scope, std::string_view run_id) const override;
    void verify_stored_history_sync(std::string_view owner_scope,
                                    std::string_view run_id) const override;
    std::vector<ProgramChildSynthesisRecord> load_child_syntheses_sync(
        std::string_view owner_scope, std::string_view run_id) const override;
    std::optional<MigrationPlan> load_migration_plan_sync(
        std::string_view owner_scope, std::string_view run_id) const override;
    std::optional<ProgramRunLineage> load_lineage_sync(
        std::string_view owner_scope, std::string_view lineage_id) const override;
    std::optional<ProgramRunLineage> load_run_lineage_sync(
        std::string_view owner_scope, std::string_view run_id) const override;
    std::optional<ProgramRunLineage> load_lineage_head_sync(
        std::string_view owner_scope,
        std::string_view lineage_id,
        std::string_view head_id) const override;
    std::optional<ProgramRunGeneration> load_generation_sync(
        std::string_view owner_scope,
        std::string_view lineage_id,
        std::uint64_t generation) const override;
    std::optional<ProgramTransitionPublication> load_generation_initial_publication_sync(
        std::string_view owner_scope,
        std::string_view lineage_id,
        std::uint64_t generation) const override;
    std::optional<GraphMigrationCapsule> load_graph_migration_capsule_sync(
        std::string_view owner_scope,
        std::string_view source_run_id,
        std::string_view source_lineage_head_id) const override;
    std::optional<ProgramExecutionLease> load_execution_lease_sync(
        std::string_view owner_scope, std::string_view run_id) const override;

    std::optional<ProgramChildRelationHead> load_child_relation_head_sync(
        std::string_view owner_scope, std::string_view parent_run_id) const override;
    std::optional<ProgramChildRelation> load_child_relation_sync(
        std::string_view owner_scope, std::string_view parent_run_id,
        std::string_view child_run_id) const override;
    std::vector<ProgramChildRelation> load_child_relations_sync(
        std::string_view owner_scope, std::string_view parent_run_id, bool open_only) const override;
    ProgramChildRelationOutcome insert_child_relation_sync(
        std::string_view owner_scope, std::string_view parent_run_id,
        std::uint64_t expected_parent_fence, ProgramChildRecord child) override;
    ProgramChildRelationOutcome update_child_relation_sync(
        std::string_view owner_scope, std::string_view parent_run_id,
        std::uint64_t expected_parent_fence, std::optional<std::uint64_t> expected_row_version,
        ProgramChildRecord next) override;
    ProgramTransitionPublishResult compare_publish_sync(
        std::string_view owner_scope,
        std::string_view expected_journal_head,
        std::uint64_t expected_fence,
        ProgramTransitionPublication publication) override;
    ProgramTransitionPublishResult compare_publish_execution_sync(
        std::string_view owner_scope,
        std::string_view expected_journal_head,
        std::uint64_t expected_fence,
        ProgramTransitionPublication publication,
        std::optional<ProgramExecutionLease> expected_lease,
        std::optional<ProgramExecutionLease> next_lease) override;
    ProgramTransitionPublishResult compare_publish_graph_safe_point_sync(
        std::string_view owner_scope,
        std::string_view expected_journal_head,
        std::uint64_t expected_fence,
        ProgramTransitionPublication publication,
        const ProgramGraphSafePointEvidence& evidence,
        const GraphMigrationCapsule& capsule,
        const ProgramExecutionLease& execution_lease) override;
    ProgramTransitionPublishResult compare_publish_takeover_sync(
        std::string_view owner_scope,
        std::string_view run_id,
        std::string_view expected_journal_head,
        std::uint64_t expected_fence) override;
    ProgramTransitionPublishResult compare_publish_takeover_execution_sync(
        std::string_view owner_scope,
        std::string_view run_id,
        std::string_view expected_journal_head,
        std::uint64_t expected_fence,
        ProgramExecutionLease expected_lease) override;
    std::vector<ProgramPublicationMemberResult> compare_publish_batch_sync(
        std::vector<ProgramPublicationCall> calls) override;
    [[nodiscard]] ProgramTransitionGcResult collect_garbage_sync(
        std::string_view owner_scope, const ProgramTransitionGcOptions& options = {});

    /// Optionally re-encodes finished legacy-format runs, lineages, and closed child-relation streams under
    /// `owner_scope` into current binary-format segments and atomically deletes their migrated legacy rows, leaving
    /// live/leased/seeded streams intact.
    [[nodiscard]] ProgramTransitionLegacyReencodeResult reencode_finished_legacy_sync(
        std::string_view                        owner_scope,
        const ProgramTransitionLegacyReencodeOptions& options = {});

protected:
    /** libpq blocks for long: an awaited operation runs on a thread of the bounded pool (#556). */
    bool offloads() const noexcept override;

private:
    ProgramTransitionPublishResult compare_publish_takeover_impl(
        std::string_view owner_scope,
        std::string_view run_id,
        std::string_view expected_journal_head,
        std::uint64_t expected_fence,
        const ProgramExecutionLease* expected_lease);
    ProgramTransitionPublishResult compare_publish_impl(
        std::string_view owner_scope,
        std::string_view expected_journal_head,
        std::uint64_t expected_fence,
        ProgramTransitionPublication publication,
        const ProgramGraphSafePointEvidence* evidence,
        const GraphMigrationCapsule* capsule,
        const ProgramExecutionLease* expected_lease,
        const ProgramExecutionLease* next_lease);

    struct Impl;
    std::unique_ptr<Impl> impl_;
    friend struct detail::PostgresStoreTestAccess;
};

}  // namespace neograph::program

/**
 * @file program/sqlite_transition_store.h
 * @brief SQLite-backed atomic Program transition publication.
 */
#pragma once

#include <neograph/program/transition_store.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace neograph::program {

namespace detail {
struct PreparedPublicationCall;
struct SqliteStoreShadowAccess;
}  // namespace detail

/**
 * Durable owner-scoped ProgramTransitionStore.
 *
 * Each publication is stored as one canonical immutable blob and committed in
 * one SQLite transaction.  The blob boundary deliberately mirrors the
 * backend-neutral publication contract: a restart can expose either the
 * previous complete publication or the next complete publication, never a
 * partially written run/journal/event/effect set.
 *
 * Other store instances, in this process or another, may open and write the
 * same database file. A change of stored rows by anything else while a store
 * is open (a restore into the live file, SQL by hand) is followed only by
 * the decoded frames the store keeps, which it compares with the stored
 * bytes after another connection changed the file; the run generation cache
 * and the own-head hints do not follow it. The head records of a run that
 * the store keeps beside those frames answer the run's head reads (the run,
 * its latest journal record, its publication heads, its execution lease and
 * the head a write of the run is checked against) only while no other
 * connection has committed to the file since they were read or written and
 * the run's stored head reference is unchanged; such a read fetches no
 * stored segment and compares no stored bytes. A head segment changed
 * without a commit by another connection (damaged media, a write through the
 * store's own connection) is therefore not seen by those reads; it is seen
 * by a read that the kept records do not answer: after another connection
 * commits, after the records are evicted or the run's head moves, and by any
 * other store instance on the file. Not supported: a database file replaced
 * on disk under an open store, and writes through the store's own connection
 * outside this interface. Every statement of the binary record layout names
 * the `main` schema, so a temporary table of the same name on the connection
 * is never read or written in its place. A store that writes the older
 * layout answers a few reads from it in two or more autocommit statements
 * (the JavaScript commands, the context publications, the hook outbox
 * entries and the stored-history verification); a commit by another
 * connection between those statements is read across two states, which the
 * append-only logs they read make harmless.
 */
class NEOGRAPH_PROGRAM_API SQLiteProgramTransitionStore final
    : public SyncProgramTransitionStore {
public:
    /** SQLite journal mode configured when opening the transition store connection. */
    enum class JournalMode {
        /**
         * Write-Ahead Logging (`PRAGMA journal_mode = WAL`). Default mode;
         * paired with `PRAGMA synchronous = FULL` so every committed
         * publication is durable.
         */
        Wal,
        /**
         * Classic rollback journal (`PRAGMA journal_mode = DELETE`), also
         * paired with `PRAGMA synchronous = FULL` so every committed
         * publication is durable.
         */
        Rollback,
    };

    static std::int64_t default_write_format() noexcept;

    /** Store-level configuration options. */
    struct Options {
        using JournalMode = SQLiteProgramTransitionStore::JournalMode;

        /**
         * Maximum number of runs whose last parsed ProgramRunRecord is kept in
         * memory while its stored bytes are unchanged. Least-recently-used
         * entries are evicted when the cache is full; 0 disables the cache.
         * A store that writes the binary record layout may also hold a run's
         * head records with the decoded frames it keeps, bounded by the
         * declared kept-scopes budget and not by this capacity: a read can
         * return a record that shares its storage with them. The command
         * journal entries such a store decodes are shared between reads of the
         * same stored bytes the same way, within a separate bound of the same
         * declared size, so the two together hold up to twice that budget.
         */
        std::size_t run_record_cache_capacity = 256;

        /**
         * SQLite journal mode configured when the connection opens. Defaults to
         * `JournalMode::Wal` (`PRAGMA journal_mode = WAL`) on native hosts and
         * `JournalMode::Rollback` (`PRAGMA journal_mode = DELETE`) on WebAssembly
         * hosts (where WAL shared memory is unavailable). In both modes the store
         * sets `PRAGMA synchronous = FULL` so every committed publication is durable.
         */
#if defined(__EMSCRIPTEN__) || defined(__wasi__)
        JournalMode journal_mode = JournalMode::Rollback;
#else
        JournalMode journal_mode = JournalMode::Wal;
#endif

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
         * Record storage layout format written by this store instance. Defaults to `default_write_format()`.
         */
        std::int64_t write_format = default_write_format();

        /** The caps of one transaction of the commit queue (see `commit_queue`). */
        struct CommitQueueOptions {
            /// The most publications one transaction takes; at least 1.
            std::size_t max_batch_members = 0;
            /// The most bytes of publication text one transaction takes; at least 1. The first publication of a
            /// transaction is taken whatever its size.
            std::size_t max_batch_bytes = 0;
        };

        /**
         * Absent (the default): every publication commits alone, as without this option, and the store starts no
         * thread. Present, at write format 3 and in a build with threads: the asynchronous compare_publish and
         * compare_publish_execution of callers that publish concurrently share one transaction and one flush (the
         * batch of compare_publish_batch_sync), on a thread the store starts with the first such publication. A
         * transaction takes what was queued while the one before ran, in arrival order, up to the caps, and ends
         * before a run that would repeat; the caps split a transaction and never delay one. No caller is answered
         * before its transaction committed; a failed commit answers every caller of that transaction with its error.
         *
         * What a queued publication carries (its call, its text, the error it is answered with) is released by its
         * caller's coroutine when it ends after its answer, on the thread it ends on. Once the publication committed,
         * the run record it carries is shared with the store's run record cache: the cache's reference to it, and to
         * the earlier record of the run that it replaces, may be the last, and is then released where the cache lets
         * go of it (for a queued publication on the store's thread), as without the option. A caller whose call was
         * queued cannot withdraw it: if its coroutine is destroyed before its answer (its HostLoop was destroyed), the
         * publication is still made (committed, refused, or failed with its transaction), its answer is dropped, and
         * what it carries is released by the thread of a later publication that reaches the queue, or by the store's
         * destruction.
         *
         * A caller that is not on a HostLoop keeps work on its executor until it is answered: its execution context
         * must outlive the call, as for a call handed to a pool; a context destroyed while its publication is queued
         * is outside this contract. A store is not moved while publications are queued or in flight. The synchronous
         * operations, the calls made while detail::InlineStoreCalls is active (the synchronous Program API), the
         * reads, the takeovers, the graph safe points and the relation writes are not queued: they take the store's
         * lock between transactions. The store's destructor waits for the transaction in flight; publications still
         * queued, and those that reach the queue while it waits, are answered with ProgramTransitionStoreClosed (the
         * store outlives every call made on it, as without the option). Throws std::invalid_argument when a cap is 0.
         */
        std::optional<CommitQueueOptions> commit_queue;
    };

    explicit SQLiteProgramTransitionStore(std::string database_path);
    SQLiteProgramTransitionStore(std::string database_path, Options options);
    SQLiteProgramTransitionStore(SQLiteProgramTransitionStore&&) noexcept;
    SQLiteProgramTransitionStore& operator=(SQLiteProgramTransitionStore&&) noexcept;
    SQLiteProgramTransitionStore(const SQLiteProgramTransitionStore&) = delete;
    SQLiteProgramTransitionStore& operator=(const SQLiteProgramTransitionStore&) = delete;
    ~SQLiteProgramTransitionStore() override;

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
    std::vector<ProgramEffectOutboxEntry>
    load_effects_sync(std::string_view owner_scope,
                 std::string_view run_id,
                 std::uint64_t after_sequence = 0) const override;
    std::vector<ProgramJavaScriptCommandJournalEntry>
    load_javascript_commands_sync(std::string_view owner_scope,
                             std::string_view run_id,
                             std::uint64_t after_sequence = 0) const override;
    std::vector<ProgramContextPublication> load_context_publications_sync(
        std::string_view owner_scope,
        std::string_view run_id,
         std::uint64_t    after_sequence = 0) const override;
    std::vector<HookOutboxEntry> load_hook_outbox_entries_sync(
        std::string_view owner_scope, std::string_view run_id) const override;
    void verify_stored_history_sync(std::string_view owner_scope,
                                    std::string_view run_id) const override;
    std::vector<ProgramChildSynthesisRecord> load_child_syntheses_sync(
        std::string_view owner_scope, std::string_view run_id) const override;
    std::optional<MigrationPlan> load_migration_plan_sync(std::string_view owner_scope,
                                                     std::string_view run_id) const override;
    std::optional<ProgramRunLineage> load_lineage_sync(std::string_view owner_scope,
                                                    std::string_view lineage_id) const override;
    std::optional<ProgramRunLineage> load_run_lineage_sync(std::string_view owner_scope,
                                                       std::string_view run_id) const override;
    std::optional<ProgramRunLineage> load_lineage_head_sync(std::string_view owner_scope,
                                                        std::string_view lineage_id,
                                                        std::string_view head_id) const override;
    std::optional<ProgramRunGeneration> load_generation_sync(std::string_view owner_scope,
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
        std::string_view owner_scope,
        std::string_view run_id) const override;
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
    ProgramTransitionPublishResult
    compare_publish_sync(std::string_view owner_scope,
                    std::string_view expected_journal_head,
                    std::uint64_t expected_fence,
                    ProgramTransitionPublication publication) override;
    /**
     * At write format 3, the members are published in ONE transaction (one flush), in order, each inside its own
     * savepoint and each against what the earlier members left. A member's own refusal (its verdict Stale, Conflict
     * or AlreadyPresent, or a typed refusal of its plan or of its data) is rolled back to its savepoint and answered
     * to that member alone; the others go on. Any other error raised before the commit returned, the commit's
     * included, answers every member with that error and keeps none: no member gets a verdict before the commit
     * returned. A commit error does not say whether the commit reached the log (as for a single publication): a reopen
     * may find the batch whole. Nothing after the commit returned can fail a member: what the store holds in memory
     * for each member is prepared before the commit, so a member whose rows are durable is answered Published. A
     * member whose run, lineage or parent relations are still in the older record layout is refused alone, with the
     * error a single publication gets. At write format 2, one call per member.
     *
     * The call itself throws, and answers no member, when the batch is empty or publishes a run twice
     * (std::invalid_argument), when it is made from inside a callback of this store on the same thread
     * (detail::sqlite_v3::SqliteV3Error, ReentrantStoreCall), and when memory runs out before the first member is read
     * (std::bad_alloc). The call sets no bound of its own: it holds every member's arguments, and for every published
     * member its planned rows and the stored rows it read, until the commit, and it holds the store's lock for the whole
     * batch, so the caller bounds the number of members and their bytes.
     */
    std::vector<ProgramPublicationMemberResult> compare_publish_batch_sync(
        std::vector<ProgramPublicationCall> calls) override;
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

    /// Collects unreferenced segment frames and orphaned segments under `owner_scope` after applying any requested
    /// stream retirements, guarded by durable `gc_epoch` fencing and legacy-writer / checked-edge gates.
    [[nodiscard]] ProgramTransitionGcResult collect_garbage_sync(
        std::string_view                  owner_scope,
        const ProgramTransitionGcOptions& options = {});

    /// Optionally re-encodes finished legacy-format runs, lineages, and closed child-relation streams under
    /// `owner_scope` into current binary-format segments and atomically deletes their migrated legacy rows, leaving
    /// live/leased/seeded streams intact.
    [[nodiscard]] ProgramTransitionLegacyReencodeResult reencode_finished_legacy_sync(
        std::string_view                        owner_scope,
        const ProgramTransitionLegacyReencodeOptions& options = {});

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
    // The batch of compare_publish_batch_sync after its preparation of each member, and the commit queue's entry to it
    // (the queue prepares each publication on its caller's thread).
    std::vector<ProgramPublicationMemberResult> compare_publish_prepared_batch(
        std::vector<detail::PreparedPublicationCall> members);
    static std::vector<ProgramPublicationMemberResult> run_prepared_batch(
        SyncProgramTransitionStore& store, std::vector<detail::PreparedPublicationCall> members);
    struct Impl;
    std::unique_ptr<Impl> impl_;
    friend struct detail::SqliteStoreShadowAccess;
};

}  // namespace neograph::program

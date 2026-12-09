/**
 * @file graph/sqlite_checkpoint.h
 * @brief SQLite-backed CheckpointStore — single-file persistence for embedded
 *        and single-process deployments.
 *
 * Mirrors `PostgresCheckpointStore`'s schema and semantics so swapping the
 * backend is a one-line change at the call site:
 *
 *   auto store = std::make_shared<SqliteCheckpointStore>("/var/lib/neograph.db");
 *
 * vs. the Postgres variant:
 *
 *   auto store = std::make_shared<PostgresCheckpointStore>(
 *       "postgresql://user:pass@host/db");
 *
 * Both implement the same `CheckpointStore` interface with identical
 * dedup behaviour: channel values are stored once per (thread, channel,
 * version) triple by an `INSERT ... ON CONFLICT` that writes nothing when the
 * triple holds the same text and reports the stored text when it holds
 * another; a value that is not the same value (see "Contract for a store
 * that keeps channel values apart from the row" in checkpoint.h) is stored in
 * `neograph_checkpoint_blob_variants` under an id made from the text it is
 * stored as (`sha256:` and the SHA-256 digest), and the checkpoint that holds it
 * names the id, so every checkpoint reads back the value it saved. The store
 * needs SQLite 3.35.0 or later: an older SQLite fails the build's configure,
 * and an older library loaded at run time makes the constructor throw
 * SqliteLibraryTooOld before anything is opened. The schema
 * uses the same `neograph_*` table prefix so a sqlite_dump → psql
 * import migration path is conceivable (though not implemented).
 *
 * ## When to pick SQLite over Postgres
 *
 * SQLite wins when:
 *   - The deployment is single-process (no multi-host coordination).
 *   - The target is embedded / edge / a desktop CLI tool — no DB
 *     server to provision.
 *   - Operational simplicity beats raw concurrency: SQLite serialises
 *     writers but is faster than Postgres for low-throughput durable
 *     state because there's no network hop.
 *
 * Postgres wins when multiple agent processes share state, when
 * checkpoint volume is high enough that WAL + fsync cost matters, or
 * when an external operator wants to inspect/manage state with their
 * existing PG tooling.
 *
 * ## Concurrency
 *
 * The connection is wrapped in a mutex; every public method holds it
 * for the duration of its work. SQLite's own thread-safety mode is set
 * to "serialized" by default in libsqlite3, so this mutex is belt-and-
 * suspenders against concurrent statement preparation. WAL journal
 * mode is enabled at construction so reads don't block other reads.
 *
 * ## A child made by fork
 *
 * SQLite does not allow a connection to be used, or closed, in a process
 * other than the one that opened it. The copy of a store that a child made
 * by fork inherits refuses every operation, synchronous or asynchronous,
 * with StoreOpenedInAnotherProcess before it touches the connection, takes
 * a lock of the store, or hands work to the commit queue or to the
 * checkpoint pool; an asynchronous operation is refused where it is
 * awaited, on the caller's thread, and never waits. Destroying the copy
 * calls nothing of SQLite, joins no thread and takes no lock: the
 * connection and the commit queue's state stay as the child inherited them
 * until it execs or exits. A child opens a new store of its own.
 */
#pragma once

#include <neograph/api.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/store_opened_in_another_process.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// Forward-declare so this header doesn't drag the sqlite3 C header
// into every TU that includes it.
struct sqlite3;

namespace neograph::graph {

namespace detail {
struct CheckpointDeltaAccess;
struct CheckpointSaveDelta;
struct SqliteDeltaImpl;
struct SqliteTxObserver;
struct SqliteCheckpointStatementCache;
}

namespace test_access {
class SqliteCheckpointStoreTestAccess;
struct SqliteCommitQueueTestHooks;
}

/// A write that a SqliteCheckpointStore with a commit queue had queued and not yet started when the store was
/// destroyed. Nothing of that write was stored.
class NEOGRAPH_API SqliteCheckpointStoreClosed final : public CheckpointException {
public:
    SqliteCheckpointStoreClosed();
};

/// The SQLite library loaded at run time is older than the one the store needs, so the store does not open. Both
/// numbers are SQLite version numbers (`sqlite3_libversion_number()`: major * 1000000 + minor * 1000 + patch).
class NEOGRAPH_API SqliteLibraryTooOld final : public CheckpointException {
public:
    SqliteLibraryTooOld(int loaded_version, int required_version);
    int loaded_version() const noexcept { return loaded_; }
    int required_version() const noexcept { return required_; }

private:
    int loaded_;
    int required_;
};

/**
 * @brief Persistent CheckpointStore backed by a SQLite database file.
 *
 * Construct with a filesystem path. ":memory:" works too for tests.
 * The DB file is created if missing; the schema is materialised on
 * first connect via `CREATE TABLE IF NOT EXISTS`. A thread's checkpoints
 * are ordered by save (`save_seq`), as in the PostgreSQL store.
 */
class NEOGRAPH_API SqliteCheckpointStore : public CheckpointStore {
public:
    /// SQLite journal mode configured when the connection opens.
    enum class JournalMode {
        /// Write-Ahead Logging (`PRAGMA journal_mode = WAL`), paired with `PRAGMA synchronous = FULL`.
        Wal,
        /// Classic rollback journal (`PRAGMA journal_mode = DELETE`), paired with `PRAGMA synchronous = FULL`.
        Rollback,
    };

    // Called after BEGIN IMMEDIATE has acquired the SQLite writer and before
    // any checkpoint mutation. Throw to roll the transaction back. Runs while
    // the store's write lock (`db_mutex_`) is held; the guard may inspect the
    // passed `sqlite3*` connection directly without starting another
    // transaction, and must not call back into the store.
    using WriteGuard = std::function<void(sqlite3*, const std::string& thread_id)>;
    // Called inside raise_fence while the store's write lock (`db_mutex_`) and
    // BEGIN IMMEDIATE transaction are held; must not call back into the store.
    using RaiseGuard = std::function<void(const std::string& owner_scope,
                                          const std::string& run_id,
                                          std::uint64_t min_fence)>;
    // Called before acquiring db_mutex_ / BEGIN IMMEDIATE on a checkpoint write.
    using BeforeWriteHook = std::function<void(const std::string& thread_id,
                                               const CheckpointWriteFence& fence)>;

    /// The commit queue, which every store has unless it is given CommitQueueOptions::off(): the asynchronous pending
    /// writes and step commits that callers issue while an earlier transaction of the store runs share one
    /// transaction and one flush. One drain, on a thread of the store, takes the writes queued so far in arrival
    /// order, up to the caps, and runs them in one BEGIN IMMEDIATE ... COMMIT, each inside its own SAVEPOINT. A lone
    /// write starts at once, alone: nothing waits for a second one, and there is no timer, so a lone writer commits
    /// as many transactions as without the queue.
    ///
    /// Each write keeps its own checks at its turn: the write fence against the fence stored at that moment (an
    /// earlier write of the batch may have raised it), the WriteGuard, and the checks of its own body (a step
    /// commit's managed-budget journal and lease). A refusal by any of them is that write's own: it is rolled back
    /// to its SAVEPOINT (with the fence it raised), its caller gets its error, and the others go on. Which errors
    /// fail the whole batch is decided by their type, not by which write they concern: std::bad_alloc from any part
    /// of a write (its WriteGuard included), and the error (a std::runtime_error) that the store raises for a status
    /// SQLite returns to any statement of the batch, busy included: BEGIN, a write's SAVEPOINT, its statements, its
    /// RELEASE or ROLLBACK TO, the COMMIT. That holds also for a status that one write's own data causes, such as a
    /// value longer than the connection's length limit. A WriteGuard that ends the transaction fails the batch too.
    /// Every other error that a write's fence check, its WriteGuard or its body throws is that write's refusal. When
    /// the batch fails, every write in it gets the batch's error, a refusal included (it may rest on what an earlier
    /// write of the batch did, which the batch's rollback took back), and none is kept. A failed COMMIT is never
    /// retried; as for a single write, the error does not say whether the commit reached the log. Every caller is
    /// answered after the shared COMMIT returned and the store's lock was released, in arrival order. A write issued
    /// after its caller was answered (a step commit after its branch writes) is in a later batch. A caller that stops
    /// waiting after it issued its write may find it stored. A write that cannot be queued (an allocation fails while
    /// it is being queued), or whose drain's thread cannot be started, is answered with that error and nothing of it
    /// is stored; the next write is queued and starts the drain as if that one had not come.
    ///
    /// The queue's state and the drain's thread are made by the store's first queued write, and the thread is joined
    /// by the destructor: a store that makes no asynchronous write allocates nothing for the queue and starts no
    /// thread. The drain does not run on the checkpoint pool, which offers only a call that keeps its caller's
    /// executor busy until the work ends and would hold the first caller until the queue is empty; moving it there
    /// needs a post that no caller awaits next to detail::run_on_blocking_pool, and the drain loop stays as it is.
    ///
    /// What the host keeps, and what it may rely on. The last owner may let go of the store once no call of it is
    /// in progress. A synchronous call is in progress until it returns. An asynchronous write is in progress from
    /// its call until its caller was answered: before the write reaches the queue the call runs the before-write
    /// hook and its checks on the caller's thread, so a call that has begun counts although nothing is queued yet.
    /// Once a write was answered, its caller may drop the last reference when it is resumed, on any thread of its
    /// executor, even before the thread that queued the write has returned from the store: a write is in the queue
    /// when that thread releases the queue's lock, and from then on that thread touches nothing of the store but the
    /// writes the queue gave it to release (below).
    ///
    /// Where what a write carries is released (its checkpoint and its native objects, its lease, its error, and a
    /// refusal of its own that its batch's error replaced): never on the drain's thread and never under the queue's
    /// lock, because neither the queue nor the drain ever lets go of the last reference to a write (nor of an error
    /// a write held). While the caller's coroutine is there, it holds the write, and the answer
    /// leaves the queue's reference for the coroutine's end to let go of: the write is released where the coroutine
    /// ends. A caller whose write was queued cannot withdraw it: if its coroutine is destroyed before its answer (its
    /// HostLoop was destroyed), the write is still made (stored, refused, or failed with its batch), its answer is
    /// dropped, and what it carries is released by the thread of a later write that reaches the queue, after that
    /// thread released the queue's lock, or by the store's destructor. A caller that is not on a HostLoop keeps work
    /// on its executor until it is answered: its execution context must outlive the call, as for a call handed to
    /// the checkpoint pool, and a context destroyed while its write is queued is outside this contract. A context
    /// that is only stopped meanwhile is not: the posted answer is destroyed with the context, and with it the
    /// caller's coroutine and what its write carries, on the thread that destroys the context.
    ///
    /// The destructor waits for the batch in flight and answers what is still queued with
    /// SqliteCheckpointStoreClosed; a write that reaches the queue after the destructor began is answered with it
    /// too and starts nothing (a call made while the store is destroyed is still the host's error: the store may be
    /// gone before the write reaches the queue). The destructor never runs on the drain's thread: the drain holds no
    /// reference to the store, it releases nothing a write carries, and no caller's coroutine ends on its thread (an
    /// answer is posted to the caller's executor or handed to its HostLoop; if that post fails, the caller is not
    /// resumed and its coroutine is unwound through its own executor).
    ///
    /// A child made by fork has a copy of the queue but not the drain's thread, and a thread of the parent may have
    /// held the queue's lock or the store's at the fork (a batch of the drain holds the store's). There a queued write
    /// is refused with StoreOpenedInAnotherProcess before it touches the queue, as every operation of the copy is (see
    /// the file's "A child made by fork"), and the copy's destructor leaves the copy of the queue as it is: it neither
    /// waits for the drain's thread nor takes the queue's lock.
    ///
    /// The synchronous operations, the other writes and the reads are not queued: they take the store's lock
    /// between batches. Only the exact SqliteCheckpointStore queues; a subclass keeps the calls of the base class. A
    /// build without threads has no queue: its asynchronous writes keep the base class's calls, which refuse there
    /// with SynchronousCheckpointStoreUnavailable. A store given CommitQueueOptions::off() runs the same statements
    /// as before the queue and has no thread; its asynchronous pending writes take one more coroutine frame each
    /// (two for one without a fence through the four-argument form), the overrides that forward to the base class.
    struct CommitQueueOptions {
        /// The caps every constructor gives the queue unless it is given others: the configuration whose cost
        /// for a lone writer was measured before the queue became the default.
        static constexpr std::size_t kDefaultMaxBatchMembers = 64;
        static constexpr std::size_t kDefaultMaxBatchBytes   = std::size_t{16} << 20;

        /// false: the store has no queue (off()).
        bool enabled = true;
        /// The most writes one transaction takes; at least 1.
        std::size_t max_batch_members = kDefaultMaxBatchMembers;
        /// The most payload bytes one transaction takes (a pending write's writes, command and sends; a step
        /// commit's channel values and metadata, as JSON text); at least 1. The first write of a batch is taken
        /// whatever its size.
        std::size_t max_batch_bytes = kDefaultMaxBatchBytes;

        /// A store without the queue: every asynchronous write commits alone, as before the queue, and the store
        /// starts no thread. The caps are not read.
        static constexpr CommitQueueOptions off() noexcept {
            CommitQueueOptions options;
            options.enabled = false;
            return options;
        }
    };

    /// Store-level configuration options.
    struct Options {
        std::chrono::milliseconds busy_timeout = std::chrono::seconds(5);
#if defined(__EMSCRIPTEN__) || defined(__wasi__)
        JournalMode journal_mode = JournalMode::Rollback;
#else
        JournalMode journal_mode = JournalMode::Wal;
#endif
        WriteGuard           write_guard{};
        RaiseGuard           raise_guard{};
        CommitQueueOptions   commit_queue{};
        CheckpointDurability durability = CheckpointDurability::PerStep;
    };

    /// @param db_path Filesystem path or ":memory:". Anything sqlite3_open accepts.
    /// @throws std::runtime_error on open or DDL failure.
    /// @throws SqliteLibraryTooOld when the SQLite library loaded at run time is older than
    ///         required_library_version(); nothing is opened.
    explicit SqliteCheckpointStore(const std::string& db_path);
    SqliteCheckpointStore(const std::string& db_path, Options options);
    /// Configure how long writes wait for a competing SQLite writer, and how
    /// long opening waits for another store or process opening or migrating
    /// the same database at the same moment.
    SqliteCheckpointStore(const std::string& db_path,
                          std::chrono::milliseconds busy_timeout);
    SqliteCheckpointStore(const std::string& db_path,
                          std::chrono::milliseconds busy_timeout,
                          WriteGuard write_guard);
    SqliteCheckpointStore(const std::string& db_path,
                          std::chrono::milliseconds busy_timeout,
                          WriteGuard write_guard,
                          RaiseGuard raise_guard);
    /// The other constructors give the store the queue with the default caps (CommitQueueOptions{}); these two
    /// take its options, CommitQueueOptions::off() for a store without it. The busy timeout of the first is the
    /// one-argument constructor's.
    /// @throws std::invalid_argument when the queue is on and a cap of @p commit_queue is 0; nothing is opened.
    SqliteCheckpointStore(const std::string& db_path, CommitQueueOptions commit_queue);
    SqliteCheckpointStore(const std::string& db_path,
                          std::chrono::milliseconds busy_timeout,
                          WriteGuard write_guard,
                          RaiseGuard raise_guard,
                          CommitQueueOptions commit_queue);

    /// Waits for the batch in flight; writes still queued get SqliteCheckpointStoreClosed. Releases what the writes
    /// whose caller's coroutine was gone carried. The copy in a child made by fork does none of this and leaves the
    /// connection open (see the file's "A child made by fork").
    ~SqliteCheckpointStore() override;

    /// The oldest SQLite library the store opens on, as SQLite numbers its versions (the build's floor).
    static int required_library_version() noexcept;
    /// The SQLite library version currently loaded at run time (`sqlite3_libversion_number()`).
    static int loaded_library_version() noexcept;

    // sqlite3* is a unique resource — no copying or moving.
    SqliteCheckpointStore(const SqliteCheckpointStore&) = delete;
    SqliteCheckpointStore& operator=(const SqliteCheckpointStore&) = delete;

    bool supports_write_fence() const override { return true; }

    /// @note The guard runs while the store's write lock (`db_mutex_`) and
    ///       write transaction are held and must not call back into the store.
    void set_raise_guard(RaiseGuard raise_guard);
    void set_before_write_hook(BeforeWriteHook before_write_hook);

    void save(const Checkpoint& cp) override;
    void save(const Checkpoint& cp, const CheckpointWriteFence& fence) override;
    std::optional<Checkpoint> load_latest(const std::string& thread_id) override;
    std::optional<Checkpoint> load_by_id(const std::string& id) override;
    std::vector<Checkpoint> list(const std::string& thread_id,
                                  int limit = 100) override;
    void delete_thread(const std::string& thread_id) override;
    void delete_thread(const std::string& thread_id,
                       const CheckpointWriteFence& fence) override;

    // The asynchronous operations below that the store does not run itself are the base class's (the checkpoint
    // pool), reached after the check of a child's copy.
    asio::awaitable<void> save_async(const Checkpoint& cp) override;
    asio::awaitable<void> save_async(const Checkpoint& cp, CheckpointWriteFence fence) override;
    asio::awaitable<std::optional<Checkpoint>> load_latest_async(const std::string& thread_id) override;
    asio::awaitable<std::optional<Checkpoint>> load_by_id_async(const std::string& id) override;
    asio::awaitable<std::vector<Checkpoint>> list_async(const std::string& thread_id, int limit = 100) override;
    asio::awaitable<void> delete_thread_async(const std::string& thread_id) override;
    asio::awaitable<void> delete_thread_async(const std::string& thread_id, CheckpointWriteFence fence) override;

    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const PendingWrite& write) override;
    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const PendingWrite& write,
                    const CheckpointWriteFence& fence) override;
    asio::awaitable<void> put_writes_async(const std::string& thread_id,
                                           const std::string& parent_checkpoint_id,
                                           const PendingWrite& write) override;
    asio::awaitable<void> put_writes_async(const std::string& thread_id,
                                           const std::string& parent_checkpoint_id,
                                           const PendingWrite& write,
                                           CheckpointWriteFence fence) override;
    std::vector<PendingWrite> get_writes(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id) override;
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id) override;
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id,
                      const CheckpointWriteFence& fence) override;
    asio::awaitable<std::vector<PendingWrite>> get_writes_async(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id) override;
    asio::awaitable<void> clear_writes_async(const std::string& thread_id,
                                             const std::string& parent_checkpoint_id) override;
    asio::awaitable<void> clear_writes_async(const std::string& thread_id,
                                             const std::string& parent_checkpoint_id,
                                             CheckpointWriteFence fence) override;

    void commit_step(
        const Checkpoint& checkpoint,
        const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease = {},
        const std::string& clear_writes_parent_id = {}) override;
    void commit_step(
        const Checkpoint& checkpoint,
        const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
        const std::string& clear_writes_parent_id,
        const CheckpointWriteFence& fence) override;
    asio::awaitable<void> commit_step_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease = {},
        std::string clear_writes_parent_id = {}) override;
    asio::awaitable<void> commit_step_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
        std::string clear_writes_parent_id,
        CheckpointWriteFence fence) override;
    bool commits_step_atomically() const noexcept override;
    CheckpointDurability durability() const noexcept override;
    void commit_step_interior(
        const Checkpoint& checkpoint,
        const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease = {},
        const std::string& clear_writes_parent_id = {}) override;
    void commit_step_interior(
        const Checkpoint& checkpoint,
        const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
        const std::string& clear_writes_parent_id,
        const CheckpointWriteFence& fence) override;
    asio::awaitable<void> commit_step_interior_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease = {},
        std::string clear_writes_parent_id = {}) override;
    asio::awaitable<void> commit_step_interior_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
        std::string clear_writes_parent_id,
        CheckpointWriteFence fence) override;
    void sync_barrier() override;
    asio::awaitable<void> sync_barrier_async() override;

    std::uint64_t raise_fence(const std::string& owner_scope,
                              const std::string& run_id,
                              std::uint64_t min_fence) override;
    std::uint64_t load_fence(const std::string& owner_scope,
                             const std::string& run_id) override;
    asio::awaitable<std::uint64_t> raise_fence_async(std::string owner_scope,
                                                     std::string run_id,
                                                     std::uint64_t min_fence) override;
    asio::awaitable<std::uint64_t> load_fence_async(std::string owner_scope,
                                                    std::string run_id) override;

    /// Monotonic denial evidence, independent of retained checkpoint JSON.
    bool requires_managed_budget(const std::string& thread_id) override;
    asio::awaitable<bool> requires_managed_budget_async(std::string thread_id) override;

    std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
        const std::string& expected_checkpoint_commitment) override;
    std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
        const std::string& expected_checkpoint_commitment, const CheckpointWriteFence& fence) override;
    asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> acquire_managed_budget_lease_async(
        ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
        std::string expected_checkpoint_commitment) override;
    asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> acquire_managed_budget_lease_async(
        ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
        std::string expected_checkpoint_commitment, CheckpointWriteFence fence) override;
    ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
        std::uint64_t exact_claim_amount, const std::string& prepared_request_digest) override;
    ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
        std::uint64_t exact_claim_amount, const std::string& prepared_request_digest,
        const CheckpointWriteFence& fence) override;
    asio::awaitable<ManagedBudgetEffectReceipt> begin_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
        std::uint64_t exact_claim_amount, std::string prepared_request_digest) override;
    asio::awaitable<ManagedBudgetEffectReceipt> begin_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
        std::uint64_t exact_claim_amount, std::string prepared_request_digest,
        CheckpointWriteFence fence) override;
    void settle_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt& effect, sp::runtime::Result genuine_outcome,
        const UsageAccumulator::AuthoritySnapshot& authority) override;
    void settle_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt& effect, sp::runtime::Result genuine_outcome,
        const UsageAccumulator::AuthoritySnapshot& authority,
        const CheckpointWriteFence& fence) override;
    asio::awaitable<void> settle_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
        sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority) override;
    asio::awaitable<void> settle_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
        sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority,
        CheckpointWriteFence fence) override;
    void publish_managed_budget_checkpoint(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint) override;
    void publish_managed_budget_checkpoint(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint,
        const CheckpointWriteFence& fence) override;
    asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint) override;
    asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint,
        CheckpointWriteFence fence) override;
    void release_managed_budget_lease(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease) override;
    void release_managed_budget_lease(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const CheckpointWriteFence& fence) override;
    asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease) override;
    asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease,
        CheckpointWriteFence fence) override;
    /// The store does not publish shared-bank forks (the synchronous form throws, as the base class's does).
    asio::awaitable<void> publish_managed_budget_fork_async(
        Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork) override;
    asio::awaitable<void> publish_managed_budget_fork_async(
        Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork,
        CheckpointWriteFence fence) override;

    /// Drop and recreate checkpoint payload tables. Test-only utility.
    /// Managed-budget obligations, heads, effects and migration markers remain intact.
    void drop_schema();

    /// Number of distinct channel values currently held, second values of a
    /// (thread, channel, version) included. Mirrors
    /// `InMemoryCheckpointStore::blob_count()` and
    /// `PostgresCheckpointStore::blob_count()` so dedup tests can be
    /// written against the abstract interface uniformly.
    size_t blob_count();

private:
    enum class WriteFaultMode : std::uint8_t {
        None = 0,
        StopAfterCommittedTransactions,
        StopAfterWriteStatements,
    };
    struct QueuedWrite;
    struct CommitQueue;

    /// True in a process other than the one that opened the store: the copy that a child made by fork inherited.
    bool opened_in_another_process() const noexcept;
    /// Throws StoreOpenedInAnotherProcess there. Every public operation calls it first.
    void check_opened_in_this_process() const;

    void ensure_schema();
    void exec_ddl(const char* sql);
    struct DeltaSaveContext;
    /// Caller holds db_mutex_ and the guarded writer transaction.
    void save_locked(const Checkpoint& checkpoint, DeltaSaveContext* delta_ctx = nullptr);
    json publish_managed_budget_checkpoint_locked(
        const std::string& key,
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const Checkpoint& checkpoint,
        DeltaSaveContext* delta_ctx = nullptr);
    void clear_writes_locked(const std::string& thread_id,
                             const std::string& parent_checkpoint_id);
    void invoke_before_write_hook(const std::string& thread_id,
                                  const CheckpointWriteFence& fence);
    void invoke_raise_guard(const std::string& owner_scope,
                            const std::string& run_id,
                            std::uint64_t min_fence);
    void before_write_transaction_locked();
    void before_write_statement_locked();
    void after_write_statement_locked();
    void note_begin_write_transaction_locked() noexcept;
    void note_committed_write_transaction_locked() noexcept;
    void note_aborted_write_transaction_locked() noexcept;
    std::uint64_t committed_write_transactions_for_test() const noexcept;
    std::uint64_t executed_write_statements_for_test() const noexcept;
    void stop_writes_after_committed_transactions_for_test(std::uint64_t limit);
    void stop_writes_after_statements_for_test(std::uint64_t limit);
    void clear_write_fault_for_test() noexcept;
    /// The library version the open's check sees instead of the loaded one; 0 restores the loaded one.
    static void set_library_version_seen_for_test(int version) noexcept;

    // ── Commit queue (made by the first queued write) ───────────────────
    bool queues_writes() const noexcept;
    /// The queue's state, made on the first call (a store that queues writes only).
    CommitQueue& commit_queue_state();
    /// Caller holds db_mutex_ and the writer transaction; the fence was checked and the guard ran. The three texts
    /// are the write's writes, command and sends as stored.
    void insert_pending_write_locked(const std::string& thread_id,
                                     const std::string& parent_checkpoint_id,
                                     const PendingWrite& write,
                                     const std::string& writes_text,
                                     const std::string& command_text,
                                     const std::string& sends_text,
                                     const detail::SqliteTxObserver& obs);
    /// The body of a step commit inside its transaction: the checkpoint (or its managed publication) and the
    /// clearing of the parent's writes. Returns the managed head the lease is refreshed from after the COMMIT.
    json commit_step_locked(const Checkpoint& checkpoint,
                            const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
                            const std::string& lease_key,
                            const std::string& clear_writes_parent_id,
                            DeltaSaveContext* delta_ctx = nullptr);
    std::pair<std::optional<Checkpoint>, std::uint64_t> load_latest_with_token_impl(
        const std::string& thread_id);
    std::pair<std::optional<Checkpoint>, std::uint64_t> load_by_id_with_token_impl(
        const std::string& id);
    std::uint64_t save_with_delta_impl(const Checkpoint& cp,
                                       const CheckpointWriteFence* fence,
                                       const detail::CheckpointSaveDelta* delta,
                                       bool track_lineage);
    std::uint64_t commit_step_with_delta_impl(
        const Checkpoint& checkpoint,
        const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
        const std::string& clear_writes_parent_id,
        const CheckpointWriteFence* fence,
        const detail::CheckpointSaveDelta* delta,
        bool track_lineage,
        bool barrier = true);
    std::uint64_t publish_managed_budget_with_delta_impl(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const Checkpoint& checkpoint,
        const CheckpointWriteFence& fence,
        const detail::CheckpointSaveDelta* delta,
        bool track_lineage);
    asio::awaitable<std::uint64_t> run_commit_step_async_impl(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
        std::string clear_writes_parent_id,
        CheckpointWriteFence fence,
        std::shared_ptr<const detail::CheckpointSaveDelta> delta,
        bool track_lineage,
        bool barrier);
    asio::awaitable<std::uint64_t> commit_step_with_delta_async_impl(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
        std::string clear_writes_parent_id,
        CheckpointWriteFence fence,
        std::shared_ptr<const detail::CheckpointSaveDelta> delta,
        bool barrier = true);
    asio::awaitable<void> await_queued_write(std::shared_ptr<QueuedWrite> write);
    void enqueue_write(std::shared_ptr<QueuedWrite> write) noexcept;
    void drain_commit_queue();
    void drain_queued_batches();
    void run_queued_batch(std::vector<std::shared_ptr<QueuedWrite>>& batch);
    void answer_queued_write(std::shared_ptr<QueuedWrite> write, const std::function<void()>& post_hook,
                             const std::function<void()>& marked_hook) noexcept;
    void close_commit_queue() noexcept;
    void set_commit_queue_hooks_for_test(const test_access::SqliteCommitQueueTestHooks& hooks);
    std::uint64_t answered_queued_writes_for_test() const noexcept;
    bool defers_interior_commits() const noexcept;
    void ensure_sync_mode_locked(bool full);
    void note_committed_full_tx_locked(int changes_before) noexcept;
    void sync_barrier_locked();
    std::uint64_t synchronous_pragma_count_for_test() const noexcept;
    std::uint64_t statement_prepare_count_for_test() const noexcept;
    void          reset_statement_prepare_count_for_test() noexcept;

    using StatementCache = detail::SqliteCheckpointStatementCache;
    std::unique_lock<std::mutex> hold_commit_queue_lock_for_test();
    bool commit_queue_lock_is_free_for_test();
    bool commit_queue_made_for_test() const noexcept;
    std::size_t commit_queue_threads_for_test();

    /// The generation of the process that opened the connection (a fork handler changes it in every child made by
    /// fork), recorded before the connection is opened.
    std::uint64_t opened_generation_;
    /// RAII helper closes the connection on destruction. We hold the
    /// raw pointer so forward-declaration in the header works.
    sqlite3* db_ = nullptr;
    std::mutex db_mutex_;
    std::mutex hook_mutex_;
    WriteGuard write_guard_;
    RaiseGuard raise_guard_;
    BeforeWriteHook before_write_hook_;
    std::atomic<std::uint64_t> committed_write_transactions_{0};
    std::atomic<std::uint64_t> executed_write_statements_{0};
    WriteFaultMode             fault_mode_ = WriteFaultMode::None;
    std::uint64_t              fault_limit_ = 0;
    bool                       fault_latched_ = false;
    bool                       in_tracked_write_tx_ = false;
    bool                       schema_ready_ = false;
    JournalMode                journal_mode_ = Options{}.journal_mode;
    bool                       wal_active_ = false;
    CheckpointDurability       durability_   = CheckpointDurability::PerStep;
    bool                       sync_mode_is_full_ = true;
    std::atomic<bool>          has_unsynced_commits_{false};
    std::atomic<std::uint64_t> synchronous_pragma_count_{0};
    CommitQueueOptions         commit_queue_options_;
    // The queue's state, made by the first queued write (commit_queue_state()): a store that makes no asynchronous
    // write allocates nothing for it and starts no thread. The destructor closes it and waits for its drain before
    // the connection closes.
    std::once_flag                  commit_queue_once_;
    std::unique_ptr<CommitQueue>    commit_queue_;
    std::unique_ptr<StatementCache> stmt_cache_;

    friend struct detail::CheckpointDeltaAccess;
    friend struct detail::SqliteDeltaImpl;
    friend struct detail::SqliteTxObserver;
    friend class test_access::SqliteCheckpointStoreTestAccess;
};

namespace test_access {

/// What a queued write is, as the commit queue's test hooks report it.
enum class SqliteQueuedWriteKind : std::uint8_t { PendingWrite, StepCommit };

/// Seams of the commit queue for tests. Each runs outside the queue's lock unless it says otherwise. The drain's
/// hooks run on its thread: they may block (the drain waits) or throw (an error of the drain itself), except
/// `waiting` and `idle`, which must not throw: the drain calls them where it has nothing to answer a throw with,
/// through a call that does not let one pass (a throw ends the process).
struct SqliteCommitQueueTestHooks {
    /// On the caller's thread, after its write was queued. It must not throw (a throw ends the process).
    std::function<void(SqliteQueuedWriteKind)> enqueued;
    /// On the caller's thread, right after the queue's lock was released with its write in the queue: from then on
    /// the drain may take the write, answer it, and its caller may destroy the store before this returns. It must
    /// not throw (a throw ends the process).
    std::function<void()> visible;
    /// On the drain's thread with the queue's lock held, when it finds nothing to take and is about to wait: a write
    /// queued after this has to wake it. It must not block, throw or call the store.
    std::function<void()> waiting;
    /// On the caller's thread that woke the drain, right after it did; the queue's lock is held. It must not call
    /// the store (another thread may look at the queue's lock meanwhile).
    std::function<void()> woken;
    /// Before the drain takes the next batch from a queue that is not empty; the kinds queued at that moment, in
    /// order (the batch it takes starts with them).
    std::function<void(const std::vector<SqliteQueuedWriteKind>&)> before_batch;
    /// Every write of the batch applied, before the COMMIT; the store's lock is held.
    std::function<void(const std::vector<SqliteQueuedWriteKind>&)> before_commit;
    /// After the drain found the queue empty, released "in flight" and the queue's lock; after a throw of the drain,
    /// the one of the drain's last batch, once it answered what it held. It must not throw.
    std::function<void()> idle;
    /// On the caller's thread with the queue's lock held, when its write finds no drain in flight, before the
    /// drain's thread is started (if there is none) and woken; a throw is a failed start. It must not block or call
    /// the store.
    std::function<void()> start;
    /// In the destructor, after the queue was closed and before the drain is waited for.
    std::function<void()> closing;
    /// Before an answer is posted to a caller that is not on a HostLoop: by the drain, or by the caller's thread with
    /// the queue's lock held (a failed start, a write that could not be queued); a throw is a post that failed.
    std::function<void()> post;
    /// On the thread that answers a write (the drain's, or a caller's after a failed start, for a write that could
    /// not be queued, or during the close), after the write was marked answered and before the queue lets go of it.
    /// It must not throw.
    std::function<void()> answer_marked;
};

/// Per-store write-transaction counter and fault injection for tests.
class SqliteCheckpointStoreTestAccess {
public:
    static std::uint64_t committed_write_transactions(
        const SqliteCheckpointStore& store) noexcept {
        return store.committed_write_transactions_for_test();
    }
    static std::uint64_t executed_write_statements(
        const SqliteCheckpointStore& store) noexcept {
        return store.executed_write_statements_for_test();
    }
    static void stop_after_committed_transactions(SqliteCheckpointStore& store,
                                                  std::uint64_t limit) {
        store.stop_writes_after_committed_transactions_for_test(limit);
    }
    static void stop_after_write_statements(SqliteCheckpointStore& store,
                                            std::uint64_t limit) {
        store.stop_writes_after_statements_for_test(limit);
    }
    static void clear_fault(SqliteCheckpointStore& store) noexcept {
        store.clear_write_fault_for_test();
    }
    /// Makes every store opened from now on see `version` as the loaded SQLite library; 0 restores the loaded one.
    static void set_library_version_seen(int version) noexcept {
        SqliteCheckpointStore::set_library_version_seen_for_test(version);
    }
    /// Takes effect for the next drain and the next queued write.
    static void set_commit_queue_hooks(SqliteCheckpointStore& store,
                                       const SqliteCommitQueueTestHooks& hooks) {
        store.set_commit_queue_hooks_for_test(hooks);
    }
    /// Queued writes whose caller has been answered (posted) so far.
    static std::uint64_t answered_queued_writes(const SqliteCheckpointStore& store) noexcept {
        return store.answered_queued_writes_for_test();
    }
    /// Holds the commit queue's lock until the returned lock is released (a store with the option only).
    static std::unique_lock<std::mutex> hold_commit_queue_lock(SqliteCheckpointStore& store) {
        return store.hold_commit_queue_lock_for_test();
    }
    /// Whether another thread holds the commit queue's lock at this moment. Not for a thread that holds it.
    static bool commit_queue_lock_is_free(SqliteCheckpointStore& store) {
        return store.commit_queue_lock_is_free_for_test();
    }
    /// Whether the store has made the state of its commit queue. Only while no write of the store is being queued.
    static bool commit_queue_made(const SqliteCheckpointStore& store) noexcept {
        return store.commit_queue_made_for_test();
    }
    /// The threads the store's commit queue has started (its drain: 0 or 1). Only while no write of the store is
    /// being queued.
    static std::size_t commit_queue_threads(SqliteCheckpointStore& store) {
        return store.commit_queue_threads_for_test();
    }
    /// The store's connection, for a test that traces its statements; use only while no write runs.
    static sqlite3* connection(SqliteCheckpointStore& store) noexcept { return store.db_; }
    static std::uint64_t statement_prepare_count(const SqliteCheckpointStore& store) noexcept {
        return store.statement_prepare_count_for_test();
    }
    static void reset_statement_prepare_count(SqliteCheckpointStore& store) noexcept {
        store.reset_statement_prepare_count_for_test();
    }
    static std::uint64_t synchronous_pragma_count(const SqliteCheckpointStore& store) noexcept {
        return store.synchronous_pragma_count_for_test();
    }
};

} // namespace test_access

} // namespace neograph::graph

/**
 * @file graph/postgres_checkpoint.h
 * @brief PostgreSQL-backed CheckpointStore — durable, multi-process,
 *        blob-deduplicated, connection-pooled.
 *
 * Mirrors LangGraph's PostgresSaver schema so a single PG database can
 * host NeoGraph and LangGraph state side-by-side (NeoGraph uses a
 * `neograph_` table prefix to avoid collisions with LangGraph's
 * unprefixed tables, which carry a different column shape).
 *
 * Stage 3 / Sem 3.3: migrated off libpqxx onto libpq directly. The
 * libpqxx-7.8t64 package on Ubuntu 24.04 has a C++17/C++20 ABI split
 * (link error on `pqxx::conversion_error(..., std::source_location)`)
 * that made it unbuildable against NeoGraph 2.0's C++20 baseline.
 * libpq has a stable C ABI and is what libpqxx wraps internally, so
 * the migration is a net simplification.
 *
 * ## Schema
 *
 * Checkpoint tables, all auto-created on first use via `ensure_schema()`:
 *
 *   - `neograph_checkpoints` — cp metadata + per-channel version map.
 *     Channel VALUES are NOT stored here (just versions). `save_seq`
 *     (sequence `neograph_checkpoints_save_seq`) orders a thread's
 *     checkpoints by save; rows saved before the column existed keep it
 *     NULL and their (timestamp, step) order, behind every numbered row.
 *   - `neograph_checkpoint_blobs` — `(thread_id, channel, version) →
 *     value`. Identical (channel, version) writes collapse in the upsert,
 *     so a long-running thread that touches only a few channels per
 *     super-step pays linear blob storage in distinct writes, not in
 *     steps × channels.
 *   - `neograph_checkpoint_blob_variants` — `(thread_id, channel, version,
 *     digest) → value`: a value that is not the same value as the one
 *     stored at its (channel, version), under an id made from the text it
 *     is stored as (`sha256:` and the SHA-256 digest). The row of the checkpoint
 *     that holds it names the id in its shape. A second line of history in
 *     a thread reaches versions the first line used.
 *   - `neograph_checkpoint_writes` — pending intra-super-step writes,
 *     keyed `(thread_id, parent_checkpoint_id, task_id, seq)`.
 *   - `neograph_checkpoint_managed_budget_obligations` — monotonic
 *     thread-level denial obligations, independent of checkpoint lifetime.
 *   - `neograph_checkpoint_managed_budget_migrations` — persistent markers
 *     for once-only backfill from retained provider metadata envelopes.
 *
 *   - `neograph_checkpoint_managed_budget_heads` — one indexed current
 *     currency head per storage thread, independent of checkpoint lifetime.
 *   - `neograph_checkpoint_managed_budget_effects` — immutable-generation
 *     write-ahead effects, separately indexed by thread/generation/effect ID.
 * ## Concurrency — connection pool
 *
 * The store owns a **fixed-size pool** of libpq connections sized by
 * the constructor's `pool_size` parameter (default 8). Each method
 * acquires one connection for its work and releases it back to the
 * pool when done. With N workers ≤ pool_size, there is no
 * serialisation: each worker commits in parallel, scaling roughly
 * linearly until PG itself (WAL fsync, lock contention) becomes the
 * limit.
 *
 * Why a pool and not a single mutex'd connection: PG commit is
 * dominated by `synchronous_commit=on` WAL fsync (~10ms per commit).
 * One connection serializes those into a sequential queue and caps
 * throughput at ~70 saves/sec. A pool of 8 lets 8 commits flush
 * concurrently — measured ~6× speedup at 8 worker threads.
 *
 * Pool sizing guidance:
 *   - Embedded / single-process: `pool_size = 1` is fine.
 *   - Server / multi-tenant: match your worker thread count, capped
 *     at `max_connections` on the PG side (PG default 100; pgbouncer
 *     in front is recommended for very large pools).
 *
 * ## Failure model
 *
 * A broken connection (PG restart, network blip, pgbouncer idle timeout)
 * is detected after each operation via `PQstatus(conn) != CONNECTION_OK`
 * or by matching the `08xxx` SQLSTATE class on an error result. The
 * dead connection is replaced with a fresh one (using the original
 * connection string) and the operation is retried once.
 * `reconnect_count()` exposes the cumulative number of slot
 * replacements for monitoring. Other errors (constraint violations,
 * query errors) propagate as std::runtime_error with the PG server's
 * error message.
 */
#pragma once

#include <neograph/graph/checkpoint.h>
#include <neograph/store_opened_in_another_process.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <utility>
#include <vector>

// Forward-declare libpq's opaque PGconn. Keeps libpq-fe.h out of
// every translation unit that includes this header.
struct pg_conn;

namespace neograph::graph {

namespace detail {
struct CheckpointDeltaAccess;
struct PgDeltaImpl;
}

namespace test_access {
class PostgresCheckpointStoreTestAccess;
}

/// RAII wrapper around a libpq PGconn. Owns the connection; closes
/// via PQfinish in the destructor. Non-copyable, non-movable to match
/// the pool's slot-index access pattern (pool owns unique_ptr<PgConn>).
struct PgConn {
    pg_conn* raw = nullptr;
    PgConn()     = default;
    explicit PgConn(pg_conn* p) : raw(p) {}
    ~PgConn();
    PgConn(const PgConn&)            = delete;
    PgConn& operator=(const PgConn&) = delete;
    PgConn(PgConn&&)                 = delete;
    PgConn& operator=(PgConn&&)      = delete;
};

/**
 * @brief Persistent CheckpointStore backed by PostgreSQL via libpq.
 *
 * Construct with a libpq connection string (e.g.
 * `"postgresql://user:pass@host:5432/dbname"`). The constructor opens
 * the connection eagerly and runs `ensure_schema()` so callers get
 * an immediate failure if credentials or DDL permissions are wrong,
 * rather than a delayed surprise on first save().
 *
 * ## Async connection deadline
 *
 * Async initial/replacement connection attempts use one NeoGraph-wide
 * deadline for the complete attempt, including every host and resolved IP.
 * A positive `connect_timeout` written directly in @p conn_str supplies the
 * deadline in seconds, with libpq's documented two-second minimum. Values from
 * `PGCONNECT_TIMEOUT` or a service file are not available before the initial
 * nonblocking connection step and therefore use NeoGraph's 30-second default.
 * If the explicit value is absent, zero, or negative, NeoGraph also applies
 * that production-safety default. This intentionally
 * differs from libpq's synchronous per-host timeout semantics: an async
 * multi-host attempt receives one budget rather than one budget per host.
 * Synchronous construction and synchronous replacement retain native libpq
 * behavior and are unchanged by this policy.
 *
 * Cancelling an in-flight async query quarantines its pool connection and
 * sends PostgreSQL's out-of-band cancel request on NeoGraph's bounded worker
 * pool before closing that connection. The cancelled operation is never
 * retried; the empty slot is rebuilt lazily by the next operation.
 *
 * ## A child made by fork
 *
 * A child made by fork shares the sockets of the parent's sessions, and
 * libpq gives unpredictable results when both processes use them. The copy
 * of a store that the child inherits refuses every operation, synchronous
 * or asynchronous, with StoreOpenedInAnotherProcess before it borrows a
 * connection, takes a lock of the store or of its pool, reconnects, or
 * hands work to a worker pool; an asynchronous operation is refused where
 * it is awaited, on the caller's thread, and never waits. Destroying the
 * copy ends no server session (no PQfinish: nothing is sent on the shared
 * sockets) and takes no lock: the connections stay as the child inherited
 * them until it execs or exits. A child opens a new store of its own.
 */
class NEOGRAPH_API PostgresCheckpointStore : public CheckpointStore {
public:
    // Runs while the store's write lock (`write_mutex_`) and database
    // transaction are held; may inspect the passed `pg_conn*` connection
    // directly, and must not call back into the store.
    using WriteGuard = std::function<void(pg_conn*, const std::string& thread_id)>;
    // Runs while the store's write lock (`write_mutex_`) and database
    // transaction are held; must not call back into the store.
    using RaiseGuard = std::function<void(const std::string& owner_scope,
                                          const std::string& run_id,
                                          std::uint64_t min_fence)>;
    using BeforeWriteHook = std::function<void(const std::string& thread_id,
                                               const CheckpointWriteFence& fence)>;

    /// @param conn_str libpq connection string. Anything libpq accepts.
    /// @param pool_size Number of connections to open eagerly. Defaults
    ///        to 8 — a sensible match for typical small server worker
    ///        pools. Set to 1 for embedded / single-thread use to save
    ///        one PG backend per store. Must be >= 1.
    /// @throws std::runtime_error on connection or DDL failure.
    explicit PostgresCheckpointStore(const std::string& conn_str, size_t pool_size = 8);
    PostgresCheckpointStore(const std::string& conn_str,
                            size_t pool_size,
                            WriteGuard write_guard,
                            RaiseGuard raise_guard = {});

    bool supports_write_fence() const override { return true; }

    /// @note The guard runs while the store's write lock (`write_mutex_`) and
    ///       write transaction are held and must not call back into the store.
    void set_write_guard(WriteGuard write_guard);
    /// @note The guard runs while the store's write lock (`write_mutex_`) and
    ///       write transaction are held and must not call back into the store.
    void set_raise_guard(RaiseGuard raise_guard);
    void set_before_write_hook(BeforeWriteHook before_write_hook);

    /// Number of times a pool slot's connection was replaced after a
    /// broken connection or an interrupted async exchange. Cumulative;
    /// useful for monitoring (e.g. Prometheus gauge) and for tests that
    /// want to assert the retry path fired.
    size_t reconnect_count() const { return reconnect_count_; }

    /// Number of connections in the pool. Useful for benchmarks and
    /// for confirming the pool was sized as expected.
    size_t pool_size() const { return pool_.size(); }

    ~PostgresCheckpointStore() override;

    // Non-copyable, non-movable — mutex would need rebinding on move
    // and connection pool slots are keyed by stable indices.
    PostgresCheckpointStore(const PostgresCheckpointStore&)            = delete;
    PostgresCheckpointStore& operator=(const PostgresCheckpointStore&) = delete;

    void                      save(const Checkpoint& cp) override;
    void                      save(const Checkpoint& cp, const CheckpointWriteFence& fence) override;
    std::optional<Checkpoint> load_latest(const std::string& thread_id) override;
    std::optional<Checkpoint> load_by_id(const std::string& id) override;
    std::vector<Checkpoint>   list(const std::string& thread_id, int limit = 100) override;
    void                      delete_thread(const std::string& thread_id) override;
    void                      delete_thread(const std::string& thread_id,
                                            const CheckpointWriteFence& fence) override;

    void                      put_writes(const std::string&  thread_id,
                                         const std::string&  parent_checkpoint_id,
                                         const PendingWrite& write) override;
    void                      put_writes(const std::string&  thread_id,
                                         const std::string&  parent_checkpoint_id,
                                         const PendingWrite& write,
                                         const CheckpointWriteFence& fence) override;
    std::vector<PendingWrite> get_writes(const std::string& thread_id,
                                         const std::string& parent_checkpoint_id) override;
    void                      clear_writes(const std::string& thread_id,
                                           const std::string& parent_checkpoint_id) override;
    void                      clear_writes(const std::string& thread_id,
                                           const std::string& parent_checkpoint_id,
                                           const CheckpointWriteFence& fence) override;

    std::uint64_t raise_fence(const std::string& owner_scope,
                              const std::string& run_id,
                              std::uint64_t min_fence) override;
    asio::awaitable<std::uint64_t> raise_fence_async(
        std::string owner_scope,
        std::string run_id,
        std::uint64_t min_fence) override;
    std::uint64_t load_fence(const std::string& owner_scope,
                             const std::string& run_id) override;
    asio::awaitable<std::uint64_t> load_fence_async(
        std::string owner_scope,
        std::string run_id) override;

    // ── Async peers (Sem 4 follow-up) ───────────────────────────────────
    //
    // True async: libpq nonblocking mode + asio::posix::stream_descriptor
    // on PQsocket() + co_await on write/read readiness. The io_context
    // stays free for other coroutines during PG's commit fsync, so N
    // concurrent save_async calls across pool slots actually overlap
    // instead of serialising on the main worker thread.
    //
    // Successful operations use the same storage schema and values as the
    // sync peers. Async connection setup/replacement additionally follows
    // the global deadline policy documented on this class.

    asio::awaitable<void>                      save_async(const Checkpoint& cp) override;
    asio::awaitable<void>                      save_async(const Checkpoint& cp,
                                                          CheckpointWriteFence fence) override;
    asio::awaitable<std::optional<Checkpoint>> load_latest_async(
        const std::string& thread_id) override;
    asio::awaitable<std::optional<Checkpoint>> load_by_id_async(const std::string& id) override;
    asio::awaitable<std::vector<Checkpoint>>   list_async(const std::string& thread_id,
                                                          int                limit = 100) override;
    asio::awaitable<void> delete_thread_async(const std::string& thread_id) override;
    asio::awaitable<void> delete_thread_async(const std::string& thread_id,
                                              CheckpointWriteFence fence) override;

    asio::awaitable<void>                      put_writes_async(const std::string&  thread_id,
                                                                const std::string&  parent_checkpoint_id,
                                                                const PendingWrite& write) override;
    asio::awaitable<void>                      put_writes_async(const std::string&  thread_id,
                                                                const std::string&  parent_checkpoint_id,
                                                                const PendingWrite& write,
                                                                CheckpointWriteFence fence) override;
    asio::awaitable<std::vector<PendingWrite>> get_writes_async(
        const std::string& thread_id, const std::string& parent_checkpoint_id) override;
    asio::awaitable<void> clear_writes_async(const std::string& thread_id,
                                             const std::string& parent_checkpoint_id) override;
    asio::awaitable<void> clear_writes_async(const std::string& thread_id,
                                             const std::string& parent_checkpoint_id,
                                             CheckpointWriteFence fence) override;

    /// Indexed denial obligation; does not authenticate or authorize a bank.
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
    void settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt& effect, sp::runtime::Result genuine_outcome,
        const UsageAccumulator::AuthoritySnapshot& authority) override;
    void settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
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
    void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease) override;
    void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const CheckpointWriteFence& fence) override;
    asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease) override;
    asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease,
        CheckpointWriteFence fence) override;
    /// The store does not publish shared-bank forks: these are the base class's (the checkpoint pool), reached after
    /// the check of a child's copy.
    asio::awaitable<void> publish_managed_budget_fork_async(
        Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork) override;
    asio::awaitable<void> publish_managed_budget_fork_async(
        Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork,
        CheckpointWriteFence fence) override;

    /// Drop checkpoint data tables, retaining obligations, migration markers,
    /// currency heads and write-ahead effects. No bank is reset by this utility.
    void drop_schema();

    /// Test helper: count the values kept in `neograph_checkpoint_blobs`
    /// and `neograph_checkpoint_blob_variants`. Lets integration tests
    /// verify blob dedup across saves the same way
    /// `InMemoryCheckpointStore::blob_count()` does.
    size_t blob_count();

private:
    // Constructs only the slot scheduler for deterministic pool tests.
    // The friend test helper never calls a method that dereferences pool_.
    struct PoolOnlyTag {};
    explicit PostgresCheckpointStore(PoolOnlyTag, size_t pool_size);

    void ensure_schema();

    /// True in a process other than the one that opened the store: the copy that a child made by fork inherited.
    bool opened_in_another_process() const noexcept;
    /// Throws StoreOpenedInAnotherProcess there. Every public operation calls it first.
    void check_opened_in_this_process() const;

    /// Execute a closure with the connection mutex held. Centralises
    /// the lock so save/load/etc. don't each repeat the boilerplate.
    template <typename Fn>
    auto with_conn(Fn&& fn);

    /// Async peer of with_conn. `fn(pg_conn*)` must return an
    /// asio::awaitable<T>; the helper co_awaits it, replaces the
    /// slot's connection on BrokenConnection, and retries once.
    ///
    /// `fn` deliberately accepts only a named lvalue. A capturing coroutine
    /// lambda stores a pointer to its closure in its coroutine frame, so a
    /// temporary closure could be destroyed while its operation is suspended.
    /// Every internal caller keeps the named operation alive until this
    /// immediately-awaited helper returns.
    template <typename Fn>
    auto with_conn_async(Fn& fn) -> decltype(fn(std::declval<pg_conn*>()));

    /// Acquire a free pool slot index (blocks if none available).
    /// MUST be paired with `release_slot`.
    size_t                       acquire_slot();
    asio::awaitable<size_t>      acquire_slot_async();
    void                         release_slot(size_t idx);
    void                         rebuild_slot(size_t idx);
    asio::awaitable<void>        rebuild_slot_async(size_t idx);
    size_t                       waiter_count_for_test();
    void                         set_pool_before_park_for_test(std::function<void()> hook);
    /// Statements sent by every store of this process (each call of the statement wrappers), so that a
    /// test can count what an operation sends.
    static std::uint64_t         statements_sent_for_test() noexcept;
    static asio::awaitable<bool> wait_socket_either_for_test(int fd);
    static void                  set_async_connection_test_seams(int poll_delay_ms, int timeout_ms);
    static int                   async_connection_timeout_ms_for_test(const std::string& conn_str);

    /// Original connection string, retained so individual pool slots
    /// can be rebuilt on demand after a broken-connection detection.
    std::string conn_str_;

    /// Fixed-size pool of connections. Indexed; slots are individually
    /// borrowed via the free-index queue.
    std::vector<std::unique_ptr<PgConn>> pool_;

    /// Free slot indices, drained on acquire and refilled on release.
    /// Guarded by `pool_mutex_`. Fair mixed waiter state lives in an
    /// out-of-object sidecar so this exported class keeps its original ABI.
    std::queue<size_t>      free_;
    std::mutex              pool_mutex_;

    /// The generation of the process that opened the store's connections (a fork handler changes it in every child
    /// made by fork), recorded before the first connection is opened. It has the place, the size and the alignment
    /// of a member that earlier releases kept here unused (a condition variable), so the class keeps its layout.
    struct alignas(std::condition_variable) OpenedIn {
        std::uint64_t generation = 0;
        unsigned char unused[sizeof(std::condition_variable) - sizeof(std::uint64_t)] = {};
    };
    static_assert(sizeof(OpenedIn) == sizeof(std::condition_variable) &&
                      alignof(OpenedIn) == alignof(std::condition_variable),
                  "the generation keeps the layout of the member whose place it takes");
    OpenedIn opened_in_;

    /// Cumulative count of connection slot replacements.
    /// Atomic so monitoring threads can read without taking the pool
    /// mutex.
    std::atomic<size_t> reconnect_count_{0};

    friend struct detail::CheckpointDeltaAccess;
    friend struct detail::PgDeltaImpl;
    friend class test_access::PostgresCheckpointStoreTestAccess;
};

}  // namespace neograph::graph

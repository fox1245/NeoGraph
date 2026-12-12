// SqliteCheckpointStore — see include/neograph/graph/sqlite_checkpoint.h
//
// Payload schema is the same shape as PostgresCheckpointStore (three tables:
// neograph_checkpoints, neograph_checkpoint_blobs, neograph_checkpoint_writes)
// with independent monotonic budget obligations and migration markers, and:
//
//   JSONB   → TEXT       (stored as JSON text; queryable via json1 if needed)
//   BIGINT  → INTEGER    (SQLite's INTEGER is variable-width up to 64-bit)
//   TEXT    → TEXT
//
// Same `INSERT ... ON CONFLICT DO NOTHING` upsert pattern for blob
// dedup (SQLite ≥ 3.24, well below the 3.45 we link against).
//
// Why raw sqlite3 C API instead of a wrapper: zero new dependencies
// (libsqlite3 is already on every Linux distro), the API surface we
// touch is small, and the prepared-statement lifetime is local per
// method so the cleanup boilerplate is bounded.

#include <neograph/graph/sqlite_checkpoint.h>
#include <neograph/async/host_loop.h>
#include "checkpoint_blob_variants.h"
#include "checkpoint_delta_internal.h"
#include "json_tree.h"
#include "loop_handoff.h"
#include "managed_budget_journal.h"
#include "own_json.h"
#include "process_generation.h"
#include "process_owned.h"
#include "sqlite_wal.h"

#include <sqlite3.h>

#include <asio/async_result.hpp>
#include <asio/bind_executor.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/post.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <typeinfo>
#include <unordered_map>
#include <unordered_set>

using neograph::detail::parse_own_json;

namespace neograph::graph {

namespace detail {

struct SqliteTxObserver {
    SqliteCheckpointStore* store = nullptr;

    void before_tx() const {
        if (store) store->before_write_transaction_locked();
    }
    void on_begin() const noexcept {
        if (store) store->note_begin_write_transaction_locked();
    }
    void before_stmt() const {
        if (store) store->before_write_statement_locked();
    }
    void after_stmt() const {
        if (store) store->after_write_statement_locked();
    }
    void on_commit() const noexcept {
        if (store) store->note_committed_write_transaction_locked();
    }
    void on_abort() const noexcept {
        if (store) store->note_aborted_write_transaction_locked();
    }
    bool in_write_tx() const noexcept {
        return store && store->in_tracked_write_tx_;
    }
    bool schema_ready() const noexcept {
        return store && store->schema_ready_;
    }
    static SqliteCheckpointStatementCache* statement_cache(const SqliteTxObserver* obs) noexcept;
};

} // namespace detail

#define NEOGRAPH_CP_SELECT_COLS                                            \
    "thread_id, checkpoint_id, parent_id, current_node, next_nodes, "      \
    "interrupt_phase, barrier_state, channel_versions, global_version, "   \
    "metadata, step, timestamp_ms, schema_version, checkpoint_shape"
#define NEOGRAPH_CP_SAVE_ORDER " ORDER BY save_seq DESC, timestamp_ms DESC, step DESC"

namespace {

struct SqliteBusyRegistry {
    std::mutex                                                                        mutex;
    std::unordered_map<sqlite3*, std::unique_ptr<neograph::detail::SqliteBusyState>> states;
};

SqliteBusyRegistry& sqlite_busy_registry() {
    static auto* registry = new ::neograph::detail::ProcessOwned<SqliteBusyRegistry>();
    return registry->get([] { return std::make_unique<SqliteBusyRegistry>(); });
}

neograph::detail::SqliteBusyState* register_sqlite_busy_state(sqlite3* db) {
    auto  state = std::make_unique<neograph::detail::SqliteBusyState>();
    auto* raw   = state.get();
    auto& reg   = sqlite_busy_registry();
    std::lock_guard lock(reg.mutex);
    reg.states[db] = std::move(state);
    return raw;
}

void unregister_sqlite_busy_state(sqlite3* db) noexcept {
    if (!db) return;
    auto& reg = sqlite_busy_registry();
    std::lock_guard lock(reg.mutex);
    reg.states.erase(db);
}

// ── Error helpers ─────────────────────────────────────────────────────

// An error of SQLite or of the store's connection (I/O, constraint, a failed statement, an unexpected transaction
// state), or a test's stop at a write boundary. In a batch it fails the batch, whichever write's statement got it,
// also for a status that one write's own data caused (a value longer than the connection's length limit); any other
// error of a write's own checks is that write's.
class SqliteStoreFault : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// SQLITE_BUSY that outlasted the busy handler, or that SQLite returned
// without calling it. Opening a store retries it within the busy timeout.
class SqliteBusy final : public SqliteStoreFault {
public:
    using SqliteStoreFault::SqliteStoreFault;
};

[[noreturn]] void throw_sqlite_status(int status, std::string msg) {
    if ((status & 0xff) == SQLITE_BUSY) throw SqliteBusy(std::move(msg));
    throw SqliteStoreFault(std::move(msg));
}

[[noreturn]] void throw_sqlite_error(sqlite3* db, const char* what) {
    std::string msg = "SqliteCheckpointStore: ";
    msg += what;
    msg += ": ";
    msg += sqlite3_errmsg(db);
    throw_sqlite_status(sqlite3_errcode(db), std::move(msg));
}

}  // namespace

namespace detail {

struct SqliteCheckpointStatementCache {
    enum class Sql : std::uint8_t {
        BeginImmediate,
        Commit,
        SavepointQueuedWrite,
        ReleaseQueuedWrite,
        RollbackToQueuedWrite,
        HasManagedBudgetObligation,
        RecordManagedBudgetObligation,
        LoadManagedBudgetHead,
        SaveManagedBudgetHead,
        LoadManagedBudgetEffect,
        SaveManagedBudgetEffect,
        SelectFence,
        UpsertFence,
        InsertBlob,
        InsertBlobVariant,
        UpsertCheckpoint,
        SelectBlob,
        SelectBlobVariant,
        LoadLatestCheckpoint,
        LoadCheckpointById,
        ListCheckpoints,
        DeleteThreadWrites,
        DeleteThreadBlobs,
        DeleteThreadBlobVariants,
        DeleteThreadCheckpoints,
        LoadCheckpointByThreadAndId,
        SelectManagedCheckpointExists,
        NextPendingWriteSeq,
        InsertPendingWrite,
        GetPendingWrites,
        ClearPendingWrites,
        BlobCount,
        PragmaDataVersion,
        Count
    };

    static constexpr std::size_t kCount             = static_cast<std::size_t>(Sql::Count);
    static constexpr std::size_t kMaxLineageEntries = 512;

    struct LineageChannel {
        std::int64_t version = 0;
        std::string  variant_digest;
    };

    struct LineageEntry {
        std::string                           thread_id;
        std::uint64_t                         token        = 0;
        std::int64_t                          data_version = 0;
        std::map<std::string, LineageChannel> channels;
    };

    explicit SqliteCheckpointStatementCache(sqlite3* db) noexcept : db_(db) {}
    ~SqliteCheckpointStatementCache() { clear(); }
    SqliteCheckpointStatementCache(const SqliteCheckpointStatementCache&)            = delete;
    SqliteCheckpointStatementCache& operator=(const SqliteCheckpointStatementCache&) = delete;

    static constexpr const char* sql_text(Sql id) noexcept {
        switch (id) {
            case Sql::BeginImmediate:
                return "BEGIN IMMEDIATE;";
            case Sql::Commit:
                return "COMMIT;";
            case Sql::SavepointQueuedWrite:
                return "SAVEPOINT neograph_queued_write;";
            case Sql::ReleaseQueuedWrite:
                return "RELEASE neograph_queued_write;";
            case Sql::RollbackToQueuedWrite:
                return "ROLLBACK TO neograph_queued_write;";
            case Sql::HasManagedBudgetObligation:
                return "SELECT 1 FROM neograph_checkpoint_managed_budget_obligations WHERE thread_id = ?";
            case Sql::RecordManagedBudgetObligation:
                return "INSERT INTO neograph_checkpoint_managed_budget_obligations "
                       "(thread_id) VALUES (?) ON CONFLICT (thread_id) DO NOTHING";
            case Sql::LoadManagedBudgetHead:
                return "SELECT head_json FROM neograph_checkpoint_managed_budget_heads WHERE thread_id = ?";
            case Sql::SaveManagedBudgetHead:
                return "INSERT INTO neograph_checkpoint_managed_budget_heads (thread_id, head_json) "
                       "VALUES (?, ?) ON CONFLICT (thread_id) DO UPDATE SET head_json = excluded.head_json";
            case Sql::LoadManagedBudgetEffect:
                return "SELECT effect_json FROM neograph_checkpoint_managed_budget_effects "
                       "WHERE thread_id = ? AND bank_generation = ? AND effect_id = ?";
            case Sql::SaveManagedBudgetEffect:
                return "INSERT INTO neograph_checkpoint_managed_budget_effects "
                       "(thread_id, bank_generation, effect_id, effect_json) VALUES (?, ?, ?, ?) "
                       "ON CONFLICT (thread_id, bank_generation, effect_id) "
                       "DO UPDATE SET effect_json = excluded.effect_json";
            case Sql::SelectFence:
                return "SELECT fence FROM checkpoint_run_fences WHERE owner_scope = ?1 AND run_id = ?2";
            case Sql::UpsertFence:
                return "INSERT INTO checkpoint_run_fences (owner_scope, run_id, fence) "
                       "VALUES (?1, ?2, ?3) "
                       "ON CONFLICT (owner_scope, run_id) DO UPDATE SET fence = excluded.fence "
                       "WHERE checkpoint_run_fences.fence <= excluded.fence";
            case Sql::InsertBlob:
                return "INSERT INTO neograph_checkpoint_blobs "
                       "(thread_id, channel, version, blob_data) "
                       "VALUES (?, ?, ?, ?) "
                       "ON CONFLICT (thread_id, channel, version) DO UPDATE "
                       "SET blob_data = neograph_checkpoint_blobs.blob_data "
                       "WHERE neograph_checkpoint_blobs.blob_data IS NOT excluded.blob_data "
                       "RETURNING blob_data";
            case Sql::InsertBlobVariant:
                return "INSERT INTO neograph_checkpoint_blob_variants "
                       "(thread_id, channel, version, digest, blob_data) VALUES (?, ?, ?, ?, ?) "
                       "ON CONFLICT (thread_id, channel, version, digest) DO NOTHING";
            case Sql::UpsertCheckpoint:
                return "INSERT INTO neograph_checkpoints "
                       "(thread_id, checkpoint_id, parent_id, current_node, next_nodes, "
                       " interrupt_phase, barrier_state, channel_versions, global_version, "
                       " metadata, step, timestamp_ms, schema_version, checkpoint_shape, save_seq) "
                       "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, "
                       "        (SELECT COALESCE(MAX(save_seq), 0) + 1 FROM neograph_checkpoints "
                       "          WHERE thread_id = ?1)) "
                       "ON CONFLICT (thread_id, checkpoint_id) DO UPDATE SET "
                       "  parent_id        = excluded.parent_id, "
                       "  current_node     = excluded.current_node, "
                       "  next_nodes       = excluded.next_nodes, "
                       "  interrupt_phase  = excluded.interrupt_phase, "
                       "  barrier_state    = excluded.barrier_state, "
                       "  channel_versions = excluded.channel_versions, "
                       "  global_version   = excluded.global_version, "
                       "  metadata         = excluded.metadata, "
                       "  step             = excluded.step, "
                       "  timestamp_ms     = excluded.timestamp_ms, "
                       "  schema_version   = excluded.schema_version, "
                       "  checkpoint_shape = excluded.checkpoint_shape, "
                       "  save_seq         = excluded.save_seq";
            case Sql::SelectBlob:
                return "SELECT blob_data FROM neograph_checkpoint_blobs "
                       "WHERE thread_id = ? AND channel = ? AND version = ?";
            case Sql::SelectBlobVariant:
                return "SELECT blob_data FROM neograph_checkpoint_blob_variants "
                       "WHERE thread_id = ? AND channel = ? AND version = ? AND digest = ?";
            case Sql::LoadLatestCheckpoint:
                return "SELECT " NEOGRAPH_CP_SELECT_COLS
                       " FROM neograph_checkpoints WHERE thread_id = ?" NEOGRAPH_CP_SAVE_ORDER " LIMIT 1";
            case Sql::LoadCheckpointById:
                return "SELECT " NEOGRAPH_CP_SELECT_COLS " FROM neograph_checkpoints WHERE checkpoint_id = ? LIMIT 1";
            case Sql::ListCheckpoints:
                return "SELECT " NEOGRAPH_CP_SELECT_COLS
                       " FROM neograph_checkpoints WHERE thread_id = ?" NEOGRAPH_CP_SAVE_ORDER " LIMIT ?";
            case Sql::DeleteThreadWrites:
                return "DELETE FROM neograph_checkpoint_writes WHERE thread_id = ?";
            case Sql::DeleteThreadBlobs:
                return "DELETE FROM neograph_checkpoint_blobs  WHERE thread_id = ?";
            case Sql::DeleteThreadBlobVariants:
                return "DELETE FROM neograph_checkpoint_blob_variants WHERE thread_id = ?";
            case Sql::DeleteThreadCheckpoints:
                return "DELETE FROM neograph_checkpoints       WHERE thread_id = ?";
            case Sql::LoadCheckpointByThreadAndId:
                return "SELECT " NEOGRAPH_CP_SELECT_COLS
                       " FROM neograph_checkpoints WHERE thread_id = ? AND checkpoint_id = ?";
            case Sql::SelectManagedCheckpointExists:
                return "SELECT 1 FROM neograph_checkpoints WHERE thread_id = ? AND checkpoint_id = ?";
            case Sql::NextPendingWriteSeq:
                return "SELECT COALESCE(MAX(seq), -1) + 1 FROM neograph_checkpoint_writes "
                       "WHERE thread_id = ? AND parent_checkpoint_id = ?";
            case Sql::InsertPendingWrite:
                return "INSERT INTO neograph_checkpoint_writes "
                       "(thread_id, parent_checkpoint_id, seq, task_id, task_path, "
                       " node_name, writes_json, command_json, sends_json, step, "
                       " timestamp_ms) "
                       "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";
            case Sql::GetPendingWrites:
                return "SELECT task_id, task_path, node_name, writes_json, command_json, "
                       "       sends_json, step, timestamp_ms "
                       "FROM neograph_checkpoint_writes "
                       "WHERE thread_id = ? AND parent_checkpoint_id = ? "
                       "ORDER BY seq ASC";
            case Sql::ClearPendingWrites:
                return "DELETE FROM neograph_checkpoint_writes WHERE thread_id = ? AND parent_checkpoint_id = ?";
            case Sql::BlobCount:
                return "SELECT (SELECT COUNT(*) FROM neograph_checkpoint_blobs) + "
                       "(SELECT COUNT(*) FROM neograph_checkpoint_blob_variants)";
            case Sql::PragmaDataVersion:
                return "PRAGMA data_version;";
            case Sql::Count:
                return "";
        }
        return "";
    }

    sqlite3_stmt* acquire(Sql id, bool& cached_slot) {
        const std::size_t idx = static_cast<std::size_t>(id);
        if (db_ != nullptr && !in_use_[idx]) {
            if (stmts_[idx] == nullptr) {
                if (sqlite3_prepare_v2(db_, sql_text(id), -1, &stmts_[idx], nullptr) != SQLITE_OK) {
                    stmts_[idx] = nullptr;
                    throw_sqlite_error(db_, "prepare failed");
                }
                prepare_count_.fetch_add(1, std::memory_order_relaxed);
            }
            in_use_[idx] = true;
            cached_slot  = true;
            return stmts_[idx];
        }
        sqlite3_stmt* transient = nullptr;
        if (sqlite3_prepare_v2(db_, sql_text(id), -1, &transient, nullptr) != SQLITE_OK) {
            if (transient != nullptr) sqlite3_finalize(transient);
            throw_sqlite_error(db_, "prepare failed");
        }
        prepare_count_.fetch_add(1, std::memory_order_relaxed);
        cached_slot = false;
        return transient;
    }

    void release(Sql id, sqlite3_stmt* stmt, bool cached_slot) noexcept {
        if (stmt == nullptr) return;
        if (!cached_slot) {
            sqlite3_finalize(stmt);
            return;
        }
        sqlite3_reset(stmt);
        sqlite3_clear_bindings(stmt);
        in_use_[static_cast<std::size_t>(id)] = false;
    }

    void exec_cached(Sql id, const char* what) {
        bool          cached_slot = false;
        sqlite3_stmt* stmt        = acquire(id, cached_slot);
        struct ReleaseGuard {
            SqliteCheckpointStatementCache* cache;
            Sql                             id;
            sqlite3_stmt*                   stmt;
            bool                            cached;
            ~ReleaseGuard() { cache->release(id, stmt, cached); }
        } guard{this, id, stmt, cached_slot};
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE) throw_sqlite_error(db_, what);
    }

    const LineageEntry* find_lineage(const std::string& id) const {
        const auto it = lineage_by_id_.find(id);
        return it == lineage_by_id_.end() ? nullptr : &it->second;
    }

    std::uint64_t publish_lineage(const std::string& id, LineageEntry entry) {
        const std::uint64_t token = next_lineage_token_++;
        entry.token               = token;
        const auto [it, inserted] = lineage_by_id_.insert_or_assign(id, std::move(entry));
        if (!inserted) {
            for (auto qit = lineage_order_.begin(); qit != lineage_order_.end(); ++qit) {
                if (*qit == id) {
                    lineage_order_.erase(qit);
                    break;
                }
            }
        }
        lineage_order_.push_back(id);
        while (lineage_order_.size() > kMaxLineageEntries) {
            lineage_by_id_.erase(lineage_order_.front());
            lineage_order_.pop_front();
        }
        return token;
    }

    void evict_lineage_id(const std::string& id) {
        if (lineage_by_id_.erase(id) == 0) return;
        for (auto it = lineage_order_.begin(); it != lineage_order_.end(); ++it) {
            if (*it == id) {
                lineage_order_.erase(it);
                break;
            }
        }
    }

    void evict_lineage_thread(const std::string& thread_id) {
        if (lineage_by_id_.empty()) return;
        for (auto it = lineage_order_.begin(); it != lineage_order_.end();) {
            const auto found = lineage_by_id_.find(*it);
            if (found == lineage_by_id_.end() || found->second.thread_id == thread_id) {
                if (found != lineage_by_id_.end()) lineage_by_id_.erase(found);
                it = lineage_order_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void clear_lineage() noexcept {
        lineage_by_id_.clear();
        lineage_order_.clear();
        known_data_version_ = 0;
    }

    void clear() noexcept {
        clear_lineage();
        for (std::size_t i = 0; i < kCount; ++i) {
            if (stmts_[i] != nullptr) {
                sqlite3_finalize(stmts_[i]);
                stmts_[i] = nullptr;
            }
            in_use_[i] = false;
        }
    }

    [[nodiscard]] std::int64_t known_data_version() const noexcept { return known_data_version_; }
    void set_known_data_version(std::int64_t dv) noexcept { known_data_version_ = dv; }

    [[nodiscard]] std::uint64_t prepare_count() const noexcept {
        return prepare_count_.load(std::memory_order_acquire);
    }
    void reset_prepare_count() noexcept { prepare_count_.store(0, std::memory_order_release); }

    sqlite3*                                       db_ = nullptr;
    std::array<sqlite3_stmt*, kCount>              stmts_{};
    std::array<bool, kCount>                       in_use_{};
    std::atomic<std::uint64_t>                     prepare_count_{0};
    std::unordered_map<std::string, LineageEntry>  lineage_by_id_;
    std::deque<std::string>                        lineage_order_;
    std::uint64_t                                  next_lineage_token_ = 1;
    std::int64_t                                   known_data_version_ = 0;
};

SqliteCheckpointStatementCache* SqliteTxObserver::statement_cache(
    const SqliteTxObserver* obs) noexcept {
    return (obs != nullptr && obs->store != nullptr) ? obs->store->stmt_cache_.get() : nullptr;
}

SqliteCheckpointStatementCache* tx_cache(const SqliteTxObserver* obs) noexcept {
    return SqliteTxObserver::statement_cache(obs);
}

}  // namespace detail

namespace {

// Owns a writer transaction so every exceptional exit rolls it back.
// Cleanup is noexcept: a rollback error must not replace the original failure.
class WriteTransaction {
public:
    explicit WriteTransaction(sqlite3* db, const detail::SqliteTxObserver* obs = nullptr)
        : db_(db), cache_(detail::tx_cache(obs)), obs_(obs) {
        if (obs_) obs_->before_tx();
        if (cache_) {
            cache_->exec_cached(detail::SqliteCheckpointStatementCache::Sql::BeginImmediate,
                                "begin immediate failed");
        } else if (sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
            throw_sqlite_error(db_, "begin immediate failed");
        }
        if (obs_) obs_->on_begin();
    }
    ~WriteTransaction() noexcept {
        if (active_) {
            if (obs_) obs_->on_abort();
            (void)sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
        }
    }
    WriteTransaction(const WriteTransaction&) = delete;
    WriteTransaction& operator=(const WriteTransaction&) = delete;

    void commit() {
        if (cache_) {
            cache_->exec_cached(detail::SqliteCheckpointStatementCache::Sql::Commit, "commit failed");
        } else if (sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
            throw_sqlite_error(db_, "commit failed");
        }
        active_ = false;
        if (obs_) obs_->on_commit();
    }

private:
    sqlite3*                                db_;
    detail::SqliteCheckpointStatementCache* cache_ = nullptr;
    const detail::SqliteTxObserver*         obs_   = nullptr;
    bool                                    active_ = true;
};

// RAII wrapper for sqlite3_stmt. Ensures release/finalize on every exit path —
// including exceptions thrown mid-binding.
class Stmt {
public:
    using CachedSql = detail::SqliteCheckpointStatementCache::Sql;

    Stmt(sqlite3* db, const char* sql, const detail::SqliteTxObserver* obs = nullptr)
        : db_(db), obs_(obs) {
        if (sqlite3_prepare_v2(db, sql, -1, &stmt_, nullptr) != SQLITE_OK) {
            throw_sqlite_error(db, "prepare failed");
        }
    }
    Stmt(sqlite3* db, detail::SqliteCheckpointStatementCache* cache, CachedSql id,
         const detail::SqliteTxObserver* obs = nullptr)
        : db_(db), cache_(cache ? cache : detail::tx_cache(obs)), cached_id_(id), obs_(obs) {
        if (cache_) {
            stmt_ = cache_->acquire(cached_id_, owns_cached_slot_);
        } else {
            if (sqlite3_prepare_v2(db, detail::SqliteCheckpointStatementCache::sql_text(cached_id_),
                                   -1, &stmt_, nullptr) != SQLITE_OK) {
                throw_sqlite_error(db, "prepare failed");
            }
        }
    }
    ~Stmt() {
        if (stmt_ != nullptr) {
            if (cache_ != nullptr) {
                cache_->release(cached_id_, stmt_, owns_cached_slot_);
            } else {
                sqlite3_finalize(stmt_);
            }
        }
    }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;

    sqlite3_stmt* get() const { return stmt_; }

    void reset() {
        counted_since_reset_ = false;
        sqlite3_reset(stmt_);
        sqlite3_clear_bindings(stmt_);
    }

    // Bind helpers — index is 1-based per SQLite convention.
    void bind_text(int idx, const std::string& s) {
        if (sqlite3_bind_text(stmt_, idx, s.data(),
                              static_cast<int>(s.size()),
                              SQLITE_TRANSIENT) != SQLITE_OK) {
            throw_sqlite_error(db_, "bind_text failed");
        }
    }
    void bind_text_static(int idx, const std::string& s) {
        if (sqlite3_bind_text(stmt_, idx, s.data(),
                              static_cast<int>(s.size()),
                              SQLITE_STATIC) != SQLITE_OK) {
            throw_sqlite_error(db_, "bind_text_static failed");
        }
    }
    void bind_int64(int idx, int64_t v) {
        if (sqlite3_bind_int64(stmt_, idx, v) != SQLITE_OK) {
            throw_sqlite_error(db_, "bind_int64 failed");
        }
    }
    void bind_int(int idx, int v) {
        if (sqlite3_bind_int(stmt_, idx, v) != SQLITE_OK) {
            throw_sqlite_error(db_, "bind_int failed");
        }
    }

    int step() {
        const bool tracked_in_tx = obs_ && obs_->in_write_tx();
        const bool autocommit_write =
            !tracked_in_tx && obs_ && obs_->schema_ready() &&
            sqlite3_get_autocommit(db_) != 0 && !sqlite3_stmt_readonly(stmt_);
        // Only a statement that writes counts as a write statement: a read inside
        // a write transaction (the fence check, a lookup) is not a crash prefix.
        const bool counts_as_write =
            autocommit_write || (tracked_in_tx && !sqlite3_stmt_readonly(stmt_));
        if (autocommit_write) obs_->before_tx();
        if (counts_as_write) obs_->before_stmt();
        const int rc = sqlite3_step(stmt_);
        if (autocommit_write && rc == SQLITE_DONE && sqlite3_get_autocommit(db_) != 0) {
            obs_->on_commit();
        }
        if (counts_as_write && !counted_since_reset_ &&
            (rc == SQLITE_ROW || rc == SQLITE_DONE)) {
            counted_since_reset_ = true;
            obs_->after_stmt();
        }
        return rc;
    }

    std::string column_text(int idx) const {
        const unsigned char* s = sqlite3_column_text(stmt_, idx);
        if (!s) return {};
        int n = sqlite3_column_bytes(stmt_, idx);
        return std::string(reinterpret_cast<const char*>(s), n);
    }
    // Whether the column holds exactly `text`, read in place (no copy).
    bool column_text_is(int idx, std::string_view text) const {
        const unsigned char* s = sqlite3_column_text(stmt_, idx);
        if (!s) return false;
        const int n = sqlite3_column_bytes(stmt_, idx);
        return static_cast<std::size_t>(n) == text.size() &&
               std::string_view(reinterpret_cast<const char*>(s), text.size()) == text;
    }
    int64_t column_int64(int idx) const {
        return sqlite3_column_int64(stmt_, idx);
    }
    int column_int(int idx) const {
        return sqlite3_column_int(stmt_, idx);
    }
    bool column_is_null(int idx) const {
        return sqlite3_column_type(stmt_, idx) == SQLITE_NULL;
    }

private:
    sqlite3*                               db_ = nullptr;
    detail::SqliteCheckpointStatementCache* cache_ = nullptr;
    CachedSql                              cached_id_ = CachedSql::Count;
    bool                                   owns_cached_slot_ = false;
    sqlite3_stmt*                          stmt_ = nullptr;
    const detail::SqliteTxObserver*        obs_ = nullptr;
    bool                                   counted_since_reset_ = false;
};

// ── JSON ↔ text helpers ───────────────────────────────────────────────

std::string to_text(const json& j) {
    return j.is_null() ? std::string("null") : j.dump();
}

json parse_text(const std::string& s) {
    if (s.empty()) return json();
    return parse_own_json(s);
}

bool has_managed_budget_obligation(sqlite3* db, const std::string& thread_id,
                                   const detail::SqliteTxObserver* obs = nullptr,
                                   detail::SqliteCheckpointStatementCache* cache = nullptr) {
    Stmt query(db, cache, Stmt::CachedSql::HasManagedBudgetObligation, obs);
    query.bind_text(1, thread_id);
    const int status = query.step();
    if (status == SQLITE_ROW) return true;
    if (status == SQLITE_DONE) return false;
    throw_sqlite_error(db, "managed budget obligation query failed");
}

void record_managed_budget_obligation(sqlite3* db, const std::string& thread_id,
                                      const detail::SqliteTxObserver* obs = nullptr) {
    Stmt insert(db, nullptr, Stmt::CachedSql::RecordManagedBudgetObligation, obs);
    insert.bind_text(1, thread_id);
    if (insert.step() != SQLITE_DONE)
        throw_sqlite_error(db, "managed budget obligation insert failed");
}

json load_managed_budget_head(sqlite3* db, const std::string& thread_id,
                              const detail::SqliteTxObserver* obs = nullptr) {
    Stmt query(db, nullptr, Stmt::CachedSql::LoadManagedBudgetHead, obs);
    query.bind_text(1, thread_id);
    const int status = query.step();
    if (status == SQLITE_DONE) return nullptr;
    if (status != SQLITE_ROW) throw_sqlite_error(db, "managed budget head query failed");
    return parse_own_json(query.column_text(0));
}

void save_managed_budget_head(sqlite3* db, const std::string& thread_id, const json& head,
                              const detail::SqliteTxObserver* obs = nullptr) {
    Stmt insert(db, nullptr, Stmt::CachedSql::SaveManagedBudgetHead, obs);
    insert.bind_text(1, thread_id);
    insert.bind_text(2, head.dump());
    if (insert.step() != SQLITE_DONE) throw_sqlite_error(db, "managed budget head write failed");
}

json load_managed_budget_effect(sqlite3* db, const std::string& thread_id,
                                const std::string& generation, const std::string& effect_id,
                                const detail::SqliteTxObserver* obs = nullptr) {
    Stmt query(db, nullptr, Stmt::CachedSql::LoadManagedBudgetEffect, obs);
    query.bind_text(1, thread_id);
    query.bind_text(2, generation);
    query.bind_text(3, effect_id);
    const int status = query.step();
    if (status == SQLITE_DONE) return nullptr;
    if (status != SQLITE_ROW) throw_sqlite_error(db, "managed budget effect query failed");
    return parse_own_json(query.column_text(0));
}

void save_managed_budget_effect(sqlite3* db, const std::string& thread_id,
                                const std::string& generation, const std::string& effect_id,
                                const json& effect,
                                const detail::SqliteTxObserver* obs = nullptr) {
    Stmt insert(db, nullptr, Stmt::CachedSql::SaveManagedBudgetEffect, obs);
    insert.bind_text(1, thread_id);
    insert.bind_text(2, generation);
    insert.bind_text(3, effect_id);
    insert.bind_text(4, effect.dump());
    if (insert.step() != SQLITE_DONE) throw_sqlite_error(db, "managed budget effect write failed");
}

std::string managed_budget_lease_key(const std::shared_ptr<OwnedManagedBudgetLease>& lease) {
    if (!lease) throw std::invalid_argument("SqliteCheckpointStore: missing managed budget lease");
    return detail::ManagedBudgetJournalAccess::storage_key(lease->scope());
}

// next_nodes ↔ JSON array (vector<string>).
json next_nodes_to_json(const std::vector<std::string>& v) {
    json arr = json::array();
    for (const auto& s : v) arr.push_back(s);
    return arr;
}
std::vector<std::string> next_nodes_from_json(const json& j) {
    std::vector<std::string> out;
    if (!j.is_array()) return out;
    for (const auto& item : j) {
        if (item.is_string()) out.push_back(item.get<std::string>());
    }
    return out;
}

// barrier_state ↔ JSON object {"barrier": ["upstream"]}
json barrier_state_to_json(const std::map<std::string, std::set<std::string>>& bs) {
    json obj = json::object();
    for (const auto& [name, set] : bs) {
        json arr = json::array();
        for (const auto& s : set) arr.push_back(s);
        obj[name] = arr;
    }
    return obj;
}
std::map<std::string, std::set<std::string>> barrier_state_from_json(const json& j) {
    std::map<std::string, std::set<std::string>> out;
    if (!j.is_object()) return out;
    for (auto [name, arr] : j.items()) {
        std::set<std::string> set;
        if (arr.is_array()) {
            for (const auto& s : arr) {
                if (s.is_string()) set.insert(s.get<std::string>());
            }
        }
        out.emplace(name, std::move(set));
    }
    return out;
}

json extract_channel_versions(const json& channel_values) {
    json out = json::object();
    if (!channel_values.is_object()) return out;
    if (!channel_values.contains("channels")) return out;
    const auto& chs = channel_values.at("channels");
    if (!chs.is_object()) return out;
    for (const auto& [name, ch] : chs.items()) {
        if (checkpoint_channel_blob_eligible(ch)) {
            out[name] = ch["version"];
        }
    }
    return out;
}

json materialize_channel_values(const json& channel_versions,
                                 const std::map<std::string, json>& blobs,
                                 uint64_t global_version) {
    json full_channels = json::object();
    if (channel_versions.is_object()) {
        for (auto [name, ver] : channel_versions.items()) {
            json entry = json::object();
            entry["version"] = ver;
            auto it = blobs.find(name);
            // Defensive: missing blob → null. Matches PG store semantics.
            entry["value"] = (it != blobs.end()) ? it->second : json();
            full_channels[name] = entry;
        }
    }
    json out = json::object();
    out["channels"] = full_channels;
    out["global_version"] = global_version;
    return out;
}

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(
        system_clock::now().time_since_epoch()).count();
}

constexpr const char* kSchemaDDL = R"SQL(
CREATE TABLE IF NOT EXISTS neograph_checkpoints (
    thread_id          TEXT    NOT NULL,
    checkpoint_id      TEXT    NOT NULL,
    parent_id          TEXT    NOT NULL DEFAULT '',
    current_node       TEXT    NOT NULL DEFAULT '',
    next_nodes         TEXT    NOT NULL DEFAULT '[]',
    interrupt_phase    TEXT    NOT NULL DEFAULT 'completed',
    barrier_state      TEXT    NOT NULL DEFAULT '{}',
    channel_versions   TEXT    NOT NULL DEFAULT '{}',
    global_version     INTEGER NOT NULL DEFAULT 0,
    metadata           TEXT    NOT NULL DEFAULT '{}',
    step               INTEGER NOT NULL DEFAULT 0,
    timestamp_ms       INTEGER NOT NULL DEFAULT 0,
    schema_version     INTEGER NOT NULL DEFAULT 2,
    checkpoint_shape   TEXT,
    save_seq           INTEGER,
    PRIMARY KEY (thread_id, checkpoint_id)
);

CREATE TABLE IF NOT EXISTS neograph_checkpoint_blobs (
    thread_id  TEXT    NOT NULL,
    channel    TEXT    NOT NULL,
    version    INTEGER NOT NULL,
    blob_data  TEXT    NOT NULL,
    PRIMARY KEY (thread_id, channel, version)
);

-- The value of a checkpoint that is not the same value as the one stored at its
-- (thread_id, channel, version), under an id made from the text it is stored as. The row of that
-- checkpoint names the id (column digest) in its shape. A row is written once.
CREATE TABLE IF NOT EXISTS neograph_checkpoint_blob_variants (
    thread_id  TEXT    NOT NULL,
    channel    TEXT    NOT NULL,
    version    INTEGER NOT NULL,
    digest     TEXT    NOT NULL,
    blob_data  TEXT    NOT NULL,
    PRIMARY KEY (thread_id, channel, version, digest)
);

CREATE TABLE IF NOT EXISTS neograph_checkpoint_writes (
    thread_id            TEXT    NOT NULL,
    parent_checkpoint_id TEXT    NOT NULL,
    seq                  INTEGER NOT NULL,
    task_id              TEXT    NOT NULL,
    task_path            TEXT    NOT NULL DEFAULT '',
    node_name            TEXT    NOT NULL DEFAULT '',
    writes_json          TEXT    NOT NULL DEFAULT '[]',
    command_json         TEXT    NOT NULL DEFAULT 'null',
    sends_json           TEXT    NOT NULL DEFAULT '[]',
    step                 INTEGER NOT NULL DEFAULT 0,
    timestamp_ms         INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (thread_id, parent_checkpoint_id, seq)
);

CREATE TABLE IF NOT EXISTS neograph_checkpoint_managed_budget_obligations (
    thread_id TEXT PRIMARY KEY
);

CREATE TABLE IF NOT EXISTS neograph_checkpoint_managed_budget_heads (
    thread_id TEXT PRIMARY KEY,
    head_json TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS neograph_checkpoint_managed_budget_effects (
    thread_id       TEXT NOT NULL,
    bank_generation TEXT NOT NULL,
    effect_id       TEXT NOT NULL,
    effect_json     TEXT NOT NULL,
    PRIMARY KEY (thread_id, bank_generation, effect_id)
);

CREATE TABLE IF NOT EXISTS neograph_checkpoint_schema_migrations (
    migration_id TEXT PRIMARY KEY
);

CREATE TABLE IF NOT EXISTS checkpoint_run_fences (
    owner_scope TEXT NOT NULL,
    run_id      TEXT NOT NULL,
    fence       INTEGER NOT NULL CHECK (fence > 0),
    PRIMARY KEY (owner_scope, run_id)
);
)SQL";

void require_fence_in_sqlite_range(const CheckpointWriteFence& fence) {
    if (fence.active() &&
        fence.fence > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw std::invalid_argument("SqliteCheckpointStore: fence exceeds SQLite INTEGER range");
    }
}

void check_and_upsert_fence_in_tx(sqlite3* db, const CheckpointWriteFence& fence,
                                   const detail::SqliteTxObserver* obs = nullptr) {
    fence.validate();
    if (!fence.active()) return;
    require_fence_in_sqlite_range(fence);
    Stmt sel(db, nullptr, Stmt::CachedSql::SelectFence, obs);
    sel.bind_text(1, fence.owner_scope);
    sel.bind_text(2, fence.run_id);
    std::uint64_t stored = 0;
    const int step_rc = sel.step();
    if (step_rc == SQLITE_ROW) {
        stored = static_cast<std::uint64_t>(sel.column_int64(0));
    } else if (step_rc != SQLITE_DONE) {
        throw_sqlite_error(db, "fence select failed");
    }
    if (stored > fence.fence) {
        throw CheckpointWriteFenceError(CheckpointWriteFenceRefusal{
            fence.owner_scope, fence.run_id, fence.fence, stored});
    }
    if (fence.fence > stored) {
        Stmt ups(db, nullptr, Stmt::CachedSql::UpsertFence, obs);
        ups.bind_text(1, fence.owner_scope);
        ups.bind_text(2, fence.run_id);
        ups.bind_int64(3, static_cast<std::int64_t>(fence.fence));
        if (ups.step() != SQLITE_DONE) {
            throw_sqlite_error(db, "fence upsert failed");
        }
    }
}

// A thread's latest checkpoint is the one saved last, as in the in-memory
// store: save_seq numbers a thread's saves, and a re-save of an ID takes the
// next number. A timestamp or step cannot order saves: a later run on a
// thread restarts at step 0, two gates of one step save the same step, and
// saves inside one millisecond share the timestamp. Rows saved before the
// column existed keep save_seq NULL and their (timestamp_ms, step) order,
// behind every numbered row. The trigger numbers a row whose writer did not
// set save_seq. Runs once the column exists.
constexpr const char* kSaveOrderDDL = R"SQL(
DROP INDEX IF EXISTS neograph_checkpoints_recent;

CREATE INDEX IF NOT EXISTS neograph_checkpoints_save_order
    ON neograph_checkpoints (thread_id, save_seq DESC, timestamp_ms DESC, step DESC);

CREATE TRIGGER IF NOT EXISTS neograph_checkpoints_save_seq
AFTER INSERT ON neograph_checkpoints
FOR EACH ROW WHEN NEW.save_seq IS NULL
BEGIN
    UPDATE neograph_checkpoints
       SET save_seq = (SELECT COALESCE(MAX(save_seq), 0) + 1
                         FROM neograph_checkpoints WHERE thread_id = NEW.thread_id)
     WHERE thread_id = NEW.thread_id AND checkpoint_id = NEW.checkpoint_id;
END;
)SQL";

constexpr const char* kDropDDL = R"SQL(
DROP TABLE IF EXISTS neograph_checkpoint_writes;
DROP TABLE IF EXISTS neograph_checkpoint_blob_variants;
DROP TABLE IF EXISTS neograph_checkpoint_blobs;
DROP TABLE IF EXISTS neograph_checkpoints;
)SQL";

} // namespace

namespace {

// The SQLite version the open's check sees: the loaded library's, unless a test set another.
std::atomic<int>& library_version_override() {
    static std::atomic<int> version{0};
    return version;
}

int library_version_seen() {
    const int set = library_version_override().load(std::memory_order_relaxed);
    return set != 0 ? set : sqlite3_libversion_number();
}

} // namespace

// ── Construction / lifetime ───────────────────────────────────────────

namespace {
// The busy timeout of the constructors that are not given one.
constexpr std::chrono::milliseconds kDefaultBusyTimeout = std::chrono::seconds(5);
}  // namespace

SqliteCheckpointStore::SqliteCheckpointStore(const std::string& db_path)
    : SqliteCheckpointStore(db_path, Options{}) {}

SqliteCheckpointStore::SqliteCheckpointStore(const std::string& db_path, CommitQueueOptions commit_queue)
    : SqliteCheckpointStore(db_path, Options{kDefaultBusyTimeout, Options{}.journal_mode, {}, {}, commit_queue}) {}

namespace detail {
void ensure_sqlite_delta_ops_registered() noexcept;
}  // namespace detail

SqliteCheckpointStore::SqliteCheckpointStore(
    const std::string& db_path, std::chrono::milliseconds busy_timeout)
    : SqliteCheckpointStore(db_path, Options{busy_timeout}) {}

SqliteCheckpointStore::SqliteCheckpointStore(
    const std::string& db_path, std::chrono::milliseconds busy_timeout,
    WriteGuard write_guard)
    : SqliteCheckpointStore(db_path, Options{busy_timeout, Options{}.journal_mode, std::move(write_guard)}) {}

SqliteCheckpointStore::SqliteCheckpointStore(
    const std::string& db_path, std::chrono::milliseconds busy_timeout,
    WriteGuard write_guard, RaiseGuard raise_guard)
    : SqliteCheckpointStore(db_path, Options{busy_timeout, Options{}.journal_mode, std::move(write_guard),
                                             std::move(raise_guard), CommitQueueOptions{}}) {}

SqliteCheckpointStore::SqliteCheckpointStore(
    const std::string& db_path, std::chrono::milliseconds busy_timeout,
    WriteGuard write_guard, RaiseGuard raise_guard, CommitQueueOptions commit_queue)
    : SqliteCheckpointStore(db_path, Options{busy_timeout, Options{}.journal_mode, std::move(write_guard),
                                             std::move(raise_guard), commit_queue}) {}

SqliteCheckpointStore::SqliteCheckpointStore(const std::string& db_path, Options options)
    : opened_generation_(::neograph::detail::register_process_generation()),
      write_guard_(std::move(options.write_guard)),
      raise_guard_(std::move(options.raise_guard)),
      journal_mode_(options.journal_mode),
      durability_(options.durability),
      commit_queue_options_(options.commit_queue) {
    const auto busy_timeout = options.busy_timeout;
    const auto commit_queue = options.commit_queue;
    if (options.journal_mode != JournalMode::Wal && options.journal_mode != JournalMode::Rollback) {
        throw std::invalid_argument("SqliteCheckpointStore: unsupported journal mode");
    }
    if (options.durability != CheckpointDurability::PerStep &&
        options.durability != CheckpointDurability::AtBarriers) {
        throw std::invalid_argument("SqliteCheckpointStore: unsupported durability mode");
    }
    if (commit_queue.enabled && (commit_queue.max_batch_members == 0 || commit_queue.max_batch_bytes == 0)) {
        throw std::invalid_argument("SqliteCheckpointStore: a commit queue cap must be at least 1");
    }
    // The save statement needs a library at least as new as the build's floor; a library loaded at run time can be
    // older than the one the build saw, and a statement that cannot be prepared would fail a run at its first save.
    if (const int loaded = library_version_seen(); loaded < required_library_version())
        throw SqliteLibraryTooOld(loaded, required_library_version());
    if (busy_timeout.count() < 0 ||
        busy_timeout.count() > std::numeric_limits<int>::max()) {
        throw std::invalid_argument("SqliteCheckpointStore: busy timeout is out of range");
    }
    if (sqlite3_open(db_path.c_str(), &db_) != SQLITE_OK) {
        std::string msg = "SqliteCheckpointStore: open failed: ";
        msg += sqlite3_errmsg(db_);
        sqlite3_close(db_);
        db_ = nullptr;
        throw std::runtime_error(std::move(msg));
    }
    try {
        auto* busy_state = register_sqlite_busy_state(db_);
        // https://www.sqlite.org/c3ref/busy_timeout.html (fetched 2026-07-21)
        // waits through transient writer contention up to the configured budget.
        if (neograph::detail::sqlite_install_subms_busy_handler(db_, busy_state, busy_timeout) !=
            SQLITE_OK) {
            throw_sqlite_error(db_, "cannot configure busy timeout");
        }
#ifdef SQLITE_DBCONFIG_ENABLE_QPSG
        // Keep query plans stable across bound parameter values so SQLite
        // builds with STAT4 or small-int reprepare masks do not recompile
        // cached statements after sqlite3_clear_bindings() / sqlite3_bind_*().
        (void)sqlite3_db_config(db_, SQLITE_DBCONFIG_ENABLE_QPSG, 1, nullptr);
#endif
        // Two stores or processes may open one database at once, as a
        // restarted host does; each step below waits for the other within
        // the busy timeout instead of failing.
        const auto deadline = std::chrono::steady_clock::now() + busy_timeout;
        // WAL gives us non-blocking readers and durable writes via fsync at
        // checkpoint time. The switch retries a concurrent first open, which
        // SQLite reports as SQLITE_BUSY without waiting (see sqlite_wal.h).
        const bool use_wal = (options.journal_mode == JournalMode::Wal);
        std::string actual_mode;
        if (const int status = neograph::detail::sqlite_set_journal_mode(
                db_, use_wal, busy_timeout, &actual_mode);
            status != SQLITE_OK) {
            throw_sqlite_error(db_, use_wal ? "cannot enable WAL journaling" : "cannot configure rollback journal");
        }
        if (use_wal) {
            for (char& ch : actual_mode) {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            wal_active_ = (actual_mode == "wal");
        }
        // Foreign keys aren't used by checkpoint tables directly, but every SQLite
        // connection enables and verifies PRAGMA foreign_keys = ON at open.
        if (std::string fk_error;
            !neograph::detail::sqlite_enable_and_verify_foreign_keys(db_, &fk_error)) {
            throw CheckpointException("SqliteCheckpointStore: " + fk_error);
        }
        // A committed write-ahead claim must survive a host crash before IO:
        // NORMAL can lose the latest WAL transactions and reissue currency.
        exec_ddl("PRAGMA synchronous=FULL;");
        exec_ddl("PRAGMA temp_store=MEMORY;");
        exec_ddl("PRAGMA cache_size=-8192;");
        if (wal_active_) {
            exec_ddl("PRAGMA wal_autocheckpoint=8192;");
        }
        // The schema and its migrations commit in one BEGIN IMMEDIATE
        // transaction; one that ends in SQLITE_BUSY rolls back and runs again.
        auto pause = std::chrono::milliseconds(1);
        while (true) {
            try {
                ensure_schema();
                break;
            } catch (const SqliteBusy&) {
#if NEOGRAPH_BUILD_THREADS
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) throw;
                std::this_thread::sleep_for(
                    std::min<std::chrono::steady_clock::duration>(pause, deadline - now));
                pause = std::min(pause * 2, std::chrono::milliseconds(50));
#else
                (void)deadline;
                (void)pause;
                throw;
#endif
            }
        }
        schema_ready_ = true;
        stmt_cache_   = std::make_unique<StatementCache>(db_);
        {
            Stmt dv_q(db_, stmt_cache_.get(), Stmt::CachedSql::PragmaDataVersion);
            if (dv_q.step() != SQLITE_ROW) throw_sqlite_error(db_, "PRAGMA data_version failed");
            stmt_cache_->set_known_data_version(dv_q.column_int64(0));
        }
        detail::ensure_sqlite_delta_ops_registered();
    } catch (...) {
        stmt_cache_.reset();
        neograph::detail::sqlite_clear_busy_handler(db_);
        unregister_sqlite_busy_state(db_);
        sqlite3_close(db_);
        db_ = nullptr;
        throw;
    }
}

SqliteLibraryTooOld::SqliteLibraryTooOld(int loaded_version, int required_version)
    : CheckpointException("SqliteCheckpointStore: the loaded SQLite library is version " +
                          std::to_string(loaded_version) + "; the store needs " + std::to_string(required_version) +
                          " or later"),
      loaded_(loaded_version),
      required_(required_version) {}

int SqliteCheckpointStore::required_library_version() noexcept { return NEOGRAPH_SQLITE_MIN_VERSION_NUMBER; }

int SqliteCheckpointStore::loaded_library_version() noexcept { return sqlite3_libversion_number(); }

void SqliteCheckpointStore::set_library_version_seen_for_test(int version) noexcept {
    library_version_override().store(version, std::memory_order_relaxed);
}

namespace {
// The name the refusal of a child's copy gives the store.
constexpr std::string_view kStoreName = "SqliteCheckpointStore";

// What an asynchronous operation of a child's copy answers: the refusal, thrown where it is awaited, on the caller's
// thread, so that nothing is handed to the checkpoint pool, whose threads may not be in this process.
template <class T>
asio::awaitable<T> refused_in_another_process() {
    co_await asio::this_coro::executor;
    throw StoreOpenedInAnotherProcess(kStoreName);
}

bool is_exact_sqlite_store(const SqliteCheckpointStore& store) noexcept {
    return typeid(store) == typeid(SqliteCheckpointStore);
}
}  // namespace

bool SqliteCheckpointStore::defers_interior_commits() const noexcept {
    return is_exact_sqlite_store(*this) &&
           durability_ == CheckpointDurability::AtBarriers &&
           wal_active_;
}

CheckpointDurability SqliteCheckpointStore::durability() const noexcept {
    return defers_interior_commits() ? CheckpointDurability::AtBarriers
                                     : CheckpointDurability::PerStep;
}

void SqliteCheckpointStore::ensure_sync_mode_locked(bool full) {
    if (sync_mode_is_full_ == full) return;
    exec_ddl(full ? "PRAGMA synchronous=FULL;" : "PRAGMA synchronous=NORMAL;");
    sync_mode_is_full_ = full;
    synchronous_pragma_count_.fetch_add(1, std::memory_order_relaxed);
}

void SqliteCheckpointStore::note_committed_full_tx_locked(int changes_before) noexcept {
    if (sqlite3_total_changes(db_) != changes_before) {
        has_unsynced_commits_.store(false, std::memory_order_release);
    }
}

void SqliteCheckpointStore::sync_barrier_locked() {
    if (!has_unsynced_commits_.load(std::memory_order_acquire)) return;
    ensure_sync_mode_locked(/*full=*/true);
    const detail::SqliteTxObserver obs{this};
    WriteTransaction transaction(db_, &obs);
    std::int64_t user_version = 0;
    {
        Stmt q(db_, "PRAGMA user_version;");
        if (q.step() != SQLITE_ROW) {
            throw_sqlite_error(db_, "PRAGMA user_version read failed");
        }
        user_version = q.column_int64(0);
    }
    const std::string set_sql = "PRAGMA user_version = " + std::to_string(user_version) + ";";
    exec_ddl(set_sql.c_str());
    transaction.commit();
    has_unsynced_commits_.store(false, std::memory_order_release);
}

void SqliteCheckpointStore::sync_barrier() {
    check_opened_in_this_process();
    if (!defers_interior_commits() ||
        !has_unsynced_commits_.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard lock(db_mutex_);
    sync_barrier_locked();
}

asio::awaitable<void> SqliteCheckpointStore::sync_barrier_async() {
    if (opened_in_another_process()) [[unlikely]] {
        co_await asio::this_coro::executor;
        throw StoreOpenedInAnotherProcess(kStoreName);
    }
    if (!defers_interior_commits() ||
        !has_unsynced_commits_.load(std::memory_order_acquire)) {
        co_return;
    }
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    sync_barrier();
    co_return;
#else
    co_await detail::run_on_blocking_pool([this] { sync_barrier(); });
#endif
}

bool SqliteCheckpointStore::opened_in_another_process() const noexcept {
    return opened_generation_ != ::neograph::detail::process_generation();
}

void SqliteCheckpointStore::check_opened_in_this_process() const {
    if (opened_in_another_process()) [[unlikely]]
        throw StoreOpenedInAnotherProcess(kStoreName);
}

SqliteCheckpointStoreClosed::SqliteCheckpointStoreClosed()
    : CheckpointException("SqliteCheckpointStore: the store was destroyed before this queued write ran; "
                          "nothing of it was stored") {}

// One asynchronous write waiting in the commit queue. It owns its arguments, and the answer for its caller.
struct SqliteCheckpointStore::DeltaSaveContext {
    const detail::CheckpointSaveDelta*                                                delta = nullptr;
    bool                                                                              produce_lineage = false;
    bool                                                                              has_data_version = false;
    sqlite3_int64                                                                     data_version = 0;
    detail::SqliteCheckpointStatementCache::LineageEntry                              staged_lineage;
    const std::unordered_map<std::string, detail::SqliteCheckpointStatementCache::LineageEntry>*
        batch_staged = nullptr;
    const std::unordered_set<std::string>*                                            batch_evicted_ids = nullptr;
};

struct SqliteCheckpointStore::QueuedWrite {
    using Kind = test_access::SqliteQueuedWriteKind;
    Kind                 kind = Kind::PendingWrite;
    std::string          thread_id;
    CheckpointWriteFence fence;
    std::size_t          bytes = 0;

    // A pending write, with the texts it stores.
    std::string  parent_checkpoint_id;
    PendingWrite write;
    std::string  writes_text;
    std::string  command_text;
    std::string  sends_text;

    // A step commit.
    Checkpoint                                       checkpoint;
    std::shared_ptr<OwnedManagedBudgetLease>         lease;
    std::string                                      lease_key;
    std::string                                      clear_writes_parent_id;
    json                                             managed_head;  // what the lease is refreshed from after the COMMIT
    std::shared_ptr<const detail::CheckpointSaveDelta> delta;
    bool                                             track_lineage = false;
    bool                                             barrier = true;
    std::shared_ptr<std::uint64_t>                   result_token;

    // The answer: the error (none: stored) and how the caller is resumed. A caller on a HostLoop gets a handoff;
    // any other caller is resumed by a post to its executor, whose work its own frame keeps.
    std::shared_ptr<std::exception_ptr>           outcome;
    // The write's own refusal when its batch failed afterwards and the batch's error replaced it in `outcome`: kept
    // here, so that it is released with the write (on the caller's side), not on the drain's thread.
    std::exception_ptr                            replaced;

    // The answer becomes `error`; an error the write already had is kept in `replaced`, not released here.
    void fail_with(const std::exception_ptr& error) noexcept {
        replaced = std::move(*outcome);
        *outcome = error;
    }
    std::shared_ptr<async::detail::LoopHandoff>   handoff;
    asio::any_io_executor                         executor;
    std::shared_ptr<async::detail::Resume>        resume;

    // Who releases the write, and with it all it carries, agreed under this lock (never the queue's). The answer
    // marks the write answered. While the caller's coroutine is there, the answer parks the queue's reference in the
    // write itself, and the coroutine's end takes it out and lets go of it on its own thread, so the write is
    // released there. A coroutine that ended before its answer (its HostLoop was destroyed) marked the write; the
    // queue then holds it alone and keeps it off the drain's thread (CommitQueue::orphans).
    std::mutex                   release_lock;
    bool                         answered   = false;
    bool                         frame_gone = false;
    std::shared_ptr<QueuedWrite> parked;
    std::shared_ptr<QueuedWrite> next_orphan;
};

// The queue's lock guards everything but `drain_hooks` and `taken` (the drain's own), `answered`, `closed` (made once,
// before any write) and the orphans (their own lock). A queued write is shared with its caller's coroutine; neither
// the queue nor the drain ever lets go of the last reference to a write: what the write carries is released on the
// caller's side, or, for a write whose caller's coroutine is gone, by the thread of a later write or the destructor.
struct SqliteCheckpointStore::CommitQueue {
    CommitQueueOptions                        options;
    std::mutex                                mutex;
    std::condition_variable                   wake;
    std::deque<std::shared_ptr<QueuedWrite>>  queue;
    bool                                      in_flight = false;
    bool                                      closing   = false;
    test_access::SqliteCommitQueueTestHooks   hooks;
    test_access::SqliteCommitQueueTestHooks   drain_hooks;
    // Where the drain takes every queued write at once (after a throw of its own, and at the close), by a swap with
    // `queue`: made with the queue, so that taking them allocates nothing. Empty between those moments.
    std::deque<std::shared_ptr<QueuedWrite>>  taken;
    std::atomic<std::uint64_t>                answered{0};
    // The answer of every write that the store's close leaves unstarted or that arrives during it: one error for
    // all of them, so that answering them allocates no error per write.
    std::exception_ptr                        closed;
    std::thread                               drain;

    // The writes answered after their caller's coroutine had ended (a HostLoop destroyed it): the queue held the last
    // reference, so it keeps them here instead of releasing them on the drain's thread. The next write's thread
    // releases them once the queue's lock is released, and the destructor releases what is left once the drain
    // ended. A list through the writes themselves, so that keeping one allocates nothing. Taken after the queue's
    // lock when both are held.
    std::mutex                   orphans_mutex;
    std::shared_ptr<QueuedWrite> orphans;

    void keep_orphan(std::shared_ptr<QueuedWrite> write) noexcept {
        const std::lock_guard lock(orphans_mutex);
        write->next_orphan = std::move(orphans);
        orphans            = std::move(write);
    }
    std::shared_ptr<QueuedWrite> take_orphans() noexcept {
        const std::lock_guard lock(orphans_mutex);
        return std::move(orphans);
    }
    static void release_orphans(std::shared_ptr<QueuedWrite> list) noexcept {
        // One at a time, so that a long list is not released by recursion.
        while (list) {
            auto next = std::move(list->next_orphan);
            list      = std::move(next);
        }
    }
};

SqliteCheckpointStore::CommitQueue& SqliteCheckpointStore::commit_queue_state() {
    // Made by the first queued write, so that a store without one allocates nothing for the queue.
    std::call_once(commit_queue_once_, [this] {
        auto made     = std::make_unique<CommitQueue>();
        made->options = commit_queue_options_;
        made->closed  = std::make_exception_ptr(SqliteCheckpointStoreClosed());
        commit_queue_ = std::move(made);
    });
    return *commit_queue_;
}

SqliteCheckpointStore::~SqliteCheckpointStore() {
    if (opened_in_another_process()) {
        // The copy that a child made by fork inherited. SQLite's close must not run on the parent's connection here,
        // the drain's thread is not in this process, and a thread of the parent may have held the queue's lock or the
        // store's at the fork. The copy of the queue is let go of without being destroyed: destroying it would wait
        // for nothing but would destroy a std::thread that still names the parent's drain, which ends the process. So
        // the destructor calls nothing of SQLite, joins nothing and locks nothing; the connection and the queue stay
        // as the child inherited them until it execs or exits.
        static_cast<void>(stmt_cache_.release());
        static_cast<void>(commit_queue_.release());
        return;
    }
    close_commit_queue();
    stmt_cache_.reset();
    if (db_) {
        neograph::detail::sqlite_clear_busy_handler(db_);
        unregister_sqlite_busy_state(db_);
        sqlite3_close(db_);
    }
}

void SqliteCheckpointStore::exec_ddl(const char* sql) {
    char* err = nullptr;
    if (const int status = sqlite3_exec(db_, sql, nullptr, nullptr, &err); status != SQLITE_OK) {
        std::string msg = "SqliteCheckpointStore: exec failed: ";
        if (err) {
            msg += err;
            sqlite3_free(err);
        }
        throw_sqlite_status(status, std::move(msg));
    }
}

void SqliteCheckpointStore::ensure_schema() {
    ensure_sync_mode_locked(/*full=*/true);
    const int changes_before = sqlite3_total_changes(db_);
    WriteTransaction transaction(db_);
    exec_ddl(kSchemaDDL);
    // Older databases lack the lossless structural residue. This inspects only
    // table metadata, never checkpoint history, and preserves legacy payloads.
    bool has_checkpoint_shape = false;
    bool has_save_seq = false;
    {
        Stmt columns(db_, "PRAGMA table_info(neograph_checkpoints)");
        int column_status;
        while ((column_status = columns.step()) == SQLITE_ROW) {
            const auto column = columns.column_text(1);
            if (column == "checkpoint_shape") has_checkpoint_shape = true;
            if (column == "save_seq") has_save_seq = true;
        }
        if (column_status != SQLITE_DONE) throw_sqlite_error(db_, "checkpoint schema lookup failed");
    }
    if (!has_checkpoint_shape)
        exec_ddl("ALTER TABLE neograph_checkpoints ADD COLUMN checkpoint_shape TEXT;");
    // Adding a nullable column rewrites no row: existing rows stay legacy.
    if (!has_save_seq)
        exec_ddl("ALTER TABLE neograph_checkpoints ADD COLUMN save_seq INTEGER;");
    exec_ddl(kSaveOrderDDL);
    Stmt migration(db_,
        "SELECT 1 FROM neograph_checkpoint_schema_migrations "
        "WHERE migration_id = 'managed_budget_finite_scope_v2'");
    const int status = migration.step();
    if (status != SQLITE_ROW && status != SQLITE_DONE)
        throw_sqlite_error(db_, "managed budget migration lookup failed");
    if (status == SQLITE_DONE) {
        // Backfill once using the saver classifier, not reported unbounded
        // usage. Existing flags and journal obligations are never removed.
        Stmt retained(db_, "SELECT thread_id, metadata FROM neograph_checkpoints");
        int retained_status;
        while ((retained_status = retained.step()) == SQLITE_ROW) {
            bool obligation = true;
            try {
                Checkpoint checkpoint;
                checkpoint.metadata = parse_own_json(retained.column_text(1));
                restore_checkpoint_storage_envelope(checkpoint);
                obligation = detail::ManagedBudgetJournalAccess::checkpoint_requires_obligation(checkpoint);
            } catch (const std::exception&) {
                // Malformed retained custody is denial-only evidence.
            }
            if (obligation) record_managed_budget_obligation(db_, retained.column_text(0));
        }
        if (retained_status != SQLITE_DONE)
            throw_sqlite_error(db_, "retained managed budget migration failed");
        exec_ddl(
            "INSERT INTO neograph_checkpoint_schema_migrations (migration_id) "
            "VALUES ('managed_budget_finite_scope_v2') ON CONFLICT (migration_id) DO NOTHING");
    }
    transaction.commit();
    note_committed_full_tx_locked(changes_before);
}

void SqliteCheckpointStore::drop_schema() {
    check_opened_in_this_process();
    std::lock_guard lock(db_mutex_);
    if (write_guard_)
        throw std::logic_error("SqliteCheckpointStore: guarded schema cannot be dropped");
    ensure_sync_mode_locked(/*full=*/true);
    if (stmt_cache_) stmt_cache_->clear();
    exec_ddl(kDropDDL);
    exec_ddl(kSchemaDDL);
    exec_ddl(kSaveOrderDDL);
    has_unsynced_commits_.store(false, std::memory_order_release);
}

void SqliteCheckpointStore::set_raise_guard(RaiseGuard raise_guard) {
    check_opened_in_this_process();
    std::lock_guard lock(hook_mutex_);
    raise_guard_ = std::move(raise_guard);
}

void SqliteCheckpointStore::set_before_write_hook(BeforeWriteHook before_write_hook) {
    check_opened_in_this_process();
    std::lock_guard lock(hook_mutex_);
    before_write_hook_ = std::move(before_write_hook);
}

void SqliteCheckpointStore::invoke_before_write_hook(
    const std::string& thread_id, const CheckpointWriteFence& fence) {
    fence.validate();
    BeforeWriteHook hook;
    {
        std::lock_guard lock(hook_mutex_);
        hook = before_write_hook_;
    }
    if (hook) hook(thread_id, fence);
}

void SqliteCheckpointStore::invoke_raise_guard(
    const std::string& owner_scope, const std::string& run_id, std::uint64_t min_fence) {
    RaiseGuard guard;
    {
        std::lock_guard lock(hook_mutex_);
        guard = raise_guard_;
    }
    if (guard) guard(owner_scope, run_id, min_fence);
}

std::uint64_t SqliteCheckpointStore::raise_fence(
    const std::string& owner_scope, const std::string& run_id, std::uint64_t min_fence) {
    check_opened_in_this_process();
    if (run_id.empty() || min_fence == 0) {
        throw std::invalid_argument(
            "SqliteCheckpointStore::raise_fence requires non-empty run_id and min_fence > 0");
    }
    if (min_fence > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw std::invalid_argument("SqliteCheckpointStore: fence exceeds SQLite INTEGER range");
    }
    std::lock_guard lock(db_mutex_);
    ensure_sync_mode_locked(/*full=*/true);
    const int changes_before = sqlite3_total_changes(db_);
    const detail::SqliteTxObserver obs{this};
    WriteTransaction transaction(db_, &obs);
    Stmt sel(db_, nullptr, Stmt::CachedSql::SelectFence, &obs);
    sel.bind_text(1, owner_scope);
    sel.bind_text(2, run_id);
    std::uint64_t stored = 0;
    const int step_rc = sel.step();
    if (step_rc == SQLITE_ROW) {
        stored = static_cast<std::uint64_t>(sel.column_int64(0));
    } else if (step_rc != SQLITE_DONE) {
        throw_sqlite_error(db_, "raise_fence select failed");
    }
    if (min_fence > stored) {
        Stmt ups(db_, nullptr, Stmt::CachedSql::UpsertFence, &obs);
        ups.bind_text(1, owner_scope);
        ups.bind_text(2, run_id);
        ups.bind_int64(3, static_cast<std::int64_t>(min_fence));
        if (ups.step() != SQLITE_DONE) {
            throw_sqlite_error(db_, "raise_fence upsert failed");
        }
        stored = min_fence;
    }
    invoke_raise_guard(owner_scope, run_id, min_fence);
    transaction.commit();
    note_committed_full_tx_locked(changes_before);
    return stored;
}

std::uint64_t SqliteCheckpointStore::load_fence(
    const std::string& owner_scope, const std::string& run_id) {
    check_opened_in_this_process();
    if (run_id.empty()) return 0;
    std::lock_guard lock(db_mutex_);
    Stmt sel(db_, stmt_cache_.get(), Stmt::CachedSql::SelectFence);
    sel.bind_text(1, owner_scope);
    sel.bind_text(2, run_id);
    const int step_rc = sel.step();
    if (step_rc == SQLITE_ROW) {
        return static_cast<std::uint64_t>(sel.column_int64(0));
    }
    if (step_rc != SQLITE_DONE) {
        throw_sqlite_error(db_, "load_fence select failed");
    }
    return 0;
}

// ── save() ────────────────────────────────────────────────────────────

void SqliteCheckpointStore::save(const Checkpoint& cp) {
    save(cp, CheckpointWriteFence{});
}

void SqliteCheckpointStore::save(const Checkpoint& cp,
                                 const CheckpointWriteFence& fence) {
    (void)save_with_delta_impl(cp, &fence, nullptr, /*track_lineage=*/false);
}

std::uint64_t SqliteCheckpointStore::save_with_delta_impl(
    const Checkpoint& cp,
    const CheckpointWriteFence* fence,
    const detail::CheckpointSaveDelta* delta,
    bool track_lineage) {
    check_opened_in_this_process();
    const CheckpointWriteFence effective = fence ? *fence : CheckpointWriteFence{};
    invoke_before_write_hook(cp.thread_id, effective);
    std::lock_guard lock(db_mutex_);
    ensure_sync_mode_locked(/*full=*/true);
    const int changes_before = sqlite3_total_changes(db_);
    const detail::SqliteTxObserver obs{this};
    WriteTransaction transaction(db_, &obs);
    check_and_upsert_fence_in_tx(db_, effective, &obs);
    if (write_guard_) write_guard_(db_, cp.thread_id);
    DeltaSaveContext delta_ctx;
    delta_ctx.delta           = delta;
    delta_ctx.produce_lineage = track_lineage;
    save_locked(cp, track_lineage ? &delta_ctx : nullptr);
    transaction.commit();
    note_committed_full_tx_locked(changes_before);
    if (stmt_cache_) {
        if (track_lineage) {
            return stmt_cache_->publish_lineage(cp.id, std::move(delta_ctx.staged_lineage));
        }
        stmt_cache_->evict_lineage_id(cp.id);
    }
    return 0;
}

void SqliteCheckpointStore::save_locked(const Checkpoint& cp, DeltaSaveContext* delta_ctx) {
    const detail::SqliteTxObserver obs{this};
    const auto metadata = checkpoint_storage_metadata(cp);
    // Custody denial only: this is not proof that any bank is authentic.
    // Record in the payload transaction, independently of metadata/overwrites.
    if (detail::ManagedBudgetJournalAccess::checkpoint_requires_obligation(cp)) {
        record_managed_budget_obligation(db_, cp.thread_id, &obs);
    }
    const bool wants_delta =
        delta_ctx != nullptr && delta_ctx->delta != nullptr &&
        delta_ctx->delta->parent_token != 0 &&
        !delta_ctx->delta->inherited_channels.empty() &&
        cp.parent_id == delta_ctx->delta->parent_id;
    // Query PRAGMA data_version lazily only when a delta skip might apply so
    // non-delta and standalone saves keep identical SQLite statement traces.
    if (wants_delta && !delta_ctx->has_data_version) {
        Stmt dv_q(db_, stmt_cache_.get(), Stmt::CachedSql::PragmaDataVersion);
        if (dv_q.step() != SQLITE_ROW) throw_sqlite_error(db_, "PRAGMA data_version failed");
        delta_ctx->data_version     = dv_q.column_int64(0);
        delta_ctx->has_data_version = true;
        if (stmt_cache_) stmt_cache_->set_known_data_version(delta_ctx->data_version);
    }
    if (delta_ctx != nullptr && delta_ctx->produce_lineage) {
        delta_ctx->staged_lineage.thread_id = cp.thread_id;
        delta_ctx->staged_lineage.token     = 0;
        delta_ctx->staged_lineage.data_version =
            delta_ctx->has_data_version
                ? delta_ctx->data_version
                : (stmt_cache_ ? stmt_cache_->known_data_version() : 0);
        delta_ctx->staged_lineage.channels.clear();
    }
    const detail::SqliteCheckpointStatementCache::LineageEntry* parent_entry = nullptr;
    bool lineage_ok = false;
    if (wants_delta) {
        if (delta_ctx->batch_staged != nullptr) {
            const auto bit = delta_ctx->batch_staged->find(delta_ctx->delta->parent_id);
            if (bit != delta_ctx->batch_staged->end()) parent_entry = &bit->second;
        }
        if (parent_entry == nullptr && stmt_cache_ != nullptr &&
            (delta_ctx->batch_evicted_ids == nullptr ||
             !delta_ctx->batch_evicted_ids->contains(delta_ctx->delta->parent_id))) {
            parent_entry = stmt_cache_->find_lineage(delta_ctx->delta->parent_id);
        }
        if (parent_entry != nullptr &&
            parent_entry->thread_id == cp.thread_id &&
            parent_entry->token == delta_ctx->delta->parent_token &&
            delta_ctx->has_data_version &&
            delta_ctx->data_version > 0 &&
            parent_entry->data_version == delta_ctx->data_version) {
            lineage_ok = true;
        }
    }
    // 1. Blobs. One statement per non-inherited channel: it inserts the value at its base address
    // (thread, channel, version) when that is free, and when the address holds a different text it
    // reports that text. Trusted parent lineage channels with matching version skip serialization
    // and blob SQL statements completely ([8.O-K1]).
    std::map<std::string, std::string> variants;
    if (cp.channel_values.is_object() &&
        cp.channel_values.contains("channels")) {
        const auto& chs = cp.channel_values.at("channels");
        if (chs.is_object()) {
            // Buffers declared before Stmt handles so SQLITE_STATIC pointers remain valid until
            // Stmt::~Stmt() / reset().
            std::string         chan_name;
            std::string         val_text;
            std::string         variant_id;
            std::optional<Stmt> blob_ins;
            std::optional<Stmt> variant_ins;
            for (const auto& [name, ch] : chs.items()) {
                if (!checkpoint_channel_blob_eligible(ch)) continue;
                const int64_t ver = ch["version"].get<int64_t>();
                chan_name         = name;

                if (lineage_ok && delta_ctx->delta->inherited_channels.contains(chan_name)) {
                    const auto pit = parent_entry->channels.find(chan_name);
                    if (pit != parent_entry->channels.end() && pit->second.version == ver) {
                        if (!pit->second.variant_digest.empty()) {
                            variants[chan_name] = pit->second.variant_digest;
                        }
                        if (delta_ctx->produce_lineage) {
                            delta_ctx->staged_lineage.channels.emplace(chan_name, pit->second);
                        }
                        continue;
                    }
                }

                val_text = to_text(ch["value"]);
                if (!blob_ins) blob_ins.emplace(db_, nullptr, Stmt::CachedSql::InsertBlob, &obs);
                blob_ins->reset();
                blob_ins->bind_text_static(1, cp.thread_id);
                blob_ins->bind_text_static(2, chan_name);
                blob_ins->bind_int64(3, ver);
                blob_ins->bind_text_static(4, val_text);
                const int status = blob_ins->step();
                if (status == SQLITE_DONE) {
                    if (delta_ctx != nullptr && delta_ctx->produce_lineage) {
                        delta_ctx->staged_lineage.channels.emplace(
                            chan_name,
                            detail::SqliteCheckpointStatementCache::LineageChannel{ver, {}});
                    }
                    continue;
                }
                if (status != SQLITE_ROW) throw_sqlite_error(db_, "blob insert failed");
                if (blob_ins->column_text_is(0, val_text)) {
                    if (blob_ins->step() != SQLITE_DONE) throw_sqlite_error(db_, "blob insert failed");
                    if (delta_ctx != nullptr && delta_ctx->produce_lineage) {
                        delta_ctx->staged_lineage.channels.emplace(
                            chan_name,
                            detail::SqliteCheckpointStatementCache::LineageChannel{ver, {}});
                    }
                    continue;
                }
                const auto stored_text = blob_ins->column_text(0);
                if (blob_ins->step() != SQLITE_DONE) throw_sqlite_error(db_, "blob insert failed");
                json stored_value;
                try {
                    stored_value = parse_text(stored_text);
                } catch (const json::parse_error&) {
                    throw CheckpointStoredValueDamaged(cp.thread_id, chan_name, ver);
                }
                if (detail::checkpoint_blob_values_equal(stored_value, ch["value"])) {
                    if (delta_ctx != nullptr && delta_ctx->produce_lineage) {
                        delta_ctx->staged_lineage.channels.emplace(
                            chan_name,
                            detail::SqliteCheckpointStatementCache::LineageChannel{ver, {}});
                    }
                    continue;
                }
                // Another value: stored under the id of the text its row holds.
                variant_id = detail::checkpoint_blob_variant_id(val_text);
                if (!variant_ins)
                    variant_ins.emplace(db_, nullptr, Stmt::CachedSql::InsertBlobVariant, &obs);
                variant_ins->reset();
                variant_ins->bind_text_static(1, cp.thread_id);
                variant_ins->bind_text_static(2, chan_name);
                variant_ins->bind_int64(3, ver);
                variant_ins->bind_text_static(4, variant_id);
                variant_ins->bind_text_static(5, val_text);
                if (variant_ins->step() != SQLITE_DONE) throw_sqlite_error(db_, "blob variant insert failed");
                variants[chan_name] = variant_id;
                if (delta_ctx != nullptr && delta_ctx->produce_lineage) {
                    delta_ctx->staged_lineage.channels.emplace(
                        chan_name,
                        detail::SqliteCheckpointStatementCache::LineageChannel{ver, variant_id});
                }
            }
        }
    }
    const auto shape = detail::checkpoint_storage_shape_with_variants(cp, variants);

    // 2. Checkpoint row (upsert on PK).
    const json channel_versions = extract_channel_versions(cp.channel_values);
    // This legacy SQL index field is not the original JSON scalar; the shared
    // shape retains its exact presence/type/value, including null or overflow.
    constexpr int64_t global_version = 0;

    // Declare string buffers before Stmt so SQLITE_STATIC stays valid until Stmt::~Stmt().
    const std::string next_nodes_text      = to_text(next_nodes_to_json(cp.next_nodes));
    const std::string phase_text           = std::string(to_string(cp.interrupt_phase));
    const std::string barrier_text         = to_text(barrier_state_to_json(cp.barrier_state));
    const std::string channel_versions_txt = to_text(channel_versions);
    const std::string metadata_text        = to_text(metadata);
    const std::string shape_text           = shape.dump();

    // The writer transaction serializes saves, so the thread's next save_seq
    // is exact. A re-saved ID takes it too: it becomes the latest checkpoint.
    Stmt cp_ins(db_, nullptr, Stmt::CachedSql::UpsertCheckpoint, &obs);
    cp_ins.bind_text_static(1,  cp.thread_id);
    cp_ins.bind_text_static(2,  cp.id);
    cp_ins.bind_text_static(3,  cp.parent_id);
    cp_ins.bind_text_static(4,  cp.current_node);
    cp_ins.bind_text_static(5,  next_nodes_text);
    cp_ins.bind_text_static(6,  phase_text);
    cp_ins.bind_text_static(7,  barrier_text);
    cp_ins.bind_text_static(8,  channel_versions_txt);
    cp_ins.bind_int64      (9,  global_version);
    cp_ins.bind_text_static(10, metadata_text);
    cp_ins.bind_int64      (11, cp.step);
    cp_ins.bind_int64      (12, cp.timestamp);
    cp_ins.bind_int        (13, cp.schema_version);
    cp_ins.bind_text_static(14, shape_text);
    if (cp_ins.step() != SQLITE_DONE) {
        throw_sqlite_error(db_, "checkpoint insert failed");
    }
}

// ── load helpers ──────────────────────────────────────────────────────

namespace {

struct LoadedShell {
    Checkpoint cp;
    json channel_versions;
    int64_t global_version = 0;
    json checkpoint_shape;
};

LoadedShell stmt_to_loaded(Stmt& q) {
    LoadedShell ls;
    ls.cp.thread_id        = q.column_text (0);
    ls.cp.id               = q.column_text (1);
    ls.cp.parent_id        = q.column_text (2);
    ls.cp.current_node     = q.column_text (3);
    ls.cp.next_nodes       = next_nodes_from_json(parse_text(q.column_text(4)));
    ls.cp.interrupt_phase  = parse_checkpoint_phase(q.column_text(5));
    ls.cp.barrier_state    = barrier_state_from_json(parse_text(q.column_text(6)));
    ls.channel_versions    = parse_text(q.column_text(7));
    ls.global_version      = q.column_int64(8);
    ls.cp.metadata         = parse_text(q.column_text(9));
    ls.cp.step             = q.column_int64(10);
    ls.cp.timestamp        = q.column_int64(11);
    ls.cp.schema_version   = q.column_int  (12);
    if (!q.column_is_null(13)) ls.checkpoint_shape = parse_own_json(q.column_text(13));
    return ls;
}

// The value of each channel that channel_versions names, at its address: the base address
// (thread, channel, version), or the second value of that address that `variants` gives an id.
std::map<std::string, json> fetch_blobs(sqlite3* db,
                                         const std::string& thread_id,
                                         const json& channel_versions,
                                         const std::map<std::string, std::string>& variants,
                                         const detail::SqliteTxObserver* obs = nullptr,
                                         detail::SqliteCheckpointStatementCache* cache = nullptr) {
    std::map<std::string, json> out;
    if (!channel_versions.is_object() || channel_versions.empty()) return out;

    Stmt q(db, cache, Stmt::CachedSql::SelectBlob, obs);
    // Prepared only for a checkpoint that names a second value.
    std::optional<Stmt> variant_q;
    if (!variants.empty())
        variant_q.emplace(db, cache, Stmt::CachedSql::SelectBlobVariant, obs);
    for (auto [name, ver] : channel_versions.items()) {
        const auto variant = variants.find(name);
        Stmt& query = variant == variants.end() ? q : *variant_q;
        query.reset();
        query.bind_text(1, thread_id);
        query.bind_text(2, name);
        query.bind_int64(3, ver.get<int64_t>());
        if (variant != variants.end()) query.bind_text(4, variant->second);
        const int status = query.step();
        if (status == SQLITE_ROW) {
            out.emplace(name, parse_text(query.column_text(0)));
        } else if (status != SQLITE_DONE) {
            throw_sqlite_error(db, "checkpoint blob lookup failed");
        }
    }
    return out;
}

Checkpoint finish_load(sqlite3* db, LoadedShell ls,
                       const detail::SqliteTxObserver* obs = nullptr,
                       detail::SqliteCheckpointStatementCache* cache = nullptr) {
    // The second values the shape names; a shape that this build does not read is refused here.
    std::map<std::string, std::string> variants;
    if (!ls.checkpoint_shape.is_null())
        variants = detail::checkpoint_shape_blob_variants(ls.checkpoint_shape);
    auto blobs = fetch_blobs(db, ls.cp.thread_id, ls.channel_versions, variants, obs, cache);
    if (ls.checkpoint_shape.is_null()) {
        ls.cp.channel_values = materialize_channel_values(
            ls.channel_versions, blobs, static_cast<uint64_t>(ls.global_version));
    } else {
        restore_checkpoint_storage_shape(ls.cp, ls.checkpoint_shape, blobs);
    }
    restore_checkpoint_storage_envelope(ls.cp);
    return ls.cp;
}

std::pair<Checkpoint, std::uint64_t> finish_load_with_token_locked(
    sqlite3* db,
    Stmt& active_shell_stmt,
    detail::SqliteCheckpointStatementCache* cache) {
    // Keeping `active_shell_stmt` busy (un-reset after SQLITE_ROW) holds SQLite's
    // read snapshot across LoadCheckpoint, PRAGMA data_version, and fetch_blobs in
    // both rollback and WAL modes without extra BEGIN/COMMIT statements.
    if (active_shell_stmt.get() == nullptr || sqlite3_stmt_busy(active_shell_stmt.get()) == 0) {
        throw std::logic_error(
            "SqliteCheckpointStore: shell statement must remain active across token load");
    }
    LoadedShell ls = stmt_to_loaded(active_shell_stmt);

    Stmt dv_q(db, cache, Stmt::CachedSql::PragmaDataVersion);
    if (dv_q.step() != SQLITE_ROW) throw_sqlite_error(db, "PRAGMA data_version failed");
    const std::int64_t dv = dv_q.column_int64(0);
    if (cache) cache->set_known_data_version(dv);

    detail::SqliteCheckpointStatementCache::LineageEntry entry;
    entry.thread_id    = ls.cp.thread_id;
    entry.data_version = dv;
    std::map<std::string, std::string> variants;
    if (!ls.checkpoint_shape.is_null()) {
        variants = detail::checkpoint_shape_blob_variants(ls.checkpoint_shape);
    }
    if (ls.channel_versions.is_object()) {
        for (const auto& [name, ver] : ls.channel_versions.items()) {
            std::int64_t v = 0;
            if (ver.is_number_integer()) {
                v = ver.get<std::int64_t>();
            } else if (ver.is_number_unsigned()) {
                const auto u = ver.get<std::uint64_t>();
                if (u <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                    v = static_cast<std::int64_t>(u);
                } else {
                    continue;
                }
            } else {
                continue;
            }
            const auto vit = variants.find(name);
            entry.channels.emplace(
                name, detail::SqliteCheckpointStatementCache::LineageChannel{
                          v, vit != variants.end() ? vit->second : std::string{}});
        }
    }
    Checkpoint cp = finish_load(db, std::move(ls), nullptr, cache);
    const std::uint64_t token = cache ? cache->publish_lineage(cp.id, std::move(entry)) : 0;
    return {std::move(cp), token};
}

} // namespace

std::pair<std::optional<Checkpoint>, std::uint64_t>
SqliteCheckpointStore::load_latest_with_token_impl(const std::string& thread_id) {
    check_opened_in_this_process();
    std::lock_guard lock(db_mutex_);
    Stmt q(db_, stmt_cache_.get(), Stmt::CachedSql::LoadLatestCheckpoint);
    q.bind_text(1, thread_id);
    if (q.step() != SQLITE_ROW) return {std::nullopt, 0};
    auto loaded = finish_load_with_token_locked(db_, q, stmt_cache_.get());
    return {std::move(loaded.first), loaded.second};
}

std::pair<std::optional<Checkpoint>, std::uint64_t>
SqliteCheckpointStore::load_by_id_with_token_impl(const std::string& id) {
    check_opened_in_this_process();
    std::lock_guard lock(db_mutex_);
    Stmt q(db_, stmt_cache_.get(), Stmt::CachedSql::LoadCheckpointById);
    q.bind_text(1, id);
    if (q.step() != SQLITE_ROW) return {std::nullopt, 0};
    auto loaded = finish_load_with_token_locked(db_, q, stmt_cache_.get());
    return {std::move(loaded.first), loaded.second};
}

std::optional<Checkpoint> SqliteCheckpointStore::load_latest(
    const std::string& thread_id) {
    check_opened_in_this_process();
    std::lock_guard lock(db_mutex_);
    Stmt q(db_, stmt_cache_.get(), Stmt::CachedSql::LoadLatestCheckpoint);
    q.bind_text(1, thread_id);
    if (q.step() != SQLITE_ROW) return std::nullopt;
    return finish_load(db_, stmt_to_loaded(q), nullptr, stmt_cache_.get());
}

std::optional<Checkpoint> SqliteCheckpointStore::load_by_id(
    const std::string& id) {
    check_opened_in_this_process();
    std::lock_guard lock(db_mutex_);
    Stmt q(db_, stmt_cache_.get(), Stmt::CachedSql::LoadCheckpointById);
    q.bind_text(1, id);
    if (q.step() != SQLITE_ROW) return std::nullopt;
    return finish_load(db_, stmt_to_loaded(q), nullptr, stmt_cache_.get());
}

std::vector<Checkpoint> SqliteCheckpointStore::list(
    const std::string& thread_id, int limit) {
    check_opened_in_this_process();
    std::lock_guard lock(db_mutex_);
    Stmt q(db_, stmt_cache_.get(), Stmt::CachedSql::ListCheckpoints);
    q.bind_text(1, thread_id);
    q.bind_int(2, limit);
    std::vector<Checkpoint> out;
    while (q.step() == SQLITE_ROW) {
        out.push_back(finish_load(db_, stmt_to_loaded(q), nullptr, stmt_cache_.get()));
    }
    return out;
}

void SqliteCheckpointStore::delete_thread(const std::string& thread_id) {
    delete_thread(thread_id, CheckpointWriteFence{});
}

void SqliteCheckpointStore::delete_thread(const std::string& thread_id,
                                          const CheckpointWriteFence& fence) {
    check_opened_in_this_process();
    invoke_before_write_hook(thread_id, fence);
    std::lock_guard lock(db_mutex_);
    ensure_sync_mode_locked(/*full=*/true);
    const int changes_before = sqlite3_total_changes(db_);
    const detail::SqliteTxObserver obs{this};
    WriteTransaction transaction(db_, &obs);
    check_and_upsert_fence_in_tx(db_, fence, &obs);
    if (write_guard_) write_guard_(db_, thread_id);
    for (const auto sql_id : {
        Stmt::CachedSql::DeleteThreadWrites,
        Stmt::CachedSql::DeleteThreadBlobs,
        Stmt::CachedSql::DeleteThreadBlobVariants,
        Stmt::CachedSql::DeleteThreadCheckpoints
    }) {
        Stmt q(db_, nullptr, sql_id, &obs);
        q.bind_text(1, thread_id);
        if (q.step() != SQLITE_DONE) {
            throw_sqlite_error(db_, "delete_thread step failed");
        }
    }
    transaction.commit();
    note_committed_full_tx_locked(changes_before);
    if (stmt_cache_) stmt_cache_->evict_lineage_thread(thread_id);
}

bool SqliteCheckpointStore::requires_managed_budget(const std::string& thread_id) {
    check_opened_in_this_process();
    std::lock_guard lock(db_mutex_);
    return has_managed_budget_obligation(db_, thread_id, nullptr, stmt_cache_.get());
}

asio::awaitable<bool> SqliteCheckpointStore::requires_managed_budget_async(
    std::string thread_id) {
    check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (is_exact_sqlite_store(*this)) {
        co_return requires_managed_budget(thread_id);
    }
#endif
    co_return co_await CheckpointStore::requires_managed_budget_async(std::move(thread_id));
}

std::shared_ptr<OwnedManagedBudgetLease> SqliteCheckpointStore::acquire_managed_budget_lease(
    const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
    const std::string& expected_checkpoint_commitment) {
    return acquire_managed_budget_lease(
        scope, expected_checkpoint_id, expected_checkpoint_commitment, CheckpointWriteFence{});
}

std::shared_ptr<OwnedManagedBudgetLease> SqliteCheckpointStore::acquire_managed_budget_lease(
    const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
    const std::string& expected_checkpoint_commitment, const CheckpointWriteFence& fence) {
    check_opened_in_this_process();
    const auto key = detail::ManagedBudgetJournalAccess::storage_key(scope);
    invoke_before_write_hook(key, fence);
    std::lock_guard lock(db_mutex_);
    ensure_sync_mode_locked(/*full=*/true);
    const int changes_before = sqlite3_total_changes(db_);
    const detail::SqliteTxObserver obs{this};
    WriteTransaction transaction(db_, &obs);
    check_and_upsert_fence_in_tx(db_, fence, &obs);
    if (write_guard_) write_guard_(db_, key);
    auto head = load_managed_budget_head(db_, key, &obs);
    const bool prior_obligation = has_managed_budget_obligation(db_, key, &obs);
    if (!head.is_null() && !expected_checkpoint_id.empty()) {
        Stmt source(db_, nullptr, Stmt::CachedSql::LoadCheckpointByThreadAndId, &obs);
        source.bind_text(1, key);
        source.bind_text(2, expected_checkpoint_id);
        const int status = source.step();
        if (status == SQLITE_DONE)
            throw std::runtime_error("SqliteCheckpointStore: managed budget source checkpoint is missing");
        if (status != SQLITE_ROW) throw_sqlite_error(db_, "managed budget source lookup failed");
        const auto checkpoint = finish_load(db_, stmt_to_loaded(source), &obs);
        if (managed_budget_checkpoint_commitment(checkpoint) != expected_checkpoint_commitment)
            throw std::runtime_error("SqliteCheckpointStore: managed budget source commitment mismatch");
    }
    auto lease = detail::ManagedBudgetJournalAccess::acquire(
        head, prior_obligation, scope, expected_checkpoint_id, expected_checkpoint_commitment);
    if (!lease)
        throw std::logic_error("SqliteCheckpointStore: journal did not issue a managed budget lease");
    record_managed_budget_obligation(db_, key, &obs);
    save_managed_budget_head(db_, key, head, &obs);
    transaction.commit();
    note_committed_full_tx_locked(changes_before);
    detail::ManagedBudgetJournalAccess::refresh(lease, head);
    return lease;
}

asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>>
SqliteCheckpointStore::acquire_managed_budget_lease_async(
    ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
    std::string expected_checkpoint_commitment) {
    check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (is_exact_sqlite_store(*this)) {
        co_return acquire_managed_budget_lease(
            scope, expected_checkpoint_id, expected_checkpoint_commitment);
    }
#endif
    co_return co_await CheckpointStore::acquire_managed_budget_lease_async(
        std::move(scope), std::move(expected_checkpoint_id), std::move(expected_checkpoint_commitment));
}

asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>>
SqliteCheckpointStore::acquire_managed_budget_lease_async(
    ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
    std::string expected_checkpoint_commitment, CheckpointWriteFence fence) {
    check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (is_exact_sqlite_store(*this)) {
        co_return acquire_managed_budget_lease(
            scope, expected_checkpoint_id, expected_checkpoint_commitment, fence);
    }
#endif
    co_return co_await CheckpointStore::acquire_managed_budget_lease_async(
        std::move(scope), std::move(expected_checkpoint_id), std::move(expected_checkpoint_commitment),
        std::move(fence));
}

ManagedBudgetEffectReceipt SqliteCheckpointStore::begin_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
    std::uint64_t exact_claim_amount, const std::string& prepared_request_digest) {
    return begin_managed_budget_effect(
        lease, effect_id, exact_claim_amount, prepared_request_digest, CheckpointWriteFence{});
}

ManagedBudgetEffectReceipt SqliteCheckpointStore::begin_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
    std::uint64_t exact_claim_amount, const std::string& prepared_request_digest,
    const CheckpointWriteFence& fence) {
    check_opened_in_this_process();
    const auto key = managed_budget_lease_key(lease);
    invoke_before_write_hook(key, fence);
    std::lock_guard lock(db_mutex_);
    ensure_sync_mode_locked(/*full=*/true);
    const int changes_before = sqlite3_total_changes(db_);
    const detail::SqliteTxObserver obs{this};
    WriteTransaction transaction(db_, &obs);
    check_and_upsert_fence_in_tx(db_, fence, &obs);
    if (write_guard_) write_guard_(db_, key);
    auto head = load_managed_budget_head(db_, key, &obs);
    auto effect = load_managed_budget_effect(db_, key, lease->bank_generation(), effect_id, &obs);
    auto receipt = detail::ManagedBudgetJournalAccess::begin(
        head, effect, lease, effect_id, exact_claim_amount, prepared_request_digest);
    save_managed_budget_effect(db_, key, lease->bank_generation(), effect_id, effect, &obs);
    save_managed_budget_head(db_, key, head, &obs);
    transaction.commit();
    note_committed_full_tx_locked(changes_before);
    detail::ManagedBudgetJournalAccess::refresh(lease, head);
    return receipt;
}

asio::awaitable<ManagedBudgetEffectReceipt> SqliteCheckpointStore::begin_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
    std::uint64_t exact_claim_amount, std::string prepared_request_digest) {
    check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (is_exact_sqlite_store(*this)) {
        co_return begin_managed_budget_effect(
            lease, effect_id, exact_claim_amount, prepared_request_digest);
    }
#endif
    co_return co_await CheckpointStore::begin_managed_budget_effect_async(
        std::move(lease), std::move(effect_id), exact_claim_amount, std::move(prepared_request_digest));
}

asio::awaitable<ManagedBudgetEffectReceipt> SqliteCheckpointStore::begin_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
    std::uint64_t exact_claim_amount, std::string prepared_request_digest,
    CheckpointWriteFence fence) {
    check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (is_exact_sqlite_store(*this)) {
        co_return begin_managed_budget_effect(
            lease, effect_id, exact_claim_amount, prepared_request_digest, fence);
    }
#endif
    co_return co_await CheckpointStore::begin_managed_budget_effect_async(
        std::move(lease), std::move(effect_id), exact_claim_amount, std::move(prepared_request_digest),
        std::move(fence));
}

void SqliteCheckpointStore::settle_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const ManagedBudgetEffectReceipt& effect,
    sp::runtime::Result genuine_outcome, const UsageAccumulator::AuthoritySnapshot& authority) {
    settle_managed_budget_effect(
        lease, effect, std::move(genuine_outcome), authority, CheckpointWriteFence{});
}

void SqliteCheckpointStore::settle_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const ManagedBudgetEffectReceipt& effect,
    sp::runtime::Result genuine_outcome, const UsageAccumulator::AuthoritySnapshot& authority,
    const CheckpointWriteFence& fence) {
    check_opened_in_this_process();
    const auto key = managed_budget_lease_key(lease);
    if (!effect.active())
        throw std::invalid_argument("SqliteCheckpointStore: missing managed budget effect receipt");
    invoke_before_write_hook(key, fence);
    std::lock_guard lock(db_mutex_);
    ensure_sync_mode_locked(/*full=*/true);
    const int changes_before = sqlite3_total_changes(db_);
    const detail::SqliteTxObserver obs{this};
    WriteTransaction transaction(db_, &obs);
    check_and_upsert_fence_in_tx(db_, fence, &obs);
    if (write_guard_) write_guard_(db_, key);
    auto head = load_managed_budget_head(db_, key, &obs);
    auto stored_effect = load_managed_budget_effect(db_, key, lease->bank_generation(), effect.effect_id(), &obs);
    detail::ManagedBudgetJournalAccess::settle(
        head, stored_effect, lease, effect, std::move(genuine_outcome), authority);
    save_managed_budget_effect(db_, key, lease->bank_generation(), effect.effect_id(), stored_effect, &obs);
    save_managed_budget_head(db_, key, head, &obs);
    transaction.commit();
    note_committed_full_tx_locked(changes_before);
    detail::ManagedBudgetJournalAccess::refresh(lease, head);
}

asio::awaitable<void> SqliteCheckpointStore::settle_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
    sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority) {
    check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (is_exact_sqlite_store(*this)) {
        settle_managed_budget_effect(lease, effect, std::move(genuine_outcome), authority);
        co_return;
    }
#endif
    co_await CheckpointStore::settle_managed_budget_effect_async(
        std::move(lease), std::move(effect), std::move(genuine_outcome), std::move(authority));
}

asio::awaitable<void> SqliteCheckpointStore::settle_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
    sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority,
    CheckpointWriteFence fence) {
    check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (is_exact_sqlite_store(*this)) {
        settle_managed_budget_effect(lease, effect, std::move(genuine_outcome), authority, fence);
        co_return;
    }
#endif
    co_await CheckpointStore::settle_managed_budget_effect_async(
        std::move(lease), std::move(effect), std::move(genuine_outcome), std::move(authority),
        std::move(fence));
}

json SqliteCheckpointStore::publish_managed_budget_checkpoint_locked(
    const std::string& key,
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const Checkpoint& checkpoint,
    DeltaSaveContext* delta_ctx) {
    const detail::SqliteTxObserver obs{this};
    {
        Stmt existing(db_, nullptr, Stmt::CachedSql::SelectManagedCheckpointExists, &obs);
        existing.bind_text(1, key);
        existing.bind_text(2, checkpoint.id);
        const int status = existing.step();
        if (status == SQLITE_ROW)
            throw std::runtime_error("SqliteCheckpointStore: managed checkpoint ID was already published");
        if (status != SQLITE_DONE) throw_sqlite_error(db_, "managed checkpoint identity lookup failed");
    }
    auto head = load_managed_budget_head(db_, key, &obs);
    detail::ManagedBudgetJournalAccess::publish(head, lease, checkpoint);
    save_locked(checkpoint, delta_ctx);
    {
        Stmt stored(db_, nullptr, Stmt::CachedSql::LoadCheckpointByThreadAndId, &obs);
        stored.bind_text(1, key);
        stored.bind_text(2, checkpoint.id);
        if (stored.step() != SQLITE_ROW) throw_sqlite_error(db_, "published checkpoint lookup failed");
        const auto persisted = finish_load(db_, stmt_to_loaded(stored), &obs);
        if (managed_budget_checkpoint_commitment(persisted) != managed_budget_checkpoint_commitment(checkpoint))
            throw std::runtime_error("SqliteCheckpointStore: published checkpoint cannot be reconstructed exactly");
    }
    save_managed_budget_head(db_, key, head, &obs);
    return head;
}

void SqliteCheckpointStore::publish_managed_budget_checkpoint(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint) {
    publish_managed_budget_checkpoint(lease, checkpoint, CheckpointWriteFence{});
}

void SqliteCheckpointStore::publish_managed_budget_checkpoint(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint,
    const CheckpointWriteFence& fence) {
    (void)publish_managed_budget_with_delta_impl(
        lease, checkpoint, fence, nullptr, /*track_lineage=*/false);
}

std::uint64_t SqliteCheckpointStore::publish_managed_budget_with_delta_impl(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const Checkpoint& checkpoint,
    const CheckpointWriteFence& fence,
    const detail::CheckpointSaveDelta* delta,
    bool track_lineage) {
    check_opened_in_this_process();
    const auto key = managed_budget_lease_key(lease);
    if (checkpoint.thread_id != key)
        throw std::invalid_argument("SqliteCheckpointStore: managed checkpoint storage scope mismatch");
    invoke_before_write_hook(key, fence);
    std::lock_guard lock(db_mutex_);
    ensure_sync_mode_locked(/*full=*/true);
    const int changes_before = sqlite3_total_changes(db_);
    const detail::SqliteTxObserver obs{this};
    WriteTransaction transaction(db_, &obs);
    check_and_upsert_fence_in_tx(db_, fence, &obs);
    if (write_guard_) write_guard_(db_, key);
    DeltaSaveContext delta_ctx;
    delta_ctx.delta           = delta;
    delta_ctx.produce_lineage = track_lineage;
    const auto head           = publish_managed_budget_checkpoint_locked(
        key, lease, checkpoint, track_lineage ? &delta_ctx : nullptr);
    transaction.commit();
    note_committed_full_tx_locked(changes_before);
    std::uint64_t token = 0;
    if (stmt_cache_) {
        if (track_lineage) {
            token = stmt_cache_->publish_lineage(checkpoint.id, std::move(delta_ctx.staged_lineage));
        } else {
            stmt_cache_->evict_lineage_id(checkpoint.id);
        }
    }
    detail::ManagedBudgetJournalAccess::refresh(lease, head);
    return token;
}

asio::awaitable<void> SqliteCheckpointStore::publish_managed_budget_checkpoint_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint) {
    check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (is_exact_sqlite_store(*this)) {
        publish_managed_budget_checkpoint(lease, checkpoint);
        co_return;
    }
#endif
    co_await CheckpointStore::publish_managed_budget_checkpoint_async(
        std::move(lease), std::move(checkpoint));
}

asio::awaitable<void> SqliteCheckpointStore::publish_managed_budget_checkpoint_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint,
    CheckpointWriteFence fence) {
    check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (is_exact_sqlite_store(*this)) {
        publish_managed_budget_checkpoint(lease, checkpoint, fence);
        co_return;
    }
#endif
    co_await CheckpointStore::publish_managed_budget_checkpoint_async(
        std::move(lease), std::move(checkpoint), std::move(fence));
}

void SqliteCheckpointStore::release_managed_budget_lease(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease) {
    release_managed_budget_lease(lease, CheckpointWriteFence{});
}

void SqliteCheckpointStore::release_managed_budget_lease(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const CheckpointWriteFence& fence) {
    check_opened_in_this_process();
    const auto key = managed_budget_lease_key(lease);
    invoke_before_write_hook(key, fence);
    std::lock_guard lock(db_mutex_);
    ensure_sync_mode_locked(/*full=*/true);
    const int changes_before = sqlite3_total_changes(db_);
    const detail::SqliteTxObserver obs{this};
    WriteTransaction transaction(db_, &obs);
    check_and_upsert_fence_in_tx(db_, fence, &obs);
    if (write_guard_) write_guard_(db_, key);
    auto head = load_managed_budget_head(db_, key, &obs);
    detail::ManagedBudgetJournalAccess::release(head, lease);
    save_managed_budget_head(db_, key, head, &obs);
    transaction.commit();
    note_committed_full_tx_locked(changes_before);
    detail::ManagedBudgetJournalAccess::refresh(lease, head);
}

asio::awaitable<void> SqliteCheckpointStore::release_managed_budget_lease_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease) {
    check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (is_exact_sqlite_store(*this)) {
        release_managed_budget_lease(lease);
        co_return;
    }
#endif
    co_await CheckpointStore::release_managed_budget_lease_async(std::move(lease));
}

asio::awaitable<void> SqliteCheckpointStore::release_managed_budget_lease_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease,
    CheckpointWriteFence fence) {
    check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (is_exact_sqlite_store(*this)) {
        release_managed_budget_lease(lease, fence);
        co_return;
    }
#endif
    co_await CheckpointStore::release_managed_budget_lease_async(
        std::move(lease), std::move(fence));
}

// ── Pending writes ────────────────────────────────────────────────────

void SqliteCheckpointStore::put_writes(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write) {
    put_writes(thread_id, parent_checkpoint_id, write, CheckpointWriteFence{});
}

void SqliteCheckpointStore::put_writes(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write,
    const CheckpointWriteFence& fence) {
    check_opened_in_this_process();
    if (write.native_result) throw std::invalid_argument("Native pending writes require explicit archive serialization");
    invoke_before_write_hook(thread_id, fence);
    std::lock_guard lock(db_mutex_);
    // Acquire the writer before reading seq. A deferred read transaction cannot
    // upgrade its WAL snapshot after a different connection commits, even with
    // busy_timeout; shared Program/chat databases exercise this path frequently.
    ensure_sync_mode_locked(/*full=*/true);
    const int changes_before = sqlite3_total_changes(db_);
    const detail::SqliteTxObserver obs{this};
    WriteTransaction transaction(db_, &obs);
    check_and_upsert_fence_in_tx(db_, fence, &obs);
    if (write_guard_) write_guard_(db_, thread_id);
    insert_pending_write_locked(thread_id, parent_checkpoint_id, write, to_text(write.writes),
                                to_text(write.command), to_text(write.sends), obs);
    transaction.commit();
    note_committed_full_tx_locked(changes_before);
}

void SqliteCheckpointStore::insert_pending_write_locked(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write,
    const std::string& writes_text,
    const std::string& command_text,
    const std::string& sends_text,
    const detail::SqliteTxObserver& obs) {
    // Allocate next seq inside the transaction so concurrent puts
    // (well, serialised by db_mutex_, but matching PG semantics
    // anyway) get distinct seqs.
    int next_seq = 0;
    {
        Stmt q(db_, nullptr, Stmt::CachedSql::NextPendingWriteSeq, &obs);
        q.bind_text(1, thread_id);
        q.bind_text(2, parent_checkpoint_id);
        if (q.step() != SQLITE_ROW) {
            throw_sqlite_error(db_, "next_seq query failed");
        }
        next_seq = q.column_int(0);
    }

    Stmt ins(db_, nullptr, Stmt::CachedSql::InsertPendingWrite, &obs);
    ins.bind_text (1,  thread_id);
    ins.bind_text (2,  parent_checkpoint_id);
    ins.bind_int  (3,  next_seq);
    ins.bind_text (4,  write.task_id);
    ins.bind_text (5,  write.task_path);
    ins.bind_text (6,  write.node_name);
    ins.bind_text (7,  writes_text);
    ins.bind_text (8,  command_text);
    ins.bind_text (9,  sends_text);
    ins.bind_int64(10, write.step);
    ins.bind_int64(11, write.timestamp);
    if (ins.step() != SQLITE_DONE) {
        throw_sqlite_error(db_, "put_writes insert failed");
    }
}

asio::awaitable<void> SqliteCheckpointStore::put_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write) {
    struct Impl {
        static asio::awaitable<void> run(SqliteCheckpointStore* self,
                                         std::string thread_id,
                                         std::string parent_checkpoint_id,
                                         PendingWrite write) {
            if (!self->queues_writes()) {
                self->check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
                if (is_exact_sqlite_store(*self)) {
                    self->put_writes(thread_id, parent_checkpoint_id, write);
                    co_return;
                }
#endif
                co_await self->CheckpointStore::put_writes_async(
                    thread_id, parent_checkpoint_id, write);
                co_return;
            }
            co_await self->put_writes_async(
                thread_id, parent_checkpoint_id, write, CheckpointWriteFence{});
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id, write);
}

asio::awaitable<void> SqliteCheckpointStore::put_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write,
    CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(SqliteCheckpointStore* self,
                                         std::string thread_id,
                                         std::string parent_checkpoint_id,
                                         PendingWrite write,
                                         CheckpointWriteFence fence) {
            self->check_opened_in_this_process();
            if (!self->queues_writes()) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
                if (is_exact_sqlite_store(*self)) {
                    self->put_writes(thread_id, parent_checkpoint_id, write, fence);
                    co_return;
                }
#endif
                co_await self->CheckpointStore::put_writes_async(
                    thread_id, parent_checkpoint_id, write, std::move(fence));
                co_return;
            }
            // The checks that put_writes makes before its transaction, made before the write is queued: a malformed
            // write is refused to its own caller and never reaches a batch.
            if (write.native_result) {
                throw std::invalid_argument("Native pending writes require explicit archive serialization");
            }
            const auto resolved = resolve_store_write_fence(self->supports_write_fence(), fence);
            self->invoke_before_write_hook(thread_id, resolved);
            require_fence_in_sqlite_range(resolved);
            auto queued                  = std::make_shared<QueuedWrite>();
            queued->kind                 = QueuedWrite::Kind::PendingWrite;
            queued->thread_id            = std::move(thread_id);
            queued->fence                = resolved;
            queued->parent_checkpoint_id = std::move(parent_checkpoint_id);
            queued->writes_text          = to_text(write.writes);
            queued->command_text         = to_text(write.command);
            queued->sends_text           = to_text(write.sends);
            queued->write                = std::move(write);
            queued->bytes =
                queued->writes_text.size() + queued->command_text.size() + queued->sends_text.size();
            co_await self->await_queued_write(std::move(queued));
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id, write, std::move(fence));
}

std::vector<PendingWrite> SqliteCheckpointStore::get_writes(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id) {
    check_opened_in_this_process();
    std::lock_guard lock(db_mutex_);
    Stmt q(db_, stmt_cache_.get(), Stmt::CachedSql::GetPendingWrites);
    q.bind_text(1, thread_id);
    q.bind_text(2, parent_checkpoint_id);

    std::vector<PendingWrite> out;
    while (q.step() == SQLITE_ROW) {
        PendingWrite pw;
        pw.task_id   = q.column_text(0);
        pw.task_path = q.column_text(1);
        pw.node_name = q.column_text(2);
        pw.writes    = parse_text(q.column_text(3));
        pw.command   = parse_text(q.column_text(4));
        pw.sends     = parse_text(q.column_text(5));
        pw.step      = q.column_int64(6);
        pw.timestamp = q.column_int64(7);
        out.push_back(std::move(pw));
    }
    return out;
}

void SqliteCheckpointStore::clear_writes_locked(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id) {
    const detail::SqliteTxObserver obs{this};
    Stmt q(db_, nullptr, Stmt::CachedSql::ClearPendingWrites, &obs);
    q.bind_text(1, thread_id);
    q.bind_text(2, parent_checkpoint_id);
    if (q.step() != SQLITE_DONE) {
        throw_sqlite_error(db_, "clear_writes delete failed");
    }
}

void SqliteCheckpointStore::clear_writes(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id) {
    clear_writes(thread_id, parent_checkpoint_id, CheckpointWriteFence{});
}

void SqliteCheckpointStore::clear_writes(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const CheckpointWriteFence& fence) {
    check_opened_in_this_process();
    invoke_before_write_hook(thread_id, fence);
    std::lock_guard lock(db_mutex_);
    ensure_sync_mode_locked(/*full=*/true);
    const int changes_before = sqlite3_total_changes(db_);
    const detail::SqliteTxObserver obs{this};
    WriteTransaction transaction(db_, &obs);
    check_and_upsert_fence_in_tx(db_, fence, &obs);
    if (write_guard_) write_guard_(db_, thread_id);
    clear_writes_locked(thread_id, parent_checkpoint_id);
    transaction.commit();
    note_committed_full_tx_locked(changes_before);
}

bool SqliteCheckpointStore::commits_step_atomically() const noexcept {
    return is_exact_sqlite_store(*this);
}

void SqliteCheckpointStore::commit_step_interior(
    const Checkpoint& checkpoint,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::string& clear_writes_parent_id) {
    if (!is_exact_sqlite_store(*this)) {
        CheckpointStore::commit_step_interior(
            checkpoint, managed_budget_lease, clear_writes_parent_id);
        return;
    }
    commit_step_interior(
        checkpoint, managed_budget_lease, clear_writes_parent_id, CheckpointWriteFence{});
}

void SqliteCheckpointStore::commit_step_interior(
    const Checkpoint& checkpoint,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::string& clear_writes_parent_id,
    const CheckpointWriteFence& fence) {
    if (!is_exact_sqlite_store(*this)) {
        CheckpointStore::commit_step_interior(
            checkpoint, managed_budget_lease, clear_writes_parent_id, fence);
        return;
    }
    (void)commit_step_with_delta_impl(
        checkpoint, managed_budget_lease, clear_writes_parent_id, &fence, nullptr,
        /*track_lineage=*/false, /*barrier=*/false);
}

void SqliteCheckpointStore::commit_step(
    const Checkpoint& checkpoint,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::string& clear_writes_parent_id) {
    if (!is_exact_sqlite_store(*this)) {
        CheckpointStore::commit_step(
            checkpoint, managed_budget_lease, clear_writes_parent_id);
        return;
    }
    commit_step(checkpoint, managed_budget_lease, clear_writes_parent_id, CheckpointWriteFence{});
}

namespace {
std::size_t estimate_queued_step_bytes(
    const Checkpoint& checkpoint,
    const detail::CheckpointSaveDelta* delta,
    const std::string& clear_writes_parent_id) {
    if (delta == nullptr || delta->inherited_channels.empty()) {
        return to_text(checkpoint.channel_values).size() + to_text(checkpoint.metadata).size();
    }
    std::size_t bytes =
        checkpoint.id.size() + checkpoint.thread_id.size() + clear_writes_parent_id.size() +
        to_text(checkpoint.metadata).size();
    if (checkpoint.channel_values.is_object() && checkpoint.channel_values.contains("channels")) {
        const auto& chs = checkpoint.channel_values.at("channels");
        if (chs.is_object()) {
            for (const auto& [name, ch] : chs.items()) {
                if (delta->inherited_channels.contains(name)) {
                    bytes += name.size() + 16;
                } else {
                    bytes += name.size() +
                             (ch.is_object() && ch.contains("value") ? to_text(ch.at("value")).size()
                                                                     : to_text(ch).size());
                }
            }
        }
    }
    return std::max<std::size_t>(bytes, 1);
}
}  // namespace

void SqliteCheckpointStore::commit_step(
    const Checkpoint& checkpoint,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::string& clear_writes_parent_id,
    const CheckpointWriteFence& fence) {
    if (!is_exact_sqlite_store(*this)) {
        CheckpointStore::commit_step(
            checkpoint, managed_budget_lease, clear_writes_parent_id, fence);
        return;
    }
    (void)commit_step_with_delta_impl(
        checkpoint, managed_budget_lease, clear_writes_parent_id, &fence, nullptr,
        /*track_lineage=*/false);
}

std::uint64_t SqliteCheckpointStore::commit_step_with_delta_impl(
    const Checkpoint& checkpoint,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::string& clear_writes_parent_id,
    const CheckpointWriteFence* fence,
    const detail::CheckpointSaveDelta* delta,
    bool track_lineage,
    bool barrier) {
    if (!is_exact_sqlite_store(*this)) {
        if (barrier) {
            if (fence != nullptr) {
                CheckpointStore::commit_step(
                    checkpoint, managed_budget_lease, clear_writes_parent_id, *fence);
            } else {
                CheckpointStore::commit_step(
                    checkpoint, managed_budget_lease, clear_writes_parent_id);
            }
        } else {
            if (fence != nullptr) {
                CheckpointStore::commit_step_interior(
                    checkpoint, managed_budget_lease, clear_writes_parent_id, *fence);
            } else {
                CheckpointStore::commit_step_interior(
                    checkpoint, managed_budget_lease, clear_writes_parent_id);
            }
        }
        return 0;
    }
    check_opened_in_this_process();
    std::string lease_key;
    if (managed_budget_lease) {
        lease_key = managed_budget_lease_key(managed_budget_lease);
        if (checkpoint.thread_id != lease_key) {
            throw std::invalid_argument(
                "SqliteCheckpointStore: managed checkpoint storage scope mismatch");
        }
    }
    const CheckpointWriteFence effective = fence ? *fence : CheckpointWriteFence{};
    invoke_before_write_hook(checkpoint.thread_id, effective);
    std::lock_guard lock(db_mutex_);
    const bool defer = !barrier && defers_interior_commits();
    ensure_sync_mode_locked(!defer);
    const int changes_before = sqlite3_total_changes(db_);
    const detail::SqliteTxObserver obs{this};
    WriteTransaction transaction(db_, &obs);
    check_and_upsert_fence_in_tx(db_, effective, &obs);
    if (write_guard_) write_guard_(db_, checkpoint.thread_id);
    DeltaSaveContext delta_ctx;
    delta_ctx.delta           = delta;
    delta_ctx.produce_lineage = track_lineage;
    const json managed_head   = commit_step_locked(
        checkpoint, managed_budget_lease, lease_key, clear_writes_parent_id,
        track_lineage ? &delta_ctx : nullptr);
    transaction.commit();
    if (defer) {
        has_unsynced_commits_.store(true, std::memory_order_release);
    } else {
        note_committed_full_tx_locked(changes_before);
    }
    std::uint64_t token = 0;
    if (stmt_cache_) {
        if (track_lineage) {
            token = stmt_cache_->publish_lineage(checkpoint.id, std::move(delta_ctx.staged_lineage));
        } else {
            stmt_cache_->evict_lineage_id(checkpoint.id);
        }
    }
    if (managed_budget_lease) {
        detail::ManagedBudgetJournalAccess::refresh(managed_budget_lease, managed_head);
    }
    return token;
}

json SqliteCheckpointStore::commit_step_locked(
    const Checkpoint& checkpoint,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::string& lease_key,
    const std::string& clear_writes_parent_id,
    DeltaSaveContext* delta_ctx) {
    json managed_head;
    if (managed_budget_lease) {
        managed_head = publish_managed_budget_checkpoint_locked(
            lease_key, managed_budget_lease, checkpoint, delta_ctx);
    } else {
        save_locked(checkpoint, delta_ctx);
    }
    if (!clear_writes_parent_id.empty()) {
        clear_writes_locked(checkpoint.thread_id, clear_writes_parent_id);
    }
    // Everything after the COMMIT must be unable to throw, so that an exception
    // out of commit_step always means nothing was committed: the lease refresh
    // is checked before the commit and cannot fail after it.
    if (managed_budget_lease) {
        detail::ManagedBudgetJournalAccess::validate_refresh(managed_budget_lease, managed_head);
    }
    return managed_head;
}

asio::awaitable<void> SqliteCheckpointStore::commit_step_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id) {
    if (!is_exact_sqlite_store(*this)) {
        co_await CheckpointStore::commit_step_async(
            std::move(checkpoint), std::move(managed_budget_lease),
            std::move(clear_writes_parent_id));
        co_return;
    }
    co_await commit_step_async(
        std::move(checkpoint), std::move(managed_budget_lease),
        std::move(clear_writes_parent_id), CheckpointWriteFence{});
}

asio::awaitable<void> SqliteCheckpointStore::commit_step_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id,
    CheckpointWriteFence fence) {
    if (!is_exact_sqlite_store(*this)) {
        co_await CheckpointStore::commit_step_async(
            std::move(checkpoint), std::move(managed_budget_lease),
            std::move(clear_writes_parent_id), std::move(fence));
        co_return;
    }
    co_await run_commit_step_async_impl(
        std::move(checkpoint), std::move(managed_budget_lease),
        std::move(clear_writes_parent_id), std::move(fence), nullptr,
        /*track_lineage=*/false, /*barrier=*/true);
}

asio::awaitable<void> SqliteCheckpointStore::commit_step_interior_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id) {
    if (!is_exact_sqlite_store(*this)) {
        co_await CheckpointStore::commit_step_interior_async(
            std::move(checkpoint), std::move(managed_budget_lease),
            std::move(clear_writes_parent_id));
        co_return;
    }
    co_await commit_step_interior_async(
        std::move(checkpoint), std::move(managed_budget_lease),
        std::move(clear_writes_parent_id), CheckpointWriteFence{});
}

asio::awaitable<void> SqliteCheckpointStore::commit_step_interior_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id,
    CheckpointWriteFence fence) {
    if (!is_exact_sqlite_store(*this)) {
        co_await CheckpointStore::commit_step_interior_async(
            std::move(checkpoint), std::move(managed_budget_lease),
            std::move(clear_writes_parent_id), std::move(fence));
        co_return;
    }
    co_await run_commit_step_async_impl(
        std::move(checkpoint), std::move(managed_budget_lease),
        std::move(clear_writes_parent_id), std::move(fence), nullptr,
        /*track_lineage=*/false, /*barrier=*/false);
}

asio::awaitable<std::uint64_t> SqliteCheckpointStore::run_commit_step_async_impl(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id,
    CheckpointWriteFence fence,
    std::shared_ptr<const detail::CheckpointSaveDelta> delta,
    bool track_lineage,
    bool barrier) {
    check_opened_in_this_process();
    if (queues_writes()) {
        auto queued = std::make_shared<QueuedWrite>();
        if (managed_budget_lease) {
            queued->lease_key = managed_budget_lease_key(managed_budget_lease);
            if (checkpoint.thread_id != queued->lease_key) {
                throw std::invalid_argument(
                    "SqliteCheckpointStore: managed checkpoint storage scope mismatch");
            }
        }
        invoke_before_write_hook(checkpoint.thread_id, fence);
        require_fence_in_sqlite_range(fence);
        auto token_out                 = track_lineage ? std::make_shared<std::uint64_t>(0) : nullptr;
        queued->kind                   = QueuedWrite::Kind::StepCommit;
        queued->thread_id              = checkpoint.thread_id;
        queued->fence                  = std::move(fence);
        queued->bytes                  = track_lineage
            ? estimate_queued_step_bytes(checkpoint, delta.get(), clear_writes_parent_id)
            : (to_text(checkpoint.channel_values).size() + to_text(checkpoint.metadata).size());
        queued->checkpoint             = std::move(checkpoint);
        queued->lease                  = std::move(managed_budget_lease);
        queued->clear_writes_parent_id = std::move(clear_writes_parent_id);
        queued->delta                  = track_lineage ? std::move(delta) : nullptr;
        queued->track_lineage          = track_lineage;
        queued->barrier                = barrier;
        queued->result_token           = token_out;
        co_await await_queued_write(std::move(queued));
        co_return token_out ? *token_out : 0;
    }
    fence.validate();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (is_exact_sqlite_store(*this)) {
        co_return commit_step_with_delta_impl(
            checkpoint, managed_budget_lease, clear_writes_parent_id, &fence,
            track_lineage ? delta.get() : nullptr, track_lineage, barrier);
    }
#endif
    auto token_out = std::make_shared<std::uint64_t>(0);
    co_await detail::run_on_blocking_pool(
        [this,
         checkpoint = std::move(checkpoint),
         managed_budget_lease = std::move(managed_budget_lease),
         clear_writes_parent_id = std::move(clear_writes_parent_id),
         fence = std::move(fence),
         delta = std::move(delta),
         track_lineage,
         barrier,
         token_out] {
            *token_out = commit_step_with_delta_impl(
                checkpoint, managed_budget_lease, clear_writes_parent_id, &fence,
                track_lineage ? delta.get() : nullptr, track_lineage, barrier);
        });
    co_return *token_out;
}

asio::awaitable<std::uint64_t> SqliteCheckpointStore::commit_step_with_delta_async_impl(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id,
    CheckpointWriteFence fence,
    std::shared_ptr<const detail::CheckpointSaveDelta> delta,
    bool barrier) {
    if (!is_exact_sqlite_store(*this)) {
        if (barrier) {
            co_await CheckpointStore::commit_step_async(
                std::move(checkpoint), std::move(managed_budget_lease),
                std::move(clear_writes_parent_id), std::move(fence));
        } else {
            co_await CheckpointStore::commit_step_interior_async(
                std::move(checkpoint), std::move(managed_budget_lease),
                std::move(clear_writes_parent_id), std::move(fence));
        }
        co_return 0;
    }
    co_return co_await run_commit_step_async_impl(
        std::move(checkpoint), std::move(managed_budget_lease),
        std::move(clear_writes_parent_id), std::move(fence), std::move(delta),
        /*track_lineage=*/true, barrier);
}

// ── Commit queue ──────────────────────────────────────────────────────
//
// Shape (the store's lock is db_mutex_, the queue's lock is CommitQueue::mutex; no thread holds both):
//   - A caller queues its write under the queue's lock. The one that finds nothing in flight sets "in flight" and,
//     in the same critical section, starts the drain's thread if there is none (the first write) and wakes it. It
//     never waits for a thread, and after that unlock it touches nothing of the store.
//   - The drain takes the writes queued so far, in arrival order, up to the caps, and runs them in one transaction
//     under db_mutex_, each inside its own SAVEPOINT; after the COMMIT, still under db_mutex_, it refreshes the
//     leases of the stored step commits. It releases db_mutex_, then answers every caller of the batch by a post,
//     in batch order. It repeats until it finds the queue empty, and then clears "in flight" under the queue's
//     lock, so that a write queued after that starts the drain again.

namespace {

// The way a queued write's own refusal (its WriteGuard threw) leaves the member body: the batch goes on.
struct QueuedWriteRefused {
    std::exception_ptr error;
};

// Resumes a caller that is not on a HostLoop. As for a write handed to the pool: the poster drops its executor
// before the caller may run, because the resumed coroutine may end run_sync and destroy the context.
void post_queued_answer(asio::any_io_executor& executor, std::shared_ptr<async::detail::Resume> resume) {
    struct PostBarrier {
        std::condition_variable cv;
        std::mutex              mutex;
        bool                    post_returned = false;
    };
    auto barrier = std::make_shared<PostBarrier>();
    asio::post(executor, [resume = std::move(resume), barrier]() mutable {
        std::unique_lock lock(barrier->mutex);
        barrier->cv.wait(lock, [&] { return barrier->post_returned; });
        lock.unlock();
        (*resume)();
    });
    executor = {};
    {
        std::lock_guard lock(barrier->mutex);
        barrier->post_returned = true;
    }
    barrier->cv.notify_one();
}

}  // namespace

bool SqliteCheckpointStore::queues_writes() const noexcept {
    // A build without threads has no drain: its writes keep the base class's calls, which refuse there.
    return commit_queue_options_.enabled && NEOGRAPH_BUILD_THREADS && is_exact_sqlite_store(*this);
}

asio::awaitable<void> SqliteCheckpointStore::await_queued_write(std::shared_ptr<QueuedWrite> write) {
    // This frame holds the write until it ends, and the answer parks the queue's reference in the write for this
    // frame's end to take: what the write carries (its checkpoint and native objects, its lease, its error) is
    // released here, on the caller's side, never on the drain's thread or under the queue's lock.
    //
    // When this frame ends (resumed with its answer, or destroyed by a HostLoop that was destroyed), before it lets go
    // of the write. A write not yet answered is marked, so that the queue keeps it, and what it carries, off the
    // drain's thread. From an answered write this frame takes the parked reference under the write's lock and lets
    // go of it here, after the unlock.
    struct FrameEnd {
        explicit FrameEnd(QueuedWrite& write_of_frame) noexcept : ended(write_of_frame) {}
        QueuedWrite& ended;
        ~FrameEnd() {
            std::shared_ptr<QueuedWrite> parked;  // let go of after the unlock
            const std::lock_guard        lock(ended.release_lock);
            if (!ended.answered) {
                ended.frame_gone = true;
                return;
            }
            parked = std::move(ended.parked);
        }
        FrameEnd(const FrameEnd&)            = delete;
        FrameEnd& operator=(const FrameEnd&) = delete;
    };
    const FrameEnd frame_end{*write};
    // Made by the first queued write; an allocation that fails here is this caller's error, before anything is queued.
    // (A child's copy never comes here: its write was refused before it reached the queue.)
    static_cast<void>(commit_queue_state());
    auto caller_executor = co_await asio::this_coro::executor;
    // As run_blocking_checkpoint does: a native caller's context keeps running until its answer is posted; a
    // HostLoop destroys this frame itself if it is closed first.
    std::optional<asio::executor_work_guard<asio::any_io_executor>> caller_work;
    if (!async::is_host_pumped(caller_executor)) caller_work.emplace(caller_executor);
    auto outcome   = std::make_shared<std::exception_ptr>();
    write->outcome = outcome;
    auto completion_token = asio::bind_executor(caller_executor, asio::use_awaitable);
    co_await asio::async_initiate<decltype(completion_token), void()>(
        [this, &write, caller_executor](auto handler) mutable {
            if (async::is_host_pumped(caller_executor)) {
                write->handoff = async::detail::LoopHandoff::open(
                    caller_executor, async::detail::Resume(std::move(handler)));
            } else {
                write->executor = caller_executor;
                write->resume   = std::make_shared<async::detail::Resume>(std::move(handler));
            }
            enqueue_write(write);
        },
        completion_token);
    if (*outcome) std::rethrow_exception(*outcome);
}

namespace {
// A hook the drain calls where a throw would have no write to answer it with: a throw ends the process, as the
// hooks' documentation says.
void call_hook_that_must_not_throw(const std::function<void()>& hook) noexcept {
    if (hook) hook();
}
}  // namespace

void SqliteCheckpointStore::enqueue_write(std::shared_ptr<QueuedWrite> write) noexcept {
    // The caller's continuation is inside the write (await_queued_write put it there), so nothing may leave this
    // function: whatever fails here is answered through the write. A failure before the write is in the queue (a copy
    // of the hooks, the queue's insertion when memory runs out) answers this write with that error: its caller is
    // resumed with it, the write is not queued, and the queue's state and the other writes are as they were (an
    // insertion at the end of a deque that throws has no effect). A drain that fails to start answers what is queued
    // (below). The queue's lock is taken by a call that fails only for a mutex used against its contract; and the
    // hooks run after the unlock must not throw: either ends the process.
    auto&      queue = *commit_queue_;
    const auto kind  = write->kind;
    std::function<void(test_access::SqliteQueuedWriteKind)> enqueued;
    std::function<void()>                                   visible;
    // The writes whose caller's coroutine ended before their answer: taken under the lock, released by this thread
    // after it.
    std::shared_ptr<QueuedWrite> orphans;
    {
        // One critical section queues the write, decides who leads, makes sure the drain's thread exists and wakes
        // it. Once this lock is released the drain may take the write and answer it, and its caller, resumed on
        // another thread, may destroy the store: this thread touches nothing of the store after the unlock.
        std::lock_guard lock(queue.mutex);
        orphans = queue.take_orphans();
        try {
            enqueued = queue.hooks.enqueued;
            visible  = queue.hooks.visible;
            if (queue.closing) {
                // The destructor has begun and holds the drain's thread to wait for it: this write is answered with
                // the closed error and starts nothing.
                *write->outcome = queue.closed;
                answer_queued_write(std::move(write), queue.hooks.post, queue.hooks.answer_marked);
            } else {
                queue.queue.push_back(std::move(write));
                // From here nothing reaches the handler below: the start catches its own failures.
                if (!queue.in_flight) {
                    queue.in_flight = true;
                    try {
                        if (queue.hooks.start) queue.hooks.start();
                        if (!queue.drain.joinable()) queue.drain = std::thread([this] { drain_commit_queue(); });
                        // The wake-up and its seam belong together.
                        queue.wake.notify_one();
                        if (queue.hooks.woken) queue.hooks.woken();
                    } catch (...) {
                        // Nothing will take what is queued (while the queue is open, "in flight" is cleared only with
                        // the queue empty, so that is this write alone). "In flight" is released first, so that the
                        // next write starts the drain again; then each write is taken out and gets the error, which
                        // allocates nothing. They are answered while the lock is held, so that a caller cannot destroy
                        // the store before this thread is done.
                        queue.in_flight  = false;
                        const auto error = std::current_exception();
                        while (!queue.queue.empty()) {
                            auto failed = std::move(queue.queue.front());
                            queue.queue.pop_front();
                            *failed->outcome = error;
                            answer_queued_write(std::move(failed), queue.hooks.post, queue.hooks.answer_marked);
                        }
                    }
                }
            }
        } catch (...) {
            // The write was neither queued nor answered: the closing branch cannot throw once it moved the write,
            // and nothing after the insertion reaches here.
            *write->outcome = std::current_exception();
            answer_queued_write(std::move(write), queue.hooks.post, queue.hooks.answer_marked);
        }
    }
    if (visible) visible();
    CommitQueue::release_orphans(std::move(orphans));
    if (enqueued) enqueued(kind);
}

void SqliteCheckpointStore::drain_commit_queue() {
    auto&            queue = *commit_queue_;
    std::unique_lock lock(queue.mutex);
    for (;;) {
        if (!queue.in_flight && !queue.closing) call_hook_that_must_not_throw(queue.hooks.waiting);
        queue.wake.wait(lock, [&] { return queue.in_flight || queue.closing; });
        if (queue.closing) break;
        lock.unlock();
        drain_queued_batches();
        lock.lock();
    }
    // Closed: the batch in flight has ended; what is still queued never started. Every such write gets the one
    // closed error. Taken by a swap with the deque made with the queue, so that the close allocates nothing for the
    // writes it answers but their posts.
    queue.taken.swap(queue.queue);
    queue.in_flight = false;
    const auto post   = queue.hooks.post;
    const auto marked = queue.hooks.answer_marked;
    lock.unlock();
    for (auto& queued : queue.taken) {
        *queued->outcome = queue.closed;
        answer_queued_write(std::move(queued), post, marked);
    }
    queue.taken.clear();
}

void SqliteCheckpointStore::drain_queued_batches() {
    auto&                                     queue = *commit_queue_;
    const auto&                               caps  = queue.options;
    std::function<void()>                     idle;
    std::vector<std::shared_ptr<QueuedWrite>> batch;
    std::vector<test_access::SqliteQueuedWriteKind> queued_kinds;  // for the before_batch hook only
    std::exception_ptr                        drain_error;
    try {
        for (;;) {
            {
                std::lock_guard lock(queue.mutex);
                // A closed queue is left to drain_commit_queue, which answers what is still in it.
                if (queue.queue.empty() || queue.closing) {
                    queue.in_flight = false;
                    idle            = queue.hooks.idle;
                    break;
                }
                queue.drain_hooks = queue.hooks;
                if (queue.drain_hooks.before_batch) {
                    queued_kinds.clear();
                    for (const auto& queued : queue.queue) queued_kinds.push_back(queued->kind);
                }
            }
            if (queue.drain_hooks.before_batch) queue.drain_hooks.before_batch(queued_kinds);
            {
                // Only the drain takes from the queue, so it still holds at least the write it saw.
                std::lock_guard lock(queue.mutex);
                if (queue.closing) {
                    queue.in_flight = false;
                    break;
                }
                std::size_t bytes = 0;
                while (!queue.queue.empty() && batch.size() < caps.max_batch_members) {
                    const auto next = queue.queue.front()->bytes;
                    if (!batch.empty() && (bytes > caps.max_batch_bytes || next > caps.max_batch_bytes - bytes)) break;
                    bytes += next;
                    batch.push_back(std::move(queue.queue.front()));
                    queue.queue.pop_front();
                }
            }
            run_queued_batch(batch);
            // An answered write leaves the batch at once (the answer takes it), so a throw below answers each write
            // once.
            for (auto& write : batch)
                answer_queued_write(std::move(write), queue.drain_hooks.post, queue.drain_hooks.answer_marked);
            batch.clear();
        }
    } catch (...) {
        drain_error = std::current_exception();
    }
    if (drain_error) {
        // A throw of the drain itself (not of a batch, which answers its own errors): every write it holds or that
        // is queued gets the error, and "in flight" is released so that the next write starts it again. Answered
        // after the handler ended and once the drain dropped its own reference to the error, so that the error is
        // released on a caller's side too. Nothing here allocates: the queued writes are taken by a swap with the
        // deque made with the queue, and the hooks are the drain's own copy.
        {
            std::lock_guard lock(queue.mutex);
            queue.taken.swap(queue.queue);
            queue.in_flight = false;
        }
        for (auto& write : batch) {
            if (write) write->fail_with(drain_error);
        }
        for (auto& write : queue.taken) write->fail_with(drain_error);
        drain_error = nullptr;
        for (auto& write : batch) {
            if (write) answer_queued_write(std::move(write), queue.drain_hooks.post, queue.drain_hooks.answer_marked);
        }
        for (auto& write : queue.taken)
            answer_queued_write(std::move(write), queue.drain_hooks.post, queue.drain_hooks.answer_marked);
        // Only the moved-from places are left, and the next swap must hand the queue an empty deque.
        queue.taken.clear();
        call_hook_that_must_not_throw(queue.drain_hooks.idle);
        return;
    }
    call_hook_that_must_not_throw(idle);
}

void SqliteCheckpointStore::run_queued_batch(std::vector<std::shared_ptr<QueuedWrite>>& batch) {
    const auto& hooks = commit_queue_->drain_hooks;
    {
        std::lock_guard                lock(db_mutex_);
        const detail::SqliteTxObserver obs{this};
        std::unordered_map<std::string, detail::SqliteCheckpointStatementCache::LineageEntry>
                                                                                     batch_staged;
        std::unordered_set<std::string>                                              batch_evicted_ids;
        std::vector<std::optional<detail::SqliteCheckpointStatementCache::LineageEntry>>
                                                                                     staged_per_write(batch.size());
        bool                                                                         batch_has_data_version = false;
        sqlite3_int64                                                                batch_data_version = 0;
        bool can_defer = defers_interior_commits();
        for (const auto& queued : batch) {
            if (queued->kind != QueuedWrite::Kind::StepCommit || queued->barrier) {
                can_defer = false;
                break;
            }
        }
        const int changes_before = sqlite3_total_changes(db_);
        bool any_succeeded = false;
        try {
            ensure_sync_mode_locked(!can_defer);
            WriteTransaction transaction(db_, &obs);
            for (std::size_t idx = 0; idx < batch.size(); ++idx) {
                auto& write = batch[idx];
                // The savepoint comes before the fence check, so that a rollback to it takes back the fence the
                // write raised.
                if (stmt_cache_) {
                    stmt_cache_->exec_cached(StatementCache::Sql::SavepointQueuedWrite,
                                             "queued write savepoint failed");
                } else {
                    exec_ddl("SAVEPOINT neograph_queued_write;");
                }
                bool refused = false;
                try {
                    check_and_upsert_fence_in_tx(db_, write->fence, &obs);
                    if (write_guard_) {
                        try {
                            write_guard_(db_, write->thread_id);
                        } catch (const std::bad_alloc&) {
                            throw;  // memory exhausted says nothing about this write: the batch's
                        } catch (...) {
                            throw QueuedWriteRefused{std::current_exception()};
                        }
                    }
                    if (write->kind == QueuedWrite::Kind::PendingWrite) {
                        insert_pending_write_locked(write->thread_id, write->parent_checkpoint_id, write->write,
                                                    write->writes_text, write->command_text, write->sends_text,
                                                    obs);
                    } else {
                        DeltaSaveContext delta_ctx;
                        if (write->track_lineage) {
                            delta_ctx.delta             = write->delta.get();
                            delta_ctx.produce_lineage   = true;
                            delta_ctx.has_data_version  = batch_has_data_version;
                            delta_ctx.data_version      = batch_data_version;
                            delta_ctx.batch_staged      = &batch_staged;
                            delta_ctx.batch_evicted_ids = &batch_evicted_ids;
                        }
                        write->managed_head = commit_step_locked(
                            write->checkpoint, write->lease, write->lease_key, write->clear_writes_parent_id,
                            write->track_lineage ? &delta_ctx : nullptr);
                        if (write->track_lineage) {
                            if (delta_ctx.has_data_version) {
                                batch_has_data_version = true;
                                batch_data_version     = delta_ctx.data_version;
                            }
                            batch_evicted_ids.erase(write->checkpoint.id);
                            staged_per_write[idx] = std::move(delta_ctx.staged_lineage);
                            batch_staged.insert_or_assign(write->checkpoint.id, *staged_per_write[idx]);
                        } else {
                            batch_staged.erase(write->checkpoint.id);
                            batch_evicted_ids.insert(write->checkpoint.id);
                        }
                    }
                } catch (const SqliteStoreFault&) {
                    throw;  // the batch's
                } catch (const std::bad_alloc&) {
                    throw;  // the batch's
                } catch (const QueuedWriteRefused& refusal) {
                    *write->outcome = refusal.error;
                    refused         = true;
                } catch (...) {
                    // The write's own refusal: its fence, its checkpoint, its managed-budget journal or lease.
                    *write->outcome = std::current_exception();
                    refused         = true;
                }
                if (refused) {
                    if (stmt_cache_) {
                        stmt_cache_->exec_cached(StatementCache::Sql::RollbackToQueuedWrite,
                                                 "queued write rollback to savepoint failed");
                    } else {
                        exec_ddl("ROLLBACK TO neograph_queued_write;");
                    }
                } else {
                    any_succeeded = true;
                }
                if (stmt_cache_) {
                    stmt_cache_->exec_cached(StatementCache::Sql::ReleaseQueuedWrite,
                                             "queued write release savepoint failed");
                } else {
                    exec_ddl("RELEASE neograph_queued_write;");
                }
                // A guard that ended the transaction itself leaves nothing for the next write to join.
                if (sqlite3_get_autocommit(db_) != 0) {
                    throw SqliteStoreFault("SqliteCheckpointStore: the batch transaction ended inside a write");
                }
            }
            if (hooks.before_commit) {
                std::vector<test_access::SqliteQueuedWriteKind> kinds;
                kinds.reserve(batch.size());
                for (const auto& write : batch) kinds.push_back(write->kind);
                hooks.before_commit(kinds);
            }
            transaction.commit();
            if (any_succeeded) {
                if (can_defer) {
                    has_unsynced_commits_.store(true, std::memory_order_release);
                } else {
                    note_committed_full_tx_locked(changes_before);
                }
            }
        } catch (...) {
            // Any other error fails the batch: SQLite rolled it back (the transaction's destructor), every write
            // in it gets this error, a refusal included, and none is kept. A refusal may rest on what an earlier
            // write of the batch did (the fence it raised, the value it stored), which the rollback took back, so
            // the batch's error replaces it; the refusal stays with its write (QueuedWrite::fail_with).
            const auto error = std::current_exception();
            for (auto& write : batch) write->fail_with(error);
            return;
        }
        // Publish or evict delta lineage only after the batch COMMIT succeeded, still under db_mutex_.
        if (stmt_cache_) {
            for (std::size_t idx = 0; idx < batch.size(); ++idx) {
                auto& write = batch[idx];
                if (*write->outcome || write->kind != QueuedWrite::Kind::StepCommit) continue;
                if (write->track_lineage && staged_per_write[idx].has_value()) {
                    const auto token = stmt_cache_->publish_lineage(
                        write->checkpoint.id, std::move(*staged_per_write[idx]));
                    if (write->result_token) *write->result_token = token;
                } else {
                    stmt_cache_->evict_lineage_id(write->checkpoint.id);
                }
            }
        }
        // After the shared COMMIT and before the store's lock is released, as a step commit alone refreshes its
        // lease, in batch order: each stored step commit with a lease refreshes it, so no other call of the store
        // sees the stored head advanced and the lease not. The refresh was validated inside the batch and cannot
        // fail; if it did, the lease would only lag the stored head, which the journal refuses at its next use.
        for (auto& write : batch) {
            if (*write->outcome || !write->lease) continue;
            try {
                detail::ManagedBudgetJournalAccess::refresh(write->lease, write->managed_head);
            } catch (...) {
            }
        }
    }
}

void SqliteCheckpointStore::answer_queued_write(std::shared_ptr<QueuedWrite> write,
                                                const std::function<void()>& post_hook,
                                                const std::function<void()>& marked_hook) noexcept {
    // The answer is taken out first. Then, under the write's lock, the write is marked answered, and the queue learns
    // whether the caller's coroutine ended before. While it is there, the queue's reference is parked in the write
    // for the coroutine's end to let go of (await_queued_write), so the write is released on the caller's side; a
    // write whose coroutine is gone is held by the queue alone and kept off this thread (the orphans). Either way this
    // thread never lets go of the last reference, and touches the write no more after the unlock.
    auto handoff    = std::move(write->handoff);
    auto executor   = std::move(write->executor);
    auto resume     = std::move(write->resume);
    bool frame_gone = false;
    {
        QueuedWrite&          marked = *write;
        const std::lock_guard lock(marked.release_lock);
        marked.answered = true;
        frame_gone      = marked.frame_gone;
        if (!frame_gone) marked.parked = std::move(write);
    }
    call_hook_that_must_not_throw(marked_hook);
    if (frame_gone) commit_queue_->keep_orphan(std::move(write));
    commit_queue_->answered.fetch_add(1, std::memory_order_acq_rel);
    if (handoff) {
        handoff->finish();
        handoff.reset();
        return;
    }
    try {
        if (post_hook) post_hook();
        post_queued_answer(executor, std::move(resume));
    } catch (...) {
        // The answer cannot be posted (only an allocation fails there): the caller is not resumed. Dropping its
        // continuation unwinds its coroutine through the caller's own executor (asio posts that unwinding), so a
        // frame holding the last reference to the store never ends on the drain's thread.
        executor = {};
        resume.reset();
    }
}

void SqliteCheckpointStore::close_commit_queue() noexcept {
    if (!commit_queue_) return;
    auto&                 queue = *commit_queue_;
    std::function<void()> closing;
    std::thread           drain;
    {
        std::lock_guard lock(queue.mutex);
        queue.closing = true;
        closing       = queue.hooks.closing;
        drain         = std::move(queue.drain);
    }
    if (closing) closing();
    queue.wake.notify_all();
    if (drain.joinable()) drain.join();
    CommitQueue::release_orphans(queue.take_orphans());
}

void SqliteCheckpointStore::set_commit_queue_hooks_for_test(
    const test_access::SqliteCommitQueueTestHooks& hooks) {
    if (!queues_writes()) return;
    auto&           queue = commit_queue_state();
    std::lock_guard lock(queue.mutex);
    queue.hooks = hooks;
}

std::uint64_t SqliteCheckpointStore::answered_queued_writes_for_test() const noexcept {
    return commit_queue_ ? commit_queue_->answered.load(std::memory_order_acquire) : 0;
}

std::unique_lock<std::mutex> SqliteCheckpointStore::hold_commit_queue_lock_for_test() {
    if (!queues_writes()) throw std::logic_error("SqliteCheckpointStore: no commit queue");
    return std::unique_lock<std::mutex>(commit_queue_state().mutex);
}

bool SqliteCheckpointStore::commit_queue_lock_is_free_for_test() {
    if (!queues_writes()) throw std::logic_error("SqliteCheckpointStore: no commit queue");
    const std::unique_lock<std::mutex> lock(commit_queue_state().mutex, std::try_to_lock);
    return lock.owns_lock();
}

bool SqliteCheckpointStore::commit_queue_made_for_test() const noexcept { return commit_queue_ != nullptr; }

std::size_t SqliteCheckpointStore::commit_queue_threads_for_test() {
    if (!commit_queue_) return 0;
    const std::lock_guard lock(commit_queue_->mutex);
    return commit_queue_->drain.joinable() ? 1 : 0;
}

// ── Asynchronous operations that the base class runs on the checkpoint pool ──
//
// Each returns the base class's operation, after the one check of a child's copy: in a child the pool's threads may be
// the parent's, and a task handed to them would never run.

asio::awaitable<void> SqliteCheckpointStore::save_async(const Checkpoint& cp) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    struct Impl {
        static asio::awaitable<void> run(SqliteCheckpointStore* self, Checkpoint cp) {
            if (self->opened_in_another_process()) [[unlikely]] {
                co_await asio::this_coro::executor;
                throw StoreOpenedInAnotherProcess(kStoreName);
            }
            if (is_exact_sqlite_store(*self)) {
                self->save(cp);
                co_return;
            }
            auto op = self->CheckpointStore::save_async(cp);
            co_await std::move(op);
        }
    };
    return Impl::run(this, cp);
#else
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<void>();
    return CheckpointStore::save_async(cp);
#endif
}

asio::awaitable<void> SqliteCheckpointStore::save_async(const Checkpoint& cp, CheckpointWriteFence fence) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    struct Impl {
        static asio::awaitable<void> run(SqliteCheckpointStore* self, Checkpoint cp,
                                         CheckpointWriteFence fence) {
            if (self->opened_in_another_process()) [[unlikely]] {
                co_await asio::this_coro::executor;
                throw StoreOpenedInAnotherProcess(kStoreName);
            }
            if (is_exact_sqlite_store(*self)) {
                self->save(cp, fence);
                co_return;
            }
            auto op = self->CheckpointStore::save_async(cp, std::move(fence));
            co_await std::move(op);
        }
    };
    return Impl::run(this, cp, std::move(fence));
#else
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<void>();
    return CheckpointStore::save_async(cp, std::move(fence));
#endif
}

asio::awaitable<std::optional<Checkpoint>> SqliteCheckpointStore::load_latest_async(const std::string& thread_id) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    struct Impl {
        static asio::awaitable<std::optional<Checkpoint>> run(SqliteCheckpointStore* self,
                                                              std::string thread_id) {
            if (self->opened_in_another_process()) [[unlikely]] {
                co_await asio::this_coro::executor;
                throw StoreOpenedInAnotherProcess(kStoreName);
            }
            if (is_exact_sqlite_store(*self)) co_return self->load_latest(thread_id);
            auto op = self->CheckpointStore::load_latest_async(thread_id);
            co_return co_await std::move(op);
        }
    };
    return Impl::run(this, thread_id);
#else
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<std::optional<Checkpoint>>();
    return CheckpointStore::load_latest_async(thread_id);
#endif
}

asio::awaitable<std::optional<Checkpoint>> SqliteCheckpointStore::load_by_id_async(const std::string& id) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    struct Impl {
        static asio::awaitable<std::optional<Checkpoint>> run(SqliteCheckpointStore* self,
                                                              std::string id) {
            if (self->opened_in_another_process()) [[unlikely]] {
                co_await asio::this_coro::executor;
                throw StoreOpenedInAnotherProcess(kStoreName);
            }
            if (is_exact_sqlite_store(*self)) co_return self->load_by_id(id);
            auto op = self->CheckpointStore::load_by_id_async(id);
            co_return co_await std::move(op);
        }
    };
    return Impl::run(this, id);
#else
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<std::optional<Checkpoint>>();
    return CheckpointStore::load_by_id_async(id);
#endif
}

asio::awaitable<std::vector<Checkpoint>> SqliteCheckpointStore::list_async(const std::string& thread_id, int limit) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    struct Impl {
        static asio::awaitable<std::vector<Checkpoint>> run(SqliteCheckpointStore* self,
                                                            std::string thread_id, int limit) {
            if (self->opened_in_another_process()) [[unlikely]] {
                co_await asio::this_coro::executor;
                throw StoreOpenedInAnotherProcess(kStoreName);
            }
            if (is_exact_sqlite_store(*self)) co_return self->list(thread_id, limit);
            auto op = self->CheckpointStore::list_async(thread_id, limit);
            co_return co_await std::move(op);
        }
    };
    return Impl::run(this, thread_id, limit);
#else
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<std::vector<Checkpoint>>();
    return CheckpointStore::list_async(thread_id, limit);
#endif
}

asio::awaitable<void> SqliteCheckpointStore::delete_thread_async(const std::string& thread_id) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    struct Impl {
        static asio::awaitable<void> run(SqliteCheckpointStore* self, std::string thread_id) {
            if (self->opened_in_another_process()) [[unlikely]] {
                co_await asio::this_coro::executor;
                throw StoreOpenedInAnotherProcess(kStoreName);
            }
            if (is_exact_sqlite_store(*self)) {
                self->delete_thread(thread_id);
                co_return;
            }
            auto op = self->CheckpointStore::delete_thread_async(thread_id);
            co_await std::move(op);
        }
    };
    return Impl::run(this, thread_id);
#else
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<void>();
    return CheckpointStore::delete_thread_async(thread_id);
#endif
}

asio::awaitable<void> SqliteCheckpointStore::delete_thread_async(const std::string& thread_id,
                                                                 CheckpointWriteFence fence) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    struct Impl {
        static asio::awaitable<void> run(SqliteCheckpointStore* self, std::string thread_id,
                                         CheckpointWriteFence fence) {
            if (self->opened_in_another_process()) [[unlikely]] {
                co_await asio::this_coro::executor;
                throw StoreOpenedInAnotherProcess(kStoreName);
            }
            if (is_exact_sqlite_store(*self)) {
                self->delete_thread(thread_id, fence);
                co_return;
            }
            auto op = self->CheckpointStore::delete_thread_async(thread_id, std::move(fence));
            co_await std::move(op);
        }
    };
    return Impl::run(this, thread_id, std::move(fence));
#else
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<void>();
    return CheckpointStore::delete_thread_async(thread_id, std::move(fence));
#endif
}

asio::awaitable<std::vector<PendingWrite>> SqliteCheckpointStore::get_writes_async(
    const std::string& thread_id, const std::string& parent_checkpoint_id) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    struct Impl {
        static asio::awaitable<std::vector<PendingWrite>> run(SqliteCheckpointStore* self,
                                                              std::string thread_id,
                                                              std::string parent_checkpoint_id) {
            if (self->opened_in_another_process()) [[unlikely]] {
                co_await asio::this_coro::executor;
                throw StoreOpenedInAnotherProcess(kStoreName);
            }
            if (is_exact_sqlite_store(*self)) co_return self->get_writes(thread_id, parent_checkpoint_id);
            auto op = self->CheckpointStore::get_writes_async(thread_id, parent_checkpoint_id);
            co_return co_await std::move(op);
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id);
#else
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<std::vector<PendingWrite>>();
    return CheckpointStore::get_writes_async(thread_id, parent_checkpoint_id);
#endif
}

asio::awaitable<void> SqliteCheckpointStore::clear_writes_async(const std::string& thread_id,
                                                                const std::string& parent_checkpoint_id) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    struct Impl {
        static asio::awaitable<void> run(SqliteCheckpointStore* self, std::string thread_id,
                                         std::string parent_checkpoint_id) {
            if (self->opened_in_another_process()) [[unlikely]] {
                co_await asio::this_coro::executor;
                throw StoreOpenedInAnotherProcess(kStoreName);
            }
            if (is_exact_sqlite_store(*self)) {
                self->clear_writes(thread_id, parent_checkpoint_id);
                co_return;
            }
            auto op = self->CheckpointStore::clear_writes_async(thread_id, parent_checkpoint_id);
            co_await std::move(op);
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id);
#else
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<void>();
    return CheckpointStore::clear_writes_async(thread_id, parent_checkpoint_id);
#endif
}

asio::awaitable<void> SqliteCheckpointStore::clear_writes_async(const std::string& thread_id,
                                                                const std::string& parent_checkpoint_id,
                                                                CheckpointWriteFence fence) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    struct Impl {
        static asio::awaitable<void> run(SqliteCheckpointStore* self, std::string thread_id,
                                         std::string parent_checkpoint_id,
                                         CheckpointWriteFence fence) {
            if (self->opened_in_another_process()) [[unlikely]] {
                co_await asio::this_coro::executor;
                throw StoreOpenedInAnotherProcess(kStoreName);
            }
            if (is_exact_sqlite_store(*self)) {
                self->clear_writes(thread_id, parent_checkpoint_id, fence);
                co_return;
            }
            auto op = self->CheckpointStore::clear_writes_async(
                thread_id, parent_checkpoint_id, std::move(fence));
            co_await std::move(op);
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id, std::move(fence));
#else
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<void>();
    return CheckpointStore::clear_writes_async(thread_id, parent_checkpoint_id, std::move(fence));
#endif
}

asio::awaitable<std::uint64_t> SqliteCheckpointStore::raise_fence_async(std::string owner_scope, std::string run_id,
                                                                        std::uint64_t min_fence) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (opened_in_another_process()) [[unlikely]] {
        co_await asio::this_coro::executor;
        throw StoreOpenedInAnotherProcess(kStoreName);
    }
    if (is_exact_sqlite_store(*this)) co_return raise_fence(owner_scope, run_id, min_fence);
    auto op = CheckpointStore::raise_fence_async(std::move(owner_scope), std::move(run_id), min_fence);
    co_return co_await std::move(op);
#else
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<std::uint64_t>();
    return CheckpointStore::raise_fence_async(std::move(owner_scope), std::move(run_id), min_fence);
#endif
}

asio::awaitable<std::uint64_t> SqliteCheckpointStore::load_fence_async(std::string owner_scope, std::string run_id) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (opened_in_another_process()) [[unlikely]] {
        co_await asio::this_coro::executor;
        throw StoreOpenedInAnotherProcess(kStoreName);
    }
    if (is_exact_sqlite_store(*this)) co_return load_fence(owner_scope, run_id);
    auto op = CheckpointStore::load_fence_async(std::move(owner_scope), std::move(run_id));
    co_return co_await std::move(op);
#else
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<std::uint64_t>();
    return CheckpointStore::load_fence_async(std::move(owner_scope), std::move(run_id));
#endif
}

asio::awaitable<void> SqliteCheckpointStore::publish_managed_budget_fork_async(Checkpoint authenticated_source,
                                                                               Checkpoint genuine_shared_bank_fork) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (opened_in_another_process()) [[unlikely]] {
        co_await asio::this_coro::executor;
        throw StoreOpenedInAnotherProcess(kStoreName);
    }
    if (is_exact_sqlite_store(*this)) {
        publish_managed_budget_fork(authenticated_source, genuine_shared_bank_fork);
        co_return;
    }
    auto op = CheckpointStore::publish_managed_budget_fork_async(
        std::move(authenticated_source), std::move(genuine_shared_bank_fork));
    co_await std::move(op);
#else
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<void>();
    return CheckpointStore::publish_managed_budget_fork_async(std::move(authenticated_source),
                                                              std::move(genuine_shared_bank_fork));
#endif
}

asio::awaitable<void> SqliteCheckpointStore::publish_managed_budget_fork_async(Checkpoint authenticated_source,
                                                                               Checkpoint genuine_shared_bank_fork,
                                                                               CheckpointWriteFence fence) {
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
    if (opened_in_another_process()) [[unlikely]] {
        co_await asio::this_coro::executor;
        throw StoreOpenedInAnotherProcess(kStoreName);
    }
    if (is_exact_sqlite_store(*this)) {
        publish_managed_budget_fork(authenticated_source, genuine_shared_bank_fork, fence);
        co_return;
    }
    auto op = CheckpointStore::publish_managed_budget_fork_async(
        std::move(authenticated_source), std::move(genuine_shared_bank_fork), std::move(fence));
    co_await std::move(op);
#else
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<void>();
    return CheckpointStore::publish_managed_budget_fork_async(std::move(authenticated_source),
                                                              std::move(genuine_shared_bank_fork), std::move(fence));
#endif
}

size_t SqliteCheckpointStore::blob_count() {
    check_opened_in_this_process();
    std::lock_guard lock(db_mutex_);
    Stmt q(db_, stmt_cache_.get(), Stmt::CachedSql::BlobCount);
    if (q.step() != SQLITE_ROW) {
        throw_sqlite_error(db_, "blob_count query failed");
    }
    return static_cast<size_t>(q.column_int64(0));
}

void SqliteCheckpointStore::before_write_transaction_locked() {
    if (fault_latched_ ||
        (fault_mode_ == WriteFaultMode::StopAfterCommittedTransactions &&
         committed_write_transactions_.load(std::memory_order_relaxed) >= fault_limit_)) {
        fault_latched_ = true;
        throw SqliteStoreFault("SqliteCheckpointStore: write stopped at transaction boundary");
    }
}

void SqliteCheckpointStore::before_write_statement_locked() {
    if (fault_latched_ ||
        (fault_mode_ == WriteFaultMode::StopAfterWriteStatements &&
         executed_write_statements_.load(std::memory_order_relaxed) >= fault_limit_)) {
        fault_latched_ = true;
        throw SqliteStoreFault("SqliteCheckpointStore: write stopped at statement boundary");
    }
}

void SqliteCheckpointStore::after_write_statement_locked() {
    const auto count = executed_write_statements_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (fault_latched_ ||
        (fault_mode_ == WriteFaultMode::StopAfterWriteStatements && count >= fault_limit_)) {
        fault_latched_ = true;
        throw SqliteStoreFault("SqliteCheckpointStore: write stopped at statement boundary");
    }
}

void SqliteCheckpointStore::note_begin_write_transaction_locked() noexcept {
    in_tracked_write_tx_ = true;
}

void SqliteCheckpointStore::note_committed_write_transaction_locked() noexcept {
    in_tracked_write_tx_ = false;
    committed_write_transactions_.fetch_add(1, std::memory_order_acq_rel);
}

void SqliteCheckpointStore::note_aborted_write_transaction_locked() noexcept {
    in_tracked_write_tx_ = false;
}

std::uint64_t SqliteCheckpointStore::committed_write_transactions_for_test() const noexcept {
    return committed_write_transactions_.load(std::memory_order_acquire);
}

std::uint64_t SqliteCheckpointStore::executed_write_statements_for_test() const noexcept {
    return executed_write_statements_.load(std::memory_order_acquire);
}

void SqliteCheckpointStore::stop_writes_after_committed_transactions_for_test(
    std::uint64_t limit) {
    std::lock_guard lock(db_mutex_);
    fault_mode_ = WriteFaultMode::StopAfterCommittedTransactions;
    fault_limit_ = limit;
    fault_latched_ = false;
}

void SqliteCheckpointStore::stop_writes_after_statements_for_test(std::uint64_t limit) {
    std::lock_guard lock(db_mutex_);
    fault_mode_ = WriteFaultMode::StopAfterWriteStatements;
    fault_limit_ = limit;
    fault_latched_ = false;
}

void SqliteCheckpointStore::clear_write_fault_for_test() noexcept {
    std::lock_guard lock(db_mutex_);
    fault_mode_ = WriteFaultMode::None;
    fault_limit_ = 0;
    fault_latched_ = false;
}

std::uint64_t SqliteCheckpointStore::statement_prepare_count_for_test() const noexcept {
    return stmt_cache_ ? stmt_cache_->prepare_count() : 0;
}

void SqliteCheckpointStore::reset_statement_prepare_count_for_test() noexcept {
    std::lock_guard lock(db_mutex_);
    if (stmt_cache_) stmt_cache_->reset_prepare_count();
}

std::uint64_t SqliteCheckpointStore::synchronous_pragma_count_for_test() const noexcept {
    return synchronous_pragma_count_.load(std::memory_order_relaxed);
}

namespace detail {

struct SqliteDeltaImpl {
    static std::pair<std::optional<Checkpoint>, std::uint64_t> load_latest(
        CheckpointStore& store, const std::string& thread_id) {
        return static_cast<SqliteCheckpointStore&>(store).load_latest_with_token_impl(thread_id);
    }

    static std::pair<std::optional<Checkpoint>, std::uint64_t> load_by_id(
        CheckpointStore& store, const std::string& id) {
        return static_cast<SqliteCheckpointStore&>(store).load_by_id_with_token_impl(id);
    }

    static asio::awaitable<std::pair<std::optional<Checkpoint>, std::uint64_t>> load_latest_async(
        std::shared_ptr<CheckpointStore> store, std::string thread_id) {
        auto& sq = static_cast<SqliteCheckpointStore&>(*store);
        sq.check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
        co_return sq.load_latest_with_token_impl(thread_id);
#endif
        auto out = std::make_shared<std::pair<std::optional<Checkpoint>, std::uint64_t>>();
        co_await detail::run_on_blocking_pool(
            [store, thread_id = std::move(thread_id), out] {
                *out = static_cast<SqliteCheckpointStore&>(*store).load_latest_with_token_impl(thread_id);
            });
        co_return std::move(*out);
    }

    static asio::awaitable<std::pair<std::optional<Checkpoint>, std::uint64_t>> load_by_id_async(
        std::shared_ptr<CheckpointStore> store, std::string id) {
        auto& sq = static_cast<SqliteCheckpointStore&>(*store);
        sq.check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
        co_return sq.load_by_id_with_token_impl(id);
#endif
        auto out = std::make_shared<std::pair<std::optional<Checkpoint>, std::uint64_t>>();
        co_await detail::run_on_blocking_pool(
            [store, id = std::move(id), out] {
                *out = static_cast<SqliteCheckpointStore&>(*store).load_by_id_with_token_impl(id);
            });
        co_return std::move(*out);
    }

    static std::uint64_t save(
        CheckpointStore& store,
        const Checkpoint& cp,
        const CheckpointWriteFence& fence,
        const CheckpointSaveDelta* delta) {
        return static_cast<SqliteCheckpointStore&>(store).save_with_delta_impl(
            cp, fence.active() ? &fence : nullptr, delta, /*track_lineage=*/true);
    }

    static asio::awaitable<std::uint64_t> save_async(
        std::shared_ptr<CheckpointStore> store,
        Checkpoint cp,
        CheckpointWriteFence fence,
        std::shared_ptr<const CheckpointSaveDelta> delta) {
        auto& sq = static_cast<SqliteCheckpointStore&>(*store);
        sq.check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
        co_return sq.save_with_delta_impl(
            cp, fence.active() ? &fence : nullptr, delta.get(), /*track_lineage=*/true);
#endif
        auto out = std::make_shared<std::uint64_t>(0);
        co_await detail::run_on_blocking_pool(
            [store,
             cp = std::move(cp),
             fence = std::move(fence),
             delta = std::move(delta),
             out] {
                *out = static_cast<SqliteCheckpointStore&>(*store).save_with_delta_impl(
                    cp, fence.active() ? &fence : nullptr, delta.get(), /*track_lineage=*/true);
            });
        co_return *out;
    }

    static std::uint64_t commit_step(
        CheckpointStore& store,
        const Checkpoint& cp,
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const std::string& clear_writes_parent_id,
        const CheckpointWriteFence& fence,
        const CheckpointSaveDelta* delta,
        bool barrier) {
        return static_cast<SqliteCheckpointStore&>(store).commit_step_with_delta_impl(
            cp, lease, clear_writes_parent_id, fence.active() ? &fence : nullptr, delta,
            /*track_lineage=*/true, barrier);
    }

    static asio::awaitable<std::uint64_t> commit_step_async(
        std::shared_ptr<CheckpointStore> store,
        Checkpoint cp,
        std::shared_ptr<OwnedManagedBudgetLease> lease,
        std::string clear_writes_parent_id,
        CheckpointWriteFence fence,
        std::shared_ptr<const CheckpointSaveDelta> delta,
        bool barrier) {
        auto keep = std::move(store);
        co_return co_await static_cast<SqliteCheckpointStore&>(*keep).commit_step_with_delta_async_impl(
            std::move(cp), std::move(lease), std::move(clear_writes_parent_id),
            std::move(fence), std::move(delta), barrier);
    }

    static std::uint64_t publish_managed_budget(
        CheckpointStore& store,
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const Checkpoint& cp,
        const CheckpointWriteFence& fence,
        const CheckpointSaveDelta* delta) {
        return static_cast<SqliteCheckpointStore&>(store).publish_managed_budget_with_delta_impl(
            lease, cp, fence, delta, /*track_lineage=*/true);
    }

    static asio::awaitable<std::uint64_t> publish_managed_budget_async(
        std::shared_ptr<CheckpointStore> store,
        std::shared_ptr<OwnedManagedBudgetLease> lease,
        Checkpoint cp,
        CheckpointWriteFence fence,
        std::shared_ptr<const CheckpointSaveDelta> delta) {
        auto& sq = static_cast<SqliteCheckpointStore&>(*store);
        sq.check_opened_in_this_process();
#if !NEOGRAPH_BUILD_THREADS && (defined(__EMSCRIPTEN__) || defined(__wasi__))
        co_return sq.publish_managed_budget_with_delta_impl(
            lease, cp, fence, delta.get(), /*track_lineage=*/true);
#endif
        auto out = std::make_shared<std::uint64_t>(0);
        co_await detail::run_on_blocking_pool(
            [store,
             lease = std::move(lease),
             cp = std::move(cp),
             fence = std::move(fence),
             delta = std::move(delta),
             out] {
                *out = static_cast<SqliteCheckpointStore&>(*store).publish_managed_budget_with_delta_impl(
                    lease, cp, fence, delta.get(), /*track_lineage=*/true);
            });
        co_return *out;
    }
};

namespace {

const CheckpointDeltaOps kSqliteDeltaOps{
    &SqliteDeltaImpl::load_latest,
    &SqliteDeltaImpl::load_by_id,
    &SqliteDeltaImpl::load_latest_async,
    &SqliteDeltaImpl::load_by_id_async,
    &SqliteDeltaImpl::save,
    &SqliteDeltaImpl::save_async,
    &SqliteDeltaImpl::commit_step,
    &SqliteDeltaImpl::commit_step_async,
    &SqliteDeltaImpl::publish_managed_budget,
    &SqliteDeltaImpl::publish_managed_budget_async,
    nullptr,
    nullptr,
    nullptr,
};

}  // namespace

void ensure_sqlite_delta_ops_registered() noexcept {
    CheckpointDeltaAccess::register_store_ops(typeid(SqliteCheckpointStore), &kSqliteDeltaOps);
}

}  // namespace detail

} // namespace neograph::graph

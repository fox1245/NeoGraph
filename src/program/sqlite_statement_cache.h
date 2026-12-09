#pragma once

#include "sqlite_v3_api.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace neograph::program::detail::sqlite_v3 {

struct StatementCacheStats {
    /// Statements prepared through the cache since the last reset of the counter.
    std::uint64_t prepares = 0;
    /// Statement texts that currently have at least one idle statement in the cache.
    std::size_t texts = 0;
    /// Idle statements held by the cache (a text used in a nested way holds more than one).
    std::size_t idle = 0;
};

/// The store's ONE prepared-statement cache of a connection: a pool of idle statements per statement text. A
/// statement taken from the pool is reset and has its bindings cleared; a second use of the same text while the first
/// is still out gets a second statement. The cache is internally synchronised.
class NEOGRAPH_SQLITE_V3_API StatementCache final {
public:
    StatementCache() = default;
    ~StatementCache();
    StatementCache(const StatementCache&)            = delete;
    StatementCache& operator=(const StatementCache&) = delete;

    struct Lease {
        sqlite3_stmt*              statement = nullptr;
        std::vector<sqlite3_stmt*>* pool     = nullptr;
    };

    /// Takes an idle statement of `sql` or prepares one; throws std::runtime_error("SQLite prepare: ...") when the
    /// text does not prepare.
    [[nodiscard]] Lease acquire(sqlite3* db, std::string_view sql);

    /// Gives a statement back: it is reset and its bindings are cleared first, so that it holds no read snapshot.
    void release(const Lease& lease) noexcept;

    /// Finalizes every idle statement. The owner calls it with no statement out (before the connection closes, when
    /// the write codec is reconfigured); a statement given back later would simply be idle again.
    void clear() noexcept;

    [[nodiscard]] StatementCacheStats stats() const noexcept;
    void                              reset_prepare_count() noexcept;

private:
    mutable std::mutex                                             mutex_;
    std::map<std::string, std::vector<sqlite3_stmt*>, std::less<>> statements_;
    std::atomic<std::uint64_t>                                     prepares_{0};
};

/// The cache of a connection is found by the connection handle: the owner of the connection registers it after the
/// schema is in place and unregisters it (and clears it) before the connection closes. The rollbacks on the unwind
/// paths of the transaction guards (destructors, a failed call) deliberately use a one-shot statement and do not take
/// one from the cache: they run on failure, and a failure that has to compile one statement is not a hot path.
///
/// Precondition of `unregister_statement_cache`: no `PooledStatement` of that connection is alive. A lease keeps the
/// cache it came from and gives its statement back to it; the store satisfies this because its lock and the stack scopes
/// of its statements end every lease before the call returns.
NEOGRAPH_SQLITE_V3_API void            register_statement_cache(sqlite3* db, StatementCache* cache);
NEOGRAPH_SQLITE_V3_API void            unregister_statement_cache(sqlite3* db) noexcept;
[[nodiscard]] NEOGRAPH_SQLITE_V3_API StatementCache* find_statement_cache(sqlite3* db) noexcept;

/// A statement of `sql` for the duration of a scope: from the connection's cache when one is registered, otherwise
/// prepared and finalized with the scope. A statement that is left mid-step (an exception, a row not read to its end)
/// is reset when the scope ends, so that it holds no read snapshot afterwards.
class NEOGRAPH_SQLITE_V3_API PooledStatement final {
public:
    PooledStatement(sqlite3* db, std::string_view sql);
    ~PooledStatement();
    PooledStatement(const PooledStatement&)            = delete;
    PooledStatement& operator=(const PooledStatement&) = delete;

    [[nodiscard]] sqlite3_stmt* get() const noexcept { return statement_; }

private:
    sqlite3*              db_        = nullptr;
    sqlite3_stmt*         statement_ = nullptr;
    StatementCache*       cache_     = nullptr;
    StatementCache::Lease lease_{};
};

}  // namespace neograph::program::detail::sqlite_v3

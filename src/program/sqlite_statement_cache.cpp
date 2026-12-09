#include "sqlite_statement_cache.h"

#include <sqlite3.h>

#include <stdexcept>
#include <unordered_map>

namespace neograph::program::detail::sqlite_v3 {
namespace {

std::mutex& registry_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<sqlite3*, StatementCache*>& registry() {
    static std::unordered_map<sqlite3*, StatementCache*> map;
    return map;
}

[[noreturn]] void throw_prepare(sqlite3* db) {
    throw std::runtime_error(std::string("SQLite prepare: ") + (db ? sqlite3_errmsg(db) : "SQLite unavailable"));
}

}  // namespace

StatementCache::~StatementCache() {
    clear();
}

StatementCache::Lease StatementCache::acquire(sqlite3* db, std::string_view sql) {
    if (db == nullptr) throw_prepare(nullptr);
    std::vector<sqlite3_stmt*>* pool = nullptr;
    sqlite3_stmt*               idle = nullptr;
    {
        std::lock_guard lock(mutex_);
        auto            found = statements_.find(sql);
        if (found == statements_.end()) {
            found = statements_.emplace(std::string(sql), std::vector<sqlite3_stmt*>{}).first;
        }
        pool = &found->second;
        if (!pool->empty()) {
            idle = pool->back();
            pool->pop_back();
        }
    }
    if (idle != nullptr) {
        // Reset when it was given back; again here so that a statement is never used in a state its last user left.
        if (sqlite3_reset(idle) != SQLITE_OK || sqlite3_clear_bindings(idle) != SQLITE_OK) {
            const std::string message = sqlite3_errmsg(db);
            sqlite3_finalize(idle);
            throw std::runtime_error("SQLite reset: " + message);
        }
        return Lease{idle, pool};
    }
    sqlite3_stmt* statement = nullptr;
    if (sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &statement, nullptr) != SQLITE_OK) {
        if (statement != nullptr) sqlite3_finalize(statement);
        throw_prepare(db);
    }
    prepares_.fetch_add(1, std::memory_order_relaxed);
    return Lease{statement, pool};
}

void StatementCache::release(const Lease& lease) noexcept {
    if (lease.statement == nullptr) return;
    sqlite3_reset(lease.statement);
    sqlite3_clear_bindings(lease.statement);
    try {
        std::lock_guard lock(mutex_);
        lease.pool->push_back(lease.statement);
        return;
    } catch (...) {
    }
    sqlite3_finalize(lease.statement);
}

void StatementCache::clear() noexcept {
    try {
        std::lock_guard lock(mutex_);
        for (auto& [sql, pool] : statements_) {
            for (sqlite3_stmt* statement : pool) {
                sqlite3_finalize(statement);
            }
            pool.clear();
        }
    } catch (...) {
    }
}

StatementCacheStats StatementCache::stats() const noexcept {
    StatementCacheStats out;
    out.prepares = prepares_.load(std::memory_order_relaxed);
    try {
        std::lock_guard lock(mutex_);
        for (const auto& [sql, pool] : statements_) {
            if (!pool.empty()) ++out.texts;
            out.idle += pool.size();
        }
    } catch (...) {
    }
    return out;
}

void StatementCache::reset_prepare_count() noexcept {
    prepares_.store(0, std::memory_order_relaxed);
}

void register_statement_cache(sqlite3* db, StatementCache* cache) {
    std::lock_guard lock(registry_mutex());
    registry()[db] = cache;
}

void unregister_statement_cache(sqlite3* db) noexcept {
    std::lock_guard lock(registry_mutex());
    registry().erase(db);
}

StatementCache* find_statement_cache(sqlite3* db) noexcept {
    std::lock_guard lock(registry_mutex());
    const auto      found = registry().find(db);
    return found == registry().end() ? nullptr : found->second;
}

PooledStatement::PooledStatement(sqlite3* db, std::string_view sql) : db_(db) {
    if (db_ == nullptr) throw_prepare(nullptr);
    cache_ = find_statement_cache(db_);
    if (cache_ != nullptr) {
        lease_     = cache_->acquire(db_, sql);
        statement_ = lease_.statement;
        return;
    }
    if (sqlite3_prepare_v2(db_, sql.data(), static_cast<int>(sql.size()), &statement_, nullptr) != SQLITE_OK) {
        if (statement_ != nullptr) sqlite3_finalize(statement_);
        statement_ = nullptr;
        throw_prepare(db_);
    }
}

PooledStatement::~PooledStatement() {
    if (statement_ == nullptr) return;
    if (cache_ != nullptr) {
        cache_->release(lease_);
        return;
    }
    sqlite3_finalize(statement_);
}

}  // namespace neograph::program::detail::sqlite_v3

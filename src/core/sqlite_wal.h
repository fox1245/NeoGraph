#pragma once

// Switches a SQLite database to write-ahead logging when a store opens it,
// safely while another connection, in this process or another, opens the same
// file at the same moment.

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <iterator>
#include <string>
#include <thread>

namespace neograph::detail {

struct SqliteBusyState {
    std::chrono::milliseconds             timeout{0};
    std::chrono::steady_clock::time_point deadline{};
    bool                                  active = false;
};

inline int sqlite_subms_busy_callback(void* userdata, int count) noexcept {
    auto* state = static_cast<SqliteBusyState*>(userdata);
    if (!state || state->timeout.count() <= 0) return 0;
#if NEOGRAPH_BUILD_THREADS
    const auto now = std::chrono::steady_clock::now();
    if (count <= 0 || !state->active) {
        state->deadline = now + state->timeout;
        state->active   = true;
    }
    if (now >= state->deadline) {
        state->active = false;
        return 0;
    }
    static constexpr int kDelaysUs[] = {
        50, 100, 150, 250, 400, 600, 1000, 1500, 2500, 5000, 10000,
    };
    const std::size_t idx =
        static_cast<std::size_t>(count) < std::size(kDelaysUs)
            ? static_cast<std::size_t>(count)
            : (std::size(kDelaysUs) - 1);
    const auto step      = std::chrono::microseconds(kDelaysUs[idx]);
    const auto remaining = state->deadline - now;
    std::this_thread::sleep_for(
        remaining < std::chrono::steady_clock::duration(step)
            ? remaining
            : std::chrono::steady_clock::duration(step));
    return 1;
#else
    (void)count;
    return 0;
#endif
}

inline int sqlite_install_subms_busy_handler(
    sqlite3* db, SqliteBusyState* state, std::chrono::milliseconds timeout) noexcept {
    if (!db) return SQLITE_MISUSE;
    if (!state || timeout.count() <= 0) {
        return sqlite3_busy_handler(db, nullptr, nullptr);
    }
    state->timeout = timeout;
    state->active  = false;
    return sqlite3_busy_handler(db, &sqlite_subms_busy_callback, state);
}

inline void sqlite_clear_busy_handler(sqlite3* db) noexcept {
    if (db) (void)sqlite3_busy_handler(db, nullptr, nullptr);
}

// On a database that is not yet in WAL mode, PRAGMA journal_mode=WAL reads the
// file and then takes the write lock to rewrite its header. When two
// connections switch the same file at once (two stores, or two processes,
// opening one new database), both hold the read lock, and the one that asks
// for the write lock second cannot wait for the first without deadlock: SQLite
// returns SQLITE_BUSY to it at once, without calling the busy handler
// (https://www.sqlite.org/c3ref/busy_handler.html), whatever the busy timeout.
// This retries the switch, backing off from 1 ms to 50 ms, until `budget` has
// elapsed, and returns the last SQLite result code; the connection's error
// message describes a failure. A database already in WAL mode needs no write
// lock, so the first attempt returns.
inline int sqlite_set_journal_mode(sqlite3* db, bool wal, std::chrono::milliseconds budget,
                                   std::string* actual_mode_out = nullptr) {
    const char* pragma = wal ? "PRAGMA journal_mode=WAL;" : "PRAGMA journal_mode=DELETE;";
    auto capture_mode = [](void* data, int argc, char** argv, char**) -> int {
        if (data != nullptr && argc > 0 && argv[0] != nullptr) {
            *static_cast<std::string*>(data) = argv[0];
        }
        return 0;
    };
    const auto deadline = std::chrono::steady_clock::now() + budget;
    auto       pause    = std::chrono::milliseconds(1);
    while (true) {
        if (actual_mode_out != nullptr) actual_mode_out->clear();
        const int status = sqlite3_exec(
            db, pragma, actual_mode_out ? +capture_mode : nullptr, actual_mode_out, nullptr);
        if ((status & 0xff) != SQLITE_BUSY) return status;
#if NEOGRAPH_BUILD_THREADS
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return status;
        std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(pause, deadline - now));
        pause = std::min(pause * 2, std::chrono::milliseconds(50));
#else
        (void)deadline;
        (void)pause;
        return status;
#endif
    }
}

inline int sqlite_enable_wal(sqlite3* db, std::chrono::milliseconds budget) {
#if defined(__EMSCRIPTEN__) || defined(__wasi__)
    return sqlite_set_journal_mode(db, false, budget);
#else
    return sqlite_set_journal_mode(db, true, budget);
#endif
}

inline bool sqlite_enable_and_verify_foreign_keys(
    sqlite3*                            db,
    std::string*                        error_out         = nullptr,
    const std::function<void(sqlite3*)>& after_enable_hook = {}) {
    if (db == nullptr) {
        if (error_out) *error_out = "SQLite database handle must not be null";
        return false;
    }
    char* error = nullptr;
    if (sqlite3_exec(db, "PRAGMA foreign_keys=ON;", nullptr, nullptr, &error) != SQLITE_OK) {
        if (error_out) *error_out = error ? error : sqlite3_errmsg(db);
        sqlite3_free(error);
        return false;
    }
    if (after_enable_hook) {
        after_enable_hook(db);
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA foreign_keys;", -1, &stmt, nullptr) != SQLITE_OK) {
        if (error_out) *error_out = sqlite3_errmsg(db);
        return false;
    }
    const int          rc       = sqlite3_step(stmt);
    const int          col_type = (rc == SQLITE_ROW) ? sqlite3_column_type(stmt, 0) : SQLITE_NULL;
    const sqlite3_int64 value   = (rc == SQLITE_ROW && col_type == SQLITE_INTEGER) ? sqlite3_column_int64(stmt, 0) : 0;
    const std::string  step_err = (rc != SQLITE_ROW && rc != SQLITE_DONE) ? sqlite3_errmsg(db) : std::string{};
    sqlite3_finalize(stmt);
    if (rc == SQLITE_ROW && col_type == SQLITE_INTEGER && value == 1) {
        return true;
    }
    if (error_out) {
        *error_out = step_err.empty() ? "SQLite foreign_keys PRAGMA did not read back as ON" : step_err;
    }
    return false;
}

}  // namespace neograph::detail

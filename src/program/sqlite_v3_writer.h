#pragma once

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "sqlite_v3_api.h"
#include "sqlite_v3_source.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>

struct sqlite3;

namespace neograph::program::detail::sqlite_v3 {

/// Boundary checkpoints emitted during a SQLite v3 write transaction.
enum class SqliteWriteStep : std::uint8_t {
    AfterRunSegment,
    AfterLineageSegment,
    AfterRelationSegment,
    AfterIndexRows,
    AfterRunRefMove,
    AfterLineageRefMove,
    AfterRelationRefMove,
    BeforeCommit,
};

class NEOGRAPH_SQLITE_V3_API SqlTransactionGuard final {
public:
    explicit SqlTransactionGuard(sqlite3* db, bool manage = true);
    ~SqlTransactionGuard();
    SqlTransactionGuard(const SqlTransactionGuard&)            = delete;
    SqlTransactionGuard& operator=(const SqlTransactionGuard&) = delete;

    [[nodiscard]] bool active() const noexcept { return active_; }
    void               begin_immediate();
    void               commit();
    void               rollback();

private:
    void exec_raw(std::string_view sql);

    sqlite3* db_     = nullptr;
    bool     active_ = false;
};

struct SqliteWriteOptions {
    bool                                  manage_transaction       = true;
    bool                                  rely_on_sql_cas          = false;
    bool                                  raise_store_write_format = false;
    bool                                  force_zero_row_cas       = false;
    const memory_v3::V3LayoutSource*      seeded_layout            = nullptr;
    std::shared_ptr<const SqliteV3Statements> sql;
    std::function<void(SqliteWriteStep)>  on_step;
    std::function<void(sqlite3*)>         before_cas;
    std::function<void(sqlite3*)>         before_read_set_check;
    std::function<void()>                 rollback_transaction;
};

struct SqliteCommitResult {
    memory_v3::StageVerdict verdict;
    [[nodiscard]] bool ok() const noexcept { return verdict.ok(); }
};

/// Validates a staged v3 transaction against the live SQLite layout without modifying tables.
[[nodiscard]] NEOGRAPH_SQLITE_V3_API memory_v3::StageVerdict validate_sqlite_stage(sqlite3* db,
                                                                                 const SqliteStage& stage);

/// Validates and atomically persists `stage` in a single SQLite write transaction, running
/// registered commit actions only after commit succeeds.
[[nodiscard]] NEOGRAPH_SQLITE_V3_API SqliteCommitResult commit_sqlite_stage(sqlite3* db, SqliteStage& stage,
                                                                          const SqliteWriteOptions& options = {});

/// Stages `plan` over existing ordinals and commits it atomically in one SQLite write transaction.
[[nodiscard]] NEOGRAPH_SQLITE_V3_API SqliteCommitResult apply_sqlite_write_plan(
    sqlite3* db, const memory_v3::WritePlan& plan, const SqliteWriteOptions& options = {});

}  // namespace neograph::program::detail::sqlite_v3

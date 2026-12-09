#pragma once

// The writer of the v3 layout in the PostgreSQL store. It writes one stage (one validated transaction: the segments, the
// index rows, the ref moves and the refs the write read without moving them) in the stage's transaction, with every
// statement and the COMMIT sent in one pipeline: one statement per segment, per index row, per set-once lineage ordinal,
// per moved ref and per unmoved read ref, then the COMMIT. A statement that must change exactly one row, or find the ref
// it expects, carries the CAS guard: on a miss the server aborts the transaction, the COMMIT is skipped, the writer rolls
// back and answers the refusal as a typed stage verdict. Kept frames advance only after the COMMIT was answered.

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "postgres_v3_source.h"

#include <libpq-fe.h>
#include <neograph/api.h>

#include <cstdint>
#include <functional>
#include <span>

namespace neograph::program::detail::postgres_v3 {

/// The points of a write at which a test may fail it: each follows the statements of one group, BeforeCommit precedes
/// the COMMIT. A hook that throws there rolls the transaction back.
enum class PostgresWriteStep : std::uint8_t {
    AfterRunSegment,
    AfterLineageSegment,
    AfterRelationSegment,
    AfterIndexRows,
    AfterRunRefMove,
    AfterLineageRefMove,
    AfterRelationRefMove,
    BeforeCommit,
};

struct PostgresWriteOptions {
    /// Raise the store header's write format to the v3 one in the same transaction (the first v3 write of a store).
    bool raise_store_write_format = false;
    /// For tests: the compare-and-set of every moved ref expects a sequence no ref has, and an absent ref is not
    /// inserted, so that the move changes no row.
    bool force_zero_row_cas = false;
    /// For tests: called after each group of statements was queued.
    std::function<void(PostgresWriteStep)> on_step;
    /// For tests: called with the connection's socket right after the statements and the COMMIT were sent, before any
    /// answer is read.
    std::function<void(int)> after_commit_send;
    /// Send the statements in one pipeline (when the client library has pipeline mode), else one by one.
    bool use_pipeline = true;
};

struct PostgresCommitResult {
    memory_v3::StageVerdict verdict;
    /// A refusal that a row another transaction wrote explains: the server answered a serialization failure (a row the
    /// stage changes or checks was changed after the stage's snapshot) or a unique violation (a key the stage inserts is
    /// held). A write planned again from a newer snapshot sees that row; a refusal without it is not explained so.
    bool                    concurrent = false;
    [[nodiscard]] bool      ok() const noexcept { return verdict.ok(); }
};

/// Checks the stage (the shared stage rules, over what the stage itself holds), writes it and commits its transaction.
/// A refusal (a ref that moved, a key that is taken, a set-once lineage ordinal set to another) rolls the transaction back
/// and is answered as the verdict; nothing of the stage stays and its after-commit actions do not run. A fault or an
/// error throws after the rollback. A COMMIT sent whose answer was lost throws PostgresV3Error CommitOutcomeUnknown: the
/// transaction committed whole or not at all, and the after-commit actions do not run.
[[nodiscard]] NEOGRAPH_PROGRAM_API PostgresCommitResult commit_postgres_stage(PostgresStage&              stage,
                                                                              const PostgresWriteOptions& options = {});

/// Checks expectations and commits `stages` in member order inside the single open transaction on `connection`.
/// Ref moves targeting the same `(kind, subject)` across consecutive stages are verified continuous and coalesced
/// into a single initial-expected -> final-next guard. Caller must handle rollback on refusal and run each stage's
/// after-commit actions on success.
[[nodiscard]] NEOGRAPH_PROGRAM_API PostgresCommitResult commit_postgres_batch(
    PGconn* connection, std::span<const PostgresStageState* const> stages,
    const PostgresWriteOptions& options = {});

/// Stages `plan` (made on `stage`) and commits it as commit_postgres_stage does.
[[nodiscard]] NEOGRAPH_PROGRAM_API PostgresCommitResult apply_postgres_write_plan(
    PostgresStage& stage, const memory_v3::WritePlan& plan, const PostgresWriteOptions& options = {});

}  // namespace neograph::program::detail::postgres_v3

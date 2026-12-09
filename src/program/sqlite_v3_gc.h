#pragma once

#include "record_v3_stream.h"
#include "sqlite_v3_api.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_sql.h"

#include <neograph/program/transition_store.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <string_view>

struct sqlite3;

namespace neograph::program::detail::sqlite_v3 {

struct SqliteV3GcHooks {
    std::function<void(std::uint64_t)> after_fence_before_mark;
    std::function<void(std::uint64_t)> after_mark_before_sweep;
    std::set<record_v3::SegmentKey>    quarantined_segments;
    bool                               force_stale_epoch_on_sweep = false;
    std::function<bool(sqlite3*)>      live_v2_writer_check;
};

/// Executes the three-phase durable-fence v3 garbage collection protocol on `db` under `owner_scope`.
[[nodiscard]] NEOGRAPH_SQLITE_V3_API ProgramTransitionGcResult run_sqlite_v3_gc(
    sqlite3*                                         db,
    const std::shared_ptr<const SqliteV3Statements>& sql,
    const SqliteV3Codec&                             codec,
    std::string_view                                 owner_scope,
    const ProgramTransitionGcOptions&                options,
    const SqliteV3GcHooks&                           hooks             = {},
    bool*                                            out_mutated_state = nullptr);

}  // namespace neograph::program::detail::sqlite_v3

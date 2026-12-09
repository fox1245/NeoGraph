#pragma once

#include "postgres_v3_source.h"
#include "record_v3_stream.h"

#include <libpq-fe.h>
#include <neograph/api.h>
#include <neograph/program/transition_store.h>

#include <cstdint>
#include <functional>
#include <set>
#include <string_view>

namespace neograph::program::detail::postgres_v3 {

struct PostgresV3GcHooks {
    std::function<void(std::uint64_t)> after_fence_before_mark;
    std::function<void(std::uint64_t)> after_mark_before_sweep;
    std::set<record_v3::SegmentKey>    quarantined_segments;
    bool                               force_stale_epoch_on_sweep = false;
    std::function<bool(PGconn*)>       live_v2_writer_check;
};

/// Executes the three-phase durable-fence v3 garbage collection protocol on PostgreSQL under `owner_scope`.
[[nodiscard]] NEOGRAPH_PROGRAM_API ProgramTransitionGcResult run_postgres_v3_gc(
    PGconn*                           connection,
    PostgresV3Codec&                  codec,
    std::string_view                  owner_scope,
    const ProgramTransitionGcOptions& options,
    const PostgresV3GcHooks&          hooks             = {},
    bool                              use_pipeline      = true,
    bool*                             out_mutated_state = nullptr,
    const std::function<void()>&      on_mutated        = {});

}  // namespace neograph::program::detail::postgres_v3

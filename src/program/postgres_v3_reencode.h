#pragma once

#include "postgres_v3_source.h"

#include <libpq-fe.h>
#include <neograph/api.h>
#include <neograph/program/transition_store.h>

#include <functional>
#include <string_view>

namespace neograph::program::detail::postgres_v3 {

/// Optionally re-encodes finished pure-v2 runs, lineages, and closed child relations under `owner_scope`
/// into Format v3 segments on PostgreSQL and atomically deletes migrated v2 rows, leaving live/leased/seeded
/// streams intact.
[[nodiscard]] NEOGRAPH_PROGRAM_API ProgramTransitionLegacyReencodeResult run_postgres_v3_reencode(
    PGconn*                                  connection,
    const PostgresV3Codec&                   codec,
    const PostgresLayoutSource&              layout,
    std::string_view                         owner_scope,
    const ProgramTransitionLegacyReencodeOptions& options,
    bool*                                    out_mutated       = nullptr,
    const std::function<void()>&             on_unit_committed = {});

}  // namespace neograph::program::detail::postgres_v3

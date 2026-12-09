#pragma once

#include <neograph/program/transition_store.h>

#include "sqlite_v3_api.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_sql.h"

#include <functional>
#include <memory>
#include <string_view>

struct sqlite3;

namespace neograph::program::detail::sqlite_v3 {

/// Optionally re-encodes finished pure-v2 runs, lineages, and closed child relations under `owner_scope`
/// into Format v3 segments and atomically deletes migrated v2 rows, leaving live/leased/seeded streams intact.
[[nodiscard]] NEOGRAPH_SQLITE_V3_API ProgramTransitionLegacyReencodeResult run_sqlite_v3_reencode(
    sqlite3*                                         db,
    const std::shared_ptr<const SqliteV3Statements>& sql,
    const SqliteV3Codec&                             codec,
    const SqliteLayoutSource&                        layout,
    std::string_view                                 owner_scope,
    const ProgramTransitionLegacyReencodeOptions&        options,
    bool*                                            out_mutated       = nullptr,
    const std::function<void()>&                     on_unit_committed = {});

}  // namespace neograph::program::detail::sqlite_v3

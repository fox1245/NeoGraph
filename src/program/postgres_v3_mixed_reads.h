#pragma once

// Which layout of a PostgreSQL database holds a stream: the older tables (a head row) or the binary record layout (a
// ref). A store of the v3 write format reads each stream from the layout that holds it; a stream held in both is refused
// with PostgresV3ErrorReason::DualStreamLayout, except for the children of a parent, which are read from both layouts and
// merged.

#include <neograph/api.h>
#include <neograph/program/child_relation.h>

#include <libpq-fe.h>

#include <cstdint>
#include <string_view>
#include <vector>

namespace neograph::program::detail::postgres_v3 {

enum class PostgresStreamLayout : std::uint8_t {
    Absent,
    V2,
    V3,
    V3Seeded,
};

[[nodiscard]] constexpr bool is_v3_layout(PostgresStreamLayout layout) noexcept {
    return layout == PostgresStreamLayout::V3 || layout == PostgresStreamLayout::V3Seeded;
}

/// Whether the older layout and the binary layout hold a stream, read in one statement.
struct StreamPresence {
    bool v2         = false;
    bool v3         = false;
    bool v3_from_v2 = false;
};

[[nodiscard]] NEOGRAPH_PROGRAM_API StreamPresence run_stream_presence(PGconn* connection, std::string_view owner_scope,
                                                                      std::string_view run_id);
[[nodiscard]] NEOGRAPH_PROGRAM_API StreamPresence lineage_stream_presence(PGconn* connection, std::string_view owner_scope,
                                                                          std::string_view lineage_id);
[[nodiscard]] NEOGRAPH_PROGRAM_API StreamPresence relation_stream_presence(PGconn*          connection,
                                                                           std::string_view owner_scope,
                                                                           std::string_view parent_run_id);

/// The layout that holds a stream; V3Seeded when both do under an immutable `from_v2` ref, DualStreamLayout when both
/// do without `from_v2` or when a `from_v2` ref lacks its legacy head.
[[nodiscard]] NEOGRAPH_PROGRAM_API PostgresStreamLayout route_stream(const StreamPresence& presence);

/// The children of a parent from both layouts, one row per child (for unseeded streams, the binary layout's when its row
/// version is not below the older layout's; for v2-seeded streams, the binary layout's row version must advance strictly
/// past the older layout's row version), the open ones only when `open_only`, in the order of the older layout's listing
/// (ascending ordinal, then child run id).
[[nodiscard]] NEOGRAPH_PROGRAM_API std::vector<ProgramChildRelation> merge_child_relations(
    std::vector<ProgramChildRelation> older, std::vector<ProgramChildRelation> binary, bool open_only,
    bool is_seeded = false);

}  // namespace neograph::program::detail::postgres_v3

#include "postgres_v3_mixed_reads.h"

#include "postgres_pipeline.h"
#include "postgres_v3_error.h"

#include <postgres_v3_schema_generated.h>

#include <algorithm>
#include <array>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>

namespace neograph::program::detail::postgres_v3 {
namespace {

// The text form PostgreSQL gives a true boolean.
bool true_cell(PGresult* res, int column) {
    if (PQgetisnull(res, 0, column) != 0) {
        throw std::runtime_error("PostgreSQL v3 stream presence returned NULL");
    }
    return std::string_view(PQgetvalue(res, 0, column), static_cast<std::size_t>(PQgetlength(res, 0, column))) == "t";
}

StreamPresence presence(PGconn* connection, std::string_view sql, std::string_view owner_scope, std::string_view id) {
    const std::string                    owner(owner_scope);
    const std::string                    key(id);
    const std::array<detail::PgParam, 2> params{detail::PgParam::text(owner), detail::PgParam::text(key)};
    const auto                           res = detail::exec_params_formatted(connection, sql, params);
    if (!res || PQresultStatus(res.get()) != PGRES_TUPLES_OK) {
        const char* detail = res ? PQresultErrorMessage(res.get()) : PQerrorMessage(connection);
        throw std::runtime_error(std::string("PostgreSQL v3 stream presence failed: ") + (detail ? detail : ""));
    }
    if (PQntuples(res.get()) != 1 || PQnfields(res.get()) != 3) {
        throw std::runtime_error("PostgreSQL v3 stream presence returned an unexpected shape");
    }
    return StreamPresence{true_cell(res.get(), 0), true_cell(res.get(), 1), true_cell(res.get(), 2)};
}

}  // namespace

StreamPresence run_stream_presence(PGconn* connection, std::string_view owner_scope, std::string_view run_id) {
    return presence(connection, schema::kSelectRunStreamPresenceSql, owner_scope, run_id);
}

StreamPresence lineage_stream_presence(PGconn* connection, std::string_view owner_scope, std::string_view lineage_id) {
    return presence(connection, schema::kSelectLineageStreamPresenceSql, owner_scope, lineage_id);
}

StreamPresence relation_stream_presence(PGconn* connection, std::string_view owner_scope, std::string_view parent_run_id) {
    return presence(connection, schema::kSelectRelationStreamPresenceSql, owner_scope, parent_run_id);
}

PostgresStreamLayout route_stream(const StreamPresence& presence) {
    if (presence.v2 && presence.v3) {
        if (presence.v3_from_v2) return PostgresStreamLayout::V3Seeded;
        throw PostgresV3Error(PostgresV3ErrorReason::DualStreamLayout,
                              "PostgreSQL stream is held in both the older layout and the binary record layout");
    }
    if (presence.v3) {
        if (presence.v3_from_v2) {
            throw PostgresV3Error(PostgresV3ErrorReason::DualStreamLayout,
                                  "PostgreSQL v2-seeded v3 ref is missing its legacy head");
        }
        return PostgresStreamLayout::V3;
    }
    if (presence.v2) return PostgresStreamLayout::V2;
    return PostgresStreamLayout::Absent;
}

std::vector<ProgramChildRelation> merge_child_relations(std::vector<ProgramChildRelation> older,
                                                        std::vector<ProgramChildRelation> binary, bool open_only,
                                                        bool is_seeded) {
    std::map<std::string, ProgramChildRelation, std::less<>> merged;
    for (ProgramChildRelation& row : older) {
        std::string key = row.child_run_id();
        merged.insert_or_assign(std::move(key), std::move(row));
    }
    for (ProgramChildRelation& row : binary) {
        const auto found = merged.find(row.child_run_id());
        if (found != merged.end() && is_seeded && row.row_version() <= found->second.row_version()) {
            throw std::invalid_argument(
                "Stored seeded v3 child relation row version did not advance past legacy v2 row");
        }
        if (found == merged.end() || row.row_version() >= found->second.row_version()) {
            std::string key = row.child_run_id();
            merged.insert_or_assign(std::move(key), std::move(row));
        }
    }
    std::vector<ProgramChildRelation> out;
    out.reserve(merged.size());
    for (auto& [child, row] : merged) {
        if (open_only && !row.is_open()) continue;
        out.push_back(std::move(row));
    }
    std::sort(out.begin(), out.end(), [](const ProgramChildRelation& a, const ProgramChildRelation& b) {
        return a.ordinal() != b.ordinal() ? a.ordinal() < b.ordinal() : a.child_run_id() < b.child_run_id();
    });
    return out;
}

}  // namespace neograph::program::detail::postgres_v3

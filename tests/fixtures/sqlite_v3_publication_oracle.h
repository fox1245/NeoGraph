// The serial oracle of SQLiteProgramTransitionStore's publications at write format 3: the same calls made one by one
// on a second store, and what to compare (each answer with its typed reason, every stored row, the kept frames).
#pragma once

#include "sqlite_v3_reads_helper.h"

#include "memory_v3_codec.h"
#include "memory_v3_reads.h"
#include "record_v3_error.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_store_shadow.h"

#include <neograph/program/sqlite_transition_store.h>
#include <neograph/program/transition_store.h>

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <cstdint>
#include <exception>
#include <functional>
#include <string>
#include <tuple>
#include <typeinfo>
#include <utility>
#include <vector>

namespace neograph::program::sqlite_v3_oracle {

inline sqlite3* db_of(const SQLiteProgramTransitionStore& store) {
    return detail::SqliteStoreShadowAccess::database_handle(store);
}

inline std::string layout_of(const SQLiteProgramTransitionStore& store) {
    return detail::sqlite_v3::test_reads_helper::describe_sqlite_v3_layout(db_of(store));
}

// A kept frame: its stream, its head (sequence and id), the head's profile and index in its frame, and the digests of
// the frame's segments.
using KeptRow = std::tuple<int, std::uint64_t, std::uint64_t, std::string, std::uint64_t, std::uint64_t,
                           std::vector<std::pair<std::uint64_t, std::string>>>;
inline std::vector<KeptRow> kept_of(const SQLiteProgramTransitionStore& store) {
    std::vector<KeptRow> out;
    for (const auto& kept : detail::SqliteStoreShadowAccess::kept_streams(store)) {
        std::vector<std::pair<std::uint64_t, std::string>> digests;
        for (const auto& digest : kept.frame_digests) digests.emplace_back(digest.sequence, digest.digest);
        out.emplace_back(static_cast<int>(kept.stream.kind), kept.stream.subject, kept.head_sequence, kept.head_id,
                         kept.profile_id, kept.index_in_frame, std::move(digests));
    }
    return out;
}

// Every row of a table of the store's file, each column as SQLite returns it (integers, text, blobs in hex, nulls).
inline std::vector<std::string> rows_of(sqlite3* db, const std::string& table) {
    std::vector<std::string> out;
    sqlite3_stmt*            statement = nullptr;
    const std::string        sql       = "SELECT * FROM main." + table + " ORDER BY 1;";
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr) != SQLITE_OK) {
        ADD_FAILURE() << "cannot read " << table << ": " << sqlite3_errmsg(db);
        return out;
    }
    while (sqlite3_step(statement) == SQLITE_ROW) {
        std::string row;
        for (int column = 0; column < sqlite3_column_count(statement); ++column) {
            row += column == 0 ? "" : " | ";
            switch (sqlite3_column_type(statement, column)) {
                case SQLITE_NULL: row += "null"; break;
                case SQLITE_INTEGER: row += std::to_string(sqlite3_column_int64(statement, column)); break;
                case SQLITE_BLOB: {
                    const auto* bytes = static_cast<const unsigned char*>(sqlite3_column_blob(statement, column));
                    static constexpr char kHex[] = "0123456789abcdef";
                    for (int i = 0; i < sqlite3_column_bytes(statement, column); ++i) {
                        row += kHex[bytes[i] >> 4];
                        row += kHex[bytes[i] & 0x0f];
                    }
                    break;
                }
                default: row += reinterpret_cast<const char*>(sqlite3_column_text(statement, column)); break;
            }
        }
        out.push_back(std::move(row));
    }
    sqlite3_finalize(statement);
    return out;
}

// The two tables the layout description does not read: the store header (its write format) and the codec profiles.
inline std::vector<std::string> header_and_profiles_of(const SQLiteProgramTransitionStore& store) {
    auto rows = rows_of(db_of(store), "store_header");
    for (auto& row : rows_of(db_of(store), "codec_profile")) rows.push_back("profile " + row);
    return rows;
}

// What a member was answered: its verdict, or the dynamic type of its error.
inline std::string kind_of(const ProgramPublicationMemberResult& member) {
    if (!member.error) return "verdict " + std::to_string(static_cast<int>(member.result));
    try {
        std::rethrow_exception(member.error);
    } catch (const std::exception& error) {
        return std::string("error ") + typeid(error).name();
    } catch (...) {
        return "error of no std::exception type";
    }
}

// What a member was answered: its verdict, or its error's type and the typed reason or code the error carries (the stage
// verdict's kind for a stage refusal), so that a member refused for another reason than one by one is a difference.
inline std::string answer_of(const ProgramPublicationMemberResult& member) {
    namespace sv3 = detail::sqlite_v3;
    namespace mv3 = detail::memory_v3;
    namespace rv3 = detail::record_v3;
    if (!member.error) return kind_of(member);
    const auto with = [&](auto reason) { return kind_of(member) + " reason " + std::to_string(static_cast<int>(reason)); };
    try {
        std::rethrow_exception(member.error);
    } catch (const sv3::SqliteStageRefused& error) {
        return with(error.verdict().kind);
    } catch (const sv3::SqliteV3Error& error) {
        return with(error.reason());
    } catch (const mv3::WriteRefused& error) {
        return with(error.reason());
    } catch (const mv3::StoredSegmentCorrupt& error) {
        return with(error.reason());
    } catch (const mv3::HistoryCorrupt& error) {
        return with(error.reason());
    } catch (const rv3::RecordV3Error& error) {
        return with(error.code());
    } catch (...) {
        return kind_of(member);
    }
}

inline std::vector<std::string> answers_of(const std::vector<ProgramPublicationMemberResult>& members) {
    std::vector<std::string> out;
    for (const auto& member : members) out.push_back(answer_of(member));
    return out;
}

// The serial oracle: the calls made one by one, in the order given. `before` runs before call i.
inline std::vector<ProgramPublicationMemberResult> serial_results(SQLiteProgramTransitionStore&           store,
                                                                  std::vector<ProgramPublicationCall>     calls,
                                                                  const std::function<void(std::size_t)>& before = {}) {
    std::vector<ProgramPublicationMemberResult> out(calls.size());
    for (std::size_t i = 0; i < calls.size(); ++i) {
        auto& call = calls[i];
        if (before) before(i);
        try {
            out[i].result = (call.expected_lease || call.next_lease)
                ? store.compare_publish_execution_sync(call.owner_scope, call.expected_journal_head,
                                                       call.expected_fence, std::move(call.publication),
                                                       std::move(call.expected_lease), std::move(call.next_lease))
                : store.compare_publish_sync(call.owner_scope, call.expected_journal_head, call.expected_fence,
                                             std::move(call.publication));
        } catch (...) {
            out[i].error = std::current_exception();
        }
    }
    return out;
}

}  // namespace neograph::program::sqlite_v3_oracle

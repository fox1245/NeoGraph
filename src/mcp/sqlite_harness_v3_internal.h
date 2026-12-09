#pragma once

#include <neograph/api.h>
#include <neograph/mcp/sqlite_harness_store.h>

#include "memory_v3_layout.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_sql.h"
#include "sqlite_v3_writer.h"

#include <functional>
#include <memory>
#include <string_view>

struct sqlite3;

namespace neograph::program::detail::sqlite_v3 {
struct SqliteV3GcHooks;
}  // namespace neograph::program::detail::sqlite_v3

namespace neograph::mcp::detail {

inline constexpr std::string_view kHarnessSqliteV3TablePrefix = "neograph_harness_v3_";
inline constexpr std::string_view kHarnessOlderBinaryGuardTriggerPrefix =
    "neograph_harness_guard_v2_";

struct NEOGRAPH_API SqliteHarnessV3Access {
    [[nodiscard]] static std::shared_ptr<const program::detail::sqlite_v3::SqliteV3Statements>
    statements();
    [[nodiscard]] static program::detail::sqlite_v3::SqliteV3Codec& v3_codec(
        SqliteHarnessRecordStore& store);
    [[nodiscard]] static const program::detail::sqlite_v3::SqliteV3Codec& v3_codec(
        const SqliteHarnessRecordStore& store);
    [[nodiscard]] static std::int64_t write_format(const SqliteHarnessRecordStore& store);
    [[nodiscard]] static bool         store_header_is_v3(const SqliteHarnessRecordStore& store);
    static void               register_writer_generation(sqlite3* db);
#ifdef NEOGRAPH_TESTING
    using OpenPragmaHook = std::function<void(sqlite3*)>;
    static void set_next_open_pragma_hook(std::string_view database_path, OpenPragmaHook hook);
    static void clear_open_hooks(std::string_view database_path) noexcept;

    [[nodiscard]] static program::detail::sqlite_v3::SqliteCommitResult
    apply_v3_write_plan_for_testing(SqliteHarnessRecordStore&                    store,
                                    program::detail::sqlite_v3::SqliteStage&     stage,
                                    const program::detail::memory_v3::WritePlan& plan,
                                    bool raise_store_write_format = false);

    [[nodiscard]] static program::ProgramTransitionGcResult collect_garbage_with_hooks(
        SqliteHarnessRecordStore&                         store,
        std::string_view                                  owner_scope,
        const program::ProgramTransitionGcOptions&        options,
        const program::detail::sqlite_v3::SqliteV3GcHooks& hooks);
#endif
};

}  // namespace neograph::mcp::detail

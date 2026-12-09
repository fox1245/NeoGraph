// The SQLite-backed Program and checkpoint stores for the WebAssembly module.
//
// Each store set opens SqliteCheckpointStore, SQLiteProgramTransitionStore, SQLiteProgramStore, and
// SQLiteProgramCoreToolGrantStore against one SQLite database path (either a file under the configured NODEFS mount
// point or the configured in-memory path), paired with InMemoryTaskGraphFragmentStore and InMemoryModuleStore so the
// JavaScript store contract's five members are complete. Only one store set per database file path may be open in a
// module instance at a time.
#pragma once

#include <neograph/graph/sqlite_checkpoint.h>
#include <neograph/program/module.h>
#include <neograph/program/sqlite_core_tool_grant_store.h>
#include <neograph/program/sqlite_store.h>
#include <neograph/program/sqlite_transition_store.h>
#include <neograph/program/task_graph_fragment.h>

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::wasm {

struct SqliteStoreSet {
    std::string                                               db_path;
    std::string                                               host_key;
    bool                                                      is_memory = false;
    std::shared_ptr<graph::SqliteCheckpointStore>             checkpoints;
    std::shared_ptr<program::SQLiteProgramTransitionStore>    transitions;
    std::shared_ptr<program::SQLiteProgramStore>              programs;
    std::shared_ptr<program::SQLiteProgramCoreToolGrantStore> grants;
    std::shared_ptr<program::InMemoryTaskGraphFragmentStore>  fragments;
    std::shared_ptr<program::InMemoryModuleStore>             modules;
    std::vector<std::function<void()>>                        on_close;
};

/// Returns the build-configured SQLite defaults (from wasm/sqlite_config.json) as JSON text.
std::string sqlite_store_config_json();

/// Opens a new SQLite store set from `options_json` (`{"db_path", "host_key", "journal_mode"}`) and returns its id.
int create_sqlite_stores(std::string_view options_json);

/// Closes and drops a SQLite store set, releasing its database connections and path reservation.
void release_sqlite_stores(int set);

/// Returns the store set for `set`, or null.
SqliteStoreSet* find_sqlite_stores(int set);

/// Executes `member.method(arguments)` on the SQLite store set and returns the JSON-encoded result.
std::string call_sqlite_store(SqliteStoreSet& set, std::string_view member, std::string_view method,
                              std::string_view arguments);

}  // namespace neograph::wasm

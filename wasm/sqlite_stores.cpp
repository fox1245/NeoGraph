// The SQLite-backed Program and checkpoint stores, reachable from JavaScript.
//
// ng_sqlite_create opens a set of SQLite stores (checkpoints, transitions, programs, grants) against one SQLite
// database path (a file under the configured NODEFS mount point or the configured in-memory path), paired with
// in-memory fragment and module stores so the five-member JavaScript store contract is satisfied. ng_sqlite_call
// dispatches operations through the same codecs as memory_stores.cpp.
#include "sqlite_stores.h"

#include "memory_stores.h"

#include <neograph/json.h>

#include <emscripten.h>

#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

#ifndef NEOGRAPH_WASM_SQLITE_MOUNT_ROOT
#error "NEOGRAPH_WASM_SQLITE_MOUNT_ROOT must be provided from wasm/sqlite_config.json"
#endif
#ifndef NEOGRAPH_WASM_SQLITE_DB_FILENAME
#error "NEOGRAPH_WASM_SQLITE_DB_FILENAME must be provided from wasm/sqlite_config.json"
#endif
#ifndef NEOGRAPH_WASM_SQLITE_MEMORY_PATH
#error "NEOGRAPH_WASM_SQLITE_MEMORY_PATH must be provided from wasm/sqlite_config.json"
#endif
#ifndef NEOGRAPH_WASM_SQLITE_DEFAULT_JOURNAL_MODE
#error "NEOGRAPH_WASM_SQLITE_DEFAULT_JOURNAL_MODE must be provided from wasm/sqlite_config.json"
#endif

namespace neograph::wasm {
namespace {

EM_JS(void, ng_js_sqlite_mount_released, (int set_id), {
    if (typeof Module !== 'undefined' && Module.ngSqliteMountReleased) {
        Module.ngSqliteMountReleased(set_id);
    }
});

std::map<int, std::unique_ptr<SqliteStoreSet>>& sets() {
    static auto* table = new std::map<int, std::unique_ptr<SqliteStoreSet>>;
    return *table;
}

std::set<std::string>& active_paths() {
    static auto* paths = new std::set<std::string>;
    return *paths;
}

struct SqliteStoreStorage {
    int                                                       set_id        = 0;
    std::string                                               db_path;
    std::string                                               host_key;
    bool                                                      is_memory     = false;
    bool                                                      path_reserved = false;
    std::unique_ptr<graph::SqliteCheckpointStore>             checkpoints;
    std::unique_ptr<program::SQLiteProgramTransitionStore>    transitions;
    std::unique_ptr<program::SQLiteProgramStore>              programs;
    std::unique_ptr<program::SQLiteProgramCoreToolGrantStore> grants;
    std::unique_ptr<program::InMemoryTaskGraphFragmentStore>  fragments;
    std::unique_ptr<program::InMemoryModuleStore>             modules;

    ~SqliteStoreStorage() {
        // Close all SQLite connections before unmounting NODEFS and releasing active_paths().
        modules.reset();
        fragments.reset();
        grants.reset();
        programs.reset();
        transitions.reset();
        checkpoints.reset();

        if (!is_memory && path_reserved) {
            active_paths().erase(db_path);
            if (!host_key.empty()) active_paths().erase(host_key);
        }
        if (set_id != 0) {
            ng_js_sqlite_mount_released(set_id);
        }
    }
};

bool parse_journal_mode_wal(std::string_view mode_str) {
    if (mode_str == "rollback" || mode_str == "DELETE" || mode_str == "delete") return false;
    if (mode_str == "wal" || mode_str == "WAL") return true;
    throw std::invalid_argument("unsupported SQLite journalMode '" + std::string(mode_str) +
                                "'; expected 'rollback' or 'wal'");
}

}  // namespace

std::string sqlite_store_config_json() {
    json cfg = json::object();
    cfg["mount_root"]           = json(std::string(NEOGRAPH_WASM_SQLITE_MOUNT_ROOT));
    cfg["database_filename"]    = json(std::string(NEOGRAPH_WASM_SQLITE_DB_FILENAME));
    cfg["memory_path"]          = json(std::string(NEOGRAPH_WASM_SQLITE_MEMORY_PATH));
    cfg["default_journal_mode"] = json(std::string(NEOGRAPH_WASM_SQLITE_DEFAULT_JOURNAL_MODE));
    return cfg.dump();
}

int create_sqlite_stores(std::string_view options_json) {
    json opts = options_json.empty() ? json::object() : json::parse(options_json);
    if (!opts.is_object()) throw std::invalid_argument("sqliteStores options must be a JSON object");

    std::string db_path = NEOGRAPH_WASM_SQLITE_MEMORY_PATH;
    if (opts.contains("db_path") && !opts["db_path"].is_null()) {
        if (!opts["db_path"].is_string()) throw std::invalid_argument("sqliteStores db_path must be a string");
        db_path = opts["db_path"].get<std::string>();
    }
    if (db_path.empty()) throw std::invalid_argument("sqliteStores db_path must not be empty");

    std::string host_key;
    if (opts.contains("host_key") && !opts["host_key"].is_null()) {
        if (!opts["host_key"].is_string()) throw std::invalid_argument("sqliteStores host_key must be a string");
        host_key = opts["host_key"].get<std::string>();
    }

    std::string journal_mode_str = NEOGRAPH_WASM_SQLITE_DEFAULT_JOURNAL_MODE;
    if (opts.contains("journal_mode") && !opts["journal_mode"].is_null()) {
        if (!opts["journal_mode"].is_string())
            throw std::invalid_argument("sqliteStores journalMode must be a string");
        journal_mode_str = opts["journal_mode"].get<std::string>();
    }
    const bool use_wal = parse_journal_mode_wal(journal_mode_str);

    const bool is_memory = (db_path == std::string_view(NEOGRAPH_WASM_SQLITE_MEMORY_PATH));
    if (!is_memory) {
        if (active_paths().count(db_path) != 0 ||
            (!host_key.empty() && active_paths().count(host_key) != 0)) {
            const std::string& reported = !host_key.empty() ? host_key : db_path;
            throw std::invalid_argument(
                "SQLite database path is already open in this module instance: " + reported);
        }
    }

    graph::SqliteCheckpointStore::Options cp_opts;
    cp_opts.journal_mode = use_wal ? graph::SqliteCheckpointStore::JournalMode::Wal
                                   : graph::SqliteCheckpointStore::JournalMode::Rollback;

    program::SQLiteProgramTransitionStore::Options tr_opts;
    tr_opts.journal_mode = use_wal ? program::SQLiteProgramTransitionStore::JournalMode::Wal
                                   : program::SQLiteProgramTransitionStore::JournalMode::Rollback;

    program::SQLiteProgramStore::Options pr_opts;
    pr_opts.journal_mode = use_wal ? program::SQLiteProgramStore::JournalMode::Wal
                                   : program::SQLiteProgramStore::JournalMode::Rollback;

    program::SQLiteProgramCoreToolGrantStore::Options gr_opts;
    gr_opts.journal_mode = use_wal ? program::SQLiteProgramCoreToolGrantStore::JournalMode::Wal
                                   : program::SQLiteProgramCoreToolGrantStore::JournalMode::Rollback;

    auto storage         = std::make_shared<SqliteStoreStorage>();
    storage->db_path     = db_path;
    storage->host_key    = host_key;
    storage->is_memory   = is_memory;
    storage->checkpoints = std::make_unique<graph::SqliteCheckpointStore>(db_path, cp_opts);
    storage->transitions = std::make_unique<program::SQLiteProgramTransitionStore>(db_path, tr_opts);
    storage->programs    = std::make_unique<program::SQLiteProgramStore>(db_path, pr_opts);
    storage->grants      = std::make_unique<program::SQLiteProgramCoreToolGrantStore>(db_path, gr_opts);
    storage->fragments   = std::make_unique<program::InMemoryTaskGraphFragmentStore>();
    storage->modules     = std::make_unique<program::InMemoryModuleStore>();

    static int last = 0;
    const int set_id = ++last;
    storage->set_id  = set_id;

    auto set         = std::make_unique<SqliteStoreSet>();
    set->db_path     = db_path;
    set->host_key    = host_key;
    set->is_memory   = is_memory;
    set->checkpoints = std::shared_ptr<graph::SqliteCheckpointStore>(storage, storage->checkpoints.get());
    set->transitions = std::shared_ptr<program::SQLiteProgramTransitionStore>(storage, storage->transitions.get());
    set->programs    = std::shared_ptr<program::SQLiteProgramStore>(storage, storage->programs.get());
    set->grants      = std::shared_ptr<program::SQLiteProgramCoreToolGrantStore>(storage, storage->grants.get());
    set->fragments   = std::shared_ptr<program::InMemoryTaskGraphFragmentStore>(storage, storage->fragments.get());
    set->modules     = std::shared_ptr<program::InMemoryModuleStore>(storage, storage->modules.get());

    if (!is_memory) {
        active_paths().insert(db_path);
        if (!host_key.empty()) active_paths().insert(host_key);
        storage->path_reserved = true;
    }

    sets().emplace(set_id, std::move(set));
    return set_id;
}

void release_sqlite_stores(int set_id) {
    const auto found = sets().find(set_id);
    if (found == sets().end()) return;
    auto entry = std::move(found->second);
    sets().erase(found);

    auto callbacks = std::move(entry->on_close);
    entry->on_close.clear();
    for (auto it = callbacks.rbegin(); it != callbacks.rend(); ++it) {
        if (*it) (*it)();
    }

    entry->checkpoints.reset();
    entry->transitions.reset();
    entry->programs.reset();
    entry->grants.reset();
    entry->fragments.reset();
    entry->modules.reset();
}

SqliteStoreSet* find_sqlite_stores(int set_id) {
    const auto found = sets().find(set_id);
    return found == sets().end() ? nullptr : found->second.get();
}

std::string call_sqlite_store(SqliteStoreSet& set, std::string_view member, std::string_view method,
                              std::string_view arguments) {
    return call_sync_store({*set.transitions, *set.programs, *set.grants, *set.fragments, *set.modules}, member, method,
                           arguments);
}

}  // namespace neograph::wasm

namespace {

std::string& sqlite_reply() {
    static auto* text = new std::string;
    return *text;
}

std::string sqlite_kind_of(const std::exception& error) {
    if (dynamic_cast<const std::invalid_argument*>(&error)) return "invalid_argument";
    if (dynamic_cast<const std::out_of_range*>(&error)) return "out_of_range";
    if (dynamic_cast<const std::domain_error*>(&error)) return "domain_error";
    if (dynamic_cast<const std::length_error*>(&error)) return "length_error";
    if (dynamic_cast<const std::logic_error*>(&error)) return "logic_error";
    return "runtime_error";
}

void sqlite_fail(const std::string& kind, const std::string& message) {
    neograph::json out = neograph::json::object();
    out["kind"]        = neograph::json(kind);
    out["message"]     = neograph::json(message);
    sqlite_reply()     = out.dump();
}

}  // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE const char* ng_sqlite_config() {
    sqlite_reply() = neograph::wasm::sqlite_store_config_json();
    return sqlite_reply().c_str();
}

EMSCRIPTEN_KEEPALIVE int ng_sqlite_create(const char* options_json) {
    try {
        return neograph::wasm::create_sqlite_stores(options_json ? options_json : "");
    } catch (const std::exception& error) {
        sqlite_fail(sqlite_kind_of(error), error.what());
    } catch (...) {
        sqlite_fail("runtime_error", "unknown failure");
    }
    return 0;
}

EMSCRIPTEN_KEEPALIVE void ng_sqlite_release(int set) { neograph::wasm::release_sqlite_stores(set); }

EMSCRIPTEN_KEEPALIVE int ng_sqlite_call(int set, const char* member, const char* method, const char* arguments) {
    try {
        auto* stores = neograph::wasm::find_sqlite_stores(set);
        if (!stores) throw std::invalid_argument("no SQLite stores under id " + std::to_string(set));
        sqlite_reply() = neograph::wasm::call_sqlite_store(*stores, member, method, arguments);
        return 0;
    } catch (const std::exception& error) {
        sqlite_fail(sqlite_kind_of(error), error.what());
    } catch (...) {
        sqlite_fail("runtime_error", "unknown failure");
    }
    return 1;
}

EMSCRIPTEN_KEEPALIVE int ng_sqlite_methods(const char* member) {
    try {
        sqlite_reply() = neograph::wasm::memory_store_methods(member);
        return 0;
    } catch (const std::exception& error) {
        sqlite_fail(sqlite_kind_of(error), error.what());
    }
    return 1;
}

EMSCRIPTEN_KEEPALIVE const char* ng_sqlite_reply() { return sqlite_reply().c_str(); }

}  // extern "C"

#pragma once

// The checkpoint stores an engine contract suite runs on. The in-memory store
// is the reference; SQLite runs on the real clock (with its commit queue, the
// default, and without it: every case of a suite runs on both, so the stored
// rows and the answers with the queue are checked against those without it)
// and on a coarse clock that gives every save one timestamp (a subclass, which
// keeps the calls of the base class: no queue); PostgreSQL runs on the coarse clock when
// NEOGRAPH_TEST_POSTGRES_URL names a database. Those cases drop the checkpoint
// tables, so CMake runs them under the postgres_test_db resource lock.
//
// The store-level cases of neograph_linear_history_tests, and the cases of
// neograph_checkpoint_blob_variants_tests that do not read the database
// directly, are the conformance cases of a checkpoint store: a checkpoint reads
// back as it was saved, whatever else its thread holds (see "Contract for a
// store that keeps channel values apart from the row" in
// include/neograph/graph/checkpoint.h). A new backend runs them by being added
// here: a value of Backend and its name, backends() (when it can be built),
// backend_available(), reset_backend() and open_backend(). For such a backend
// the cases check what each checkpoint reads back; how many values it keeps is
// checked only for the stores whose count blob_count_of() in
// test_checkpoint_blob_variants.cpp reads. A backend that
// shares one server between tests also needs its tests to hold a resource
// lock, as neograph_discover_backend_tests in tests/CMakeLists.txt does for the
// names that start with "Postgres".

#include "coarse_clock_store.h"

#include <neograph/graph/checkpoint.h>
#include <neograph/graph/sqlite_checkpoint.h>
#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
#include <neograph/graph/postgres_checkpoint.h>
#endif

#include <cstdlib>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

namespace neograph::graph::test_support {

enum class Backend { InMemory, Sqlite, SqliteWithoutCommitQueue, SqliteCoarseClock, PostgresCoarseClock };

inline const char* backend_name(Backend backend) {
    switch (backend) {
    case Backend::InMemory: return "InMemory";
    case Backend::Sqlite: return "Sqlite";
    case Backend::SqliteWithoutCommitQueue: return "SqliteWithoutCommitQueue";
    case Backend::SqliteCoarseClock: return "SqliteCoarseClock";
    case Backend::PostgresCoarseClock: return "PostgresCoarseClock";
    }
    return "Unknown";
}

// Names the parameter in test listings instead of its bytes.
inline void PrintTo(Backend backend, std::ostream* out) { *out << backend_name(backend); }

inline std::vector<Backend> backends() {
    std::vector<Backend> out{Backend::InMemory, Backend::Sqlite, Backend::SqliteWithoutCommitQueue,
                             Backend::SqliteCoarseClock};
#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
    out.push_back(Backend::PostgresCoarseClock);
#endif
    return out;
}

inline const char* postgres_test_url() {
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    return url && *url ? url : nullptr;
}

// Whether the backend can run here; a PostgreSQL case needs a database.
inline bool backend_available(Backend backend) {
    return backend != Backend::PostgresCoarseClock || postgres_test_url() != nullptr;
}

// Empties a database backend's checkpoint tables.
inline void reset_backend(Backend backend) {
#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
    if (backend == Backend::PostgresCoarseClock && postgres_test_url())
        PostgresCheckpointStore(postgres_test_url(), 1).drop_schema();
#else
    (void)backend;
#endif
}

// Opens the backend. SQLite opens `sqlite_file`; another call with the same
// file or database is a second store over the same data, as after a restart.
inline std::shared_ptr<CheckpointStore> open_backend(Backend backend,
                                                     const std::string& sqlite_file) {
    switch (backend) {
    case Backend::InMemory: return std::make_shared<InMemoryCheckpointStore>();
    case Backend::Sqlite: return std::make_shared<SqliteCheckpointStore>(sqlite_file);
    case Backend::SqliteWithoutCommitQueue:
        return std::make_shared<SqliteCheckpointStore>(sqlite_file, SqliteCheckpointStore::CommitQueueOptions::off());
    case Backend::SqliteCoarseClock:
        return std::make_shared<CoarseClockStore<SqliteCheckpointStore>>(sqlite_file);
    case Backend::PostgresCoarseClock:
#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
        return std::make_shared<CoarseClockStore<PostgresCheckpointStore>>(
            std::string(postgres_test_url()));
#else
        break;
#endif
    }
    return nullptr;
}

}  // namespace neograph::graph::test_support

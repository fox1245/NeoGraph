// A channel value belongs to the checkpoint that saved it.
//
// The stores keep channel values apart from the checkpoint row, under
// (thread, channel, version), so that a value that does not change is stored
// once. A second line of history in a thread (a run without resume_if_exists,
// a resume of an older checkpoint) counts the versions of its channels from the
// checkpoint it continues, so it reaches a (channel, version) that the first
// line has used with another value.
//
// This file pins what the stores do for a thread whose history is one line, and
// how they read data that is already stored:
//   - the rows a thread that only grows writes, column for column (but for the
//     clock), and the statements each of its saves runs;
//   - a database file written before the stores could hold a second value at
//     one (thread, channel, version) reads as it was saved;
//   - how a reader treats a stored shape whose schema string it does not know.

#include "../src/core/canonical_json.h"
#include "../src/core/checkpoint_blob_variants.h"
#include "../src/core/json_tree.h"
#include "allocation_family.h"
#include "fixtures/checkpoint_backends.h"
#include "fixtures/unique_temp_dir.h"

#include <neograph/async/run_sync.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/loader.h>
#include <neograph/graph/node.h>
#include <neograph/graph/sqlite_checkpoint.h>
#include <neograph/graph/state.h>
#include <neograph/provider_outcome_codec.h>
#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
#include <neograph/graph/postgres_checkpoint.h>
#include <libpq-fe.h>
#endif

#include <sqlite3.h>
#include "../src/core/json_builder.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace neograph;
using namespace neograph::graph;
using test_support::Backend;

#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
namespace neograph::graph::test_access {
// The statements every PostgreSQL store of this process has sent.
class PostgresCheckpointStoreTestAccess {
public:
    static std::uint64_t statements_sent() { return PostgresCheckpointStore::statements_sent_for_test(); }
};
}  // namespace neograph::graph::test_access
#endif

namespace {

// ── Checkpoints ─────────────────────────────────────────────────────────────

struct Chan {
    std::string   name;
    json          value;
    std::uint64_t version;
    bool          has_value = true;  // false: a channel that has a version and no value
};

// A checkpoint shaped as the engine serialises a state: channels with a value and
// a version, and the counter of the state.
Checkpoint make_cp(const std::string& thread, const std::string& id, const std::string& parent,
                   std::int64_t step, const std::vector<Chan>& channels) {
    Checkpoint cp;
    cp.id              = id;
    cp.thread_id       = thread;
    cp.parent_id       = parent;
    cp.current_node    = "n";
    cp.next_nodes      = {"n"};
    cp.interrupt_phase = CheckpointPhase::Completed;
    cp.step            = step;
    cp.timestamp       = 1000 + step;
    cp.metadata        = json{{"source", "test"}};
    json          object = json::object();
    std::uint64_t top    = 0;
    for (const auto& channel : channels) {
        json entry = json::object();
        if (channel.has_value) entry["value"] = channel.value;
        entry["version"]     = channel.version;
        object[channel.name] = entry;
        top                  = std::max(top, channel.version);
    }
    cp.channel_values = json{{"channels", object}, {"global_version", top}};
    return cp;
}

// A checkpoint with one channel, x.
Checkpoint cp_x(const std::string& thread, const std::string& id, const std::string& parent,
                const std::string& value, std::uint64_t version) {
    return make_cp(thread, id, parent, 0, {{"x", value, version}});
}

std::string x_of(const Checkpoint& cp) {
    return cp.channel_values["channels"]["x"]["value"].get<std::string>();
}

// A thread that only grows: four checkpoints, each continuing the one before. A
// channel that is not written keeps its version, so most values are shared.
std::vector<Checkpoint> linear_history() {
    const json config = json{{"model", "m"}, {"options", json::array({1, 2, 3})}};
    return {
        make_cp("lin", "lin-1", "", 0,
                {{"a", "alpha", 1}, {"cfg", config, 2}, {"n", 1.5, 3}}),
        make_cp("lin", "lin-2", "lin-1", 1,
                {{"a", "alpha", 1}, {"cfg", config, 2}, {"n", 2, 4}, {"log", json::array({"x"}), 5}}),
        make_cp("lin", "lin-3", "lin-2", 2,
                {{"a", "alpha", 1}, {"cfg", config, 2}, {"n", 3, 6}, {"log", json::array({"x", "y"}), 7},
                 {"bare", json(), 8, false}}),
        make_cp("lin", "lin-4", "lin-3", 3,
                {{"a", "beta", 9}, {"cfg", config, 2}, {"n", 3, 6}, {"log", json::array({"x", "y"}), 7},
                 {"bare", json(), 8, false}}),
    };
}

// The values that linear_history() stores: a, cfg, n twice more, log twice, a again.
constexpr std::size_t kLinearHistoryBlobs = 8;

// Whether a loaded checkpoint holds the channels of the checkpoint that was saved.
void expect_same_channels(const Checkpoint& got, const Checkpoint& want) {
    EXPECT_EQ(got.id, want.id);
    EXPECT_EQ(got.parent_id, want.parent_id);
    const auto want_channels = want.channel_values["channels"];
    const auto got_channels  = got.channel_values["channels"];
    for (const auto& [name, channel] : want_channels.items()) {
        ASSERT_TRUE(got_channels.contains(name)) << want.id << " lost channel " << name;
        EXPECT_EQ(got_channels[name]["version"], channel["version"]) << want.id << "/" << name;
        if (channel.contains("value"))
            EXPECT_EQ(got_channels[name]["value"], channel["value"]) << want.id << "/" << name;
    }
    EXPECT_EQ(got_channels.size(), want_channels.size()) << want.id;
    EXPECT_EQ(got.channel_values["global_version"], want.channel_values["global_version"]) << want.id;
}

// ── Raw access to the databases ────────────────────────────────────────────

class RawSqlite {
public:
    explicit RawSqlite(const std::string& path) {
        if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK) {
            const std::string message = db_ ? sqlite3_errmsg(db_) : "out of memory";
            sqlite3_close(db_);
            throw std::runtime_error("sqlite3_open: " + message);
        }
        sqlite3_busy_timeout(db_, 5000);
    }
    ~RawSqlite() { sqlite3_close(db_); }
    RawSqlite(const RawSqlite&)            = delete;
    RawSqlite& operator=(const RawSqlite&) = delete;

    void exec(const std::string& sql) {
        char* error = nullptr;
        if (sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
            const std::string message = error ? error : "sqlite3_exec failed";
            sqlite3_free(error);
            throw std::runtime_error(message + ": " + sql);
        }
    }

    // The rows of a query as text: the columns of a row joined by '|', a row per line.
    std::string rows(const std::string& sql) {
        sqlite3_stmt* statement = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &statement, nullptr) != SQLITE_OK)
            throw std::runtime_error(std::string(sqlite3_errmsg(db_)) + ": " + sql);
        std::string out;
        int         status;
        while ((status = sqlite3_step(statement)) == SQLITE_ROW) {
            for (int column = 0; column < sqlite3_column_count(statement); ++column) {
                if (column != 0) out += '|';
                if (sqlite3_column_type(statement, column) == SQLITE_NULL) {
                    out += "NULL";
                } else {
                    out += reinterpret_cast<const char*>(sqlite3_column_text(statement, column));
                }
            }
            out += '\n';
        }
        const std::string failure = status == SQLITE_DONE ? "" : sqlite3_errmsg(db_);
        sqlite3_finalize(statement);
        if (!failure.empty()) throw std::runtime_error(failure + ": " + sql);
        return out;
    }

private:
    sqlite3* db_ = nullptr;
};

// The columns of the checkpoint rows, but for the clock, and the channel values of a SQLite store, in save order.
std::string sqlite_dump(const std::string& path) {
    RawSqlite db(path);
    return db.rows(
               "SELECT thread_id, checkpoint_id, parent_id, current_node, next_nodes, interrupt_phase, "
               "barrier_state, channel_versions, global_version, metadata, step, schema_version, "
               "checkpoint_shape, save_seq FROM neograph_checkpoints ORDER BY save_seq") +
           "--\n" +
           db.rows("SELECT thread_id, channel, version, blob_data FROM neograph_checkpoint_blobs "
                   "ORDER BY thread_id, channel, version");
}

std::string fixture_file(const char* name) {
    return std::string(NEOGRAPH_TEST_FIXTURES_DIR) + "/checkpoint_blob_variants/" + name;
}

#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
class RawPg {
public:
    RawPg() : connection_(PQconnectdb(test_support::postgres_test_url())) {
        if (PQstatus(connection_) != CONNECTION_OK) {
            const std::string message = PQerrorMessage(connection_);
            PQfinish(connection_);
            throw std::runtime_error("PQconnectdb: " + message);
        }
    }
    ~RawPg() { PQfinish(connection_); }
    RawPg(const RawPg&)            = delete;
    RawPg& operator=(const RawPg&) = delete;

    void exec(const std::string& sql) { PQclear(run(sql)); }

    // The rows of a query as text, the columns of a row joined by '|', a row per line.
    std::string rows(const std::string& sql) {
        PGresult*   result = run(sql);
        std::string out;
        for (int row = 0; row < PQntuples(result); ++row) {
            for (int column = 0; column < PQnfields(result); ++column) {
                if (column != 0) out += '|';
                out += PQgetisnull(result, row, column) ? "NULL" : PQgetvalue(result, row, column);
            }
            out += '\n';
        }
        PQclear(result);
        return out;
    }

private:
    PGresult* run(const std::string& sql) {
        PGresult*  result = PQexec(connection_, sql.c_str());
        const auto status = result ? PQresultStatus(result) : PGRES_FATAL_ERROR;
        if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
            const std::string message = result ? PQresultErrorMessage(result) : PQerrorMessage(connection_);
            if (result) PQclear(result);
            throw std::runtime_error(message + ": " + sql);
        }
        return result;
    }
    PGconn* connection_;
};

// The checkpoint rows and channel values of the PostgreSQL store, ordered by id. The save order and the
// timestamps are left out: the first is a sequence of the database.
std::string pg_dump() {
    RawPg db;
    return db.rows("SELECT thread_id, checkpoint_id, parent_id, current_node, next_nodes::text, "
                   "interrupt_phase, barrier_state::text, channel_versions::text, global_version, "
                   "metadata_text, step, schema_version, checkpoint_shape_text "
                   "FROM neograph_checkpoints ORDER BY thread_id, checkpoint_id") +
           "--\n" +
           db.rows("SELECT thread_id, channel, version, blob_data::text, blob_text "
                   "FROM neograph_checkpoint_blobs ORDER BY thread_id, channel, version");
}
#endif

std::string without_newline(std::string text) {
    while (!text.empty() && text.back() == '\n') text.pop_back();
    return text;
}

// The number of channel values a store keeps, where the store can say.
std::optional<std::size_t> blob_count_of(CheckpointStore& store) {
    if (auto* memory = dynamic_cast<InMemoryCheckpointStore*>(&store)) return memory->blob_count();
    if (auto* sqlite = dynamic_cast<SqliteCheckpointStore*>(&store)) return sqlite->blob_count();
#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
    if (auto* pg = dynamic_cast<PostgresCheckpointStore*>(&store)) return pg->blob_count();
#endif
    return std::nullopt;
}

void expect_blob_count(CheckpointStore& store, std::size_t expected) {
    if (const auto count = blob_count_of(store)) EXPECT_EQ(*count, expected);
}

class BlobVariants : public ::testing::TestWithParam<Backend> {
protected:
    void SetUp() override {
        if (!test_support::backend_available(GetParam()))
            GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
        test_support::reset_backend(GetParam());
    }
    void TearDown() override {
        store_.reset();
        if (test_support::backend_available(GetParam())) test_support::reset_backend(GetParam());
    }
    std::shared_ptr<CheckpointStore> store() {
        if (!store_) store_ = test_support::open_backend(GetParam(), sqlite_path());
        return store_;
    }
    std::string sqlite_path() { return dir_.file("checkpoints.sqlite"); }
    bool is_sqlite() const {
        return GetParam() == Backend::Sqlite || GetParam() == Backend::SqliteWithoutCommitQueue ||
               GetParam() == Backend::SqliteCoarseClock;
    }
    bool is_postgres() const { return GetParam() == Backend::PostgresCoarseClock; }
    Checkpoint saved(const std::string& id) {
        auto loaded = store()->load_by_id(id);
        EXPECT_TRUE(loaded) << "no checkpoint " << id;
        return loaded ? std::move(*loaded) : Checkpoint{};
    }

    // Raw SQL against the database of the backend (not the in-memory store).
    void raw_exec(const std::string& sqlite_sql, const std::string& pg_sql) {
        if (is_sqlite()) {
            RawSqlite(sqlite_path()).exec(sqlite_sql);
            return;
        }
#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
        if (is_postgres()) {
            RawPg().exec(pg_sql);
            return;
        }
#endif
        (void)pg_sql;
        FAIL() << "no raw access to this backend";
    }
    std::string raw_rows(const std::string& sqlite_sql, const std::string& pg_sql) {
        if (is_sqlite()) return RawSqlite(sqlite_path()).rows(sqlite_sql);
#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
        if (is_postgres()) return RawPg().rows(pg_sql);
#endif
        (void)pg_sql;
        throw std::logic_error("no raw access to this backend");
    }

    // The shape stored for a checkpoint, parsed, and as its text is in the database.
    json stored_shape(const std::string& id) { return json::parse(stored_shape_text(id)); }
    std::string stored_shape_text(const std::string& id) {
        return without_newline(raw_rows(
            "SELECT checkpoint_shape FROM neograph_checkpoints WHERE checkpoint_id = '" + id + "'",
            "SELECT checkpoint_shape_text FROM neograph_checkpoints WHERE checkpoint_id = '" + id + "'"));
    }
    // Rows of the table of second values.
    int variant_rows(const std::string& where = "1 = 1") {
        const auto sql = "SELECT COUNT(*) FROM neograph_checkpoint_blob_variants WHERE " + where;
        return std::stoi(raw_rows(sql, sql));
    }

private:
    test_support::UniqueTempDir      dir_{"ng-blob-variants-"};
    std::shared_ptr<CheckpointStore> store_;
};

// The dump of the PostgreSQL store for linear_history(), as the tree before the stores could hold a
// second value writes it.
const char* const kLinearHistoryPostgresDump = R"DUMP(lin|lin-1||n|["n"]|completed|{}|{"a": 1, "n": 3, "cfg": 2}|3|{"source":"test"}|0|4|{"schema":"neograph.checkpoint-state-shape/v1","channel_values":{"global_version":3,"channels":{"a":{"version":1},"cfg":{"version":2},"n":{"version":3}}},"channel_versions":null,"blob_channels":["a","cfg","n"]}
lin|lin-2|lin-1|n|["n"]|completed|{}|{"a": 1, "n": 4, "cfg": 2, "log": 5}|5|{"source":"test"}|1|4|{"schema":"neograph.checkpoint-state-shape/v1","channel_values":{"global_version":5,"channels":{"a":{"version":1},"cfg":{"version":2},"n":{"version":4},"log":{"version":5}}},"channel_versions":null,"blob_channels":["a","cfg","n","log"]}
lin|lin-3|lin-2|n|["n"]|completed|{}|{"a": 1, "n": 6, "cfg": 2, "log": 7}|8|{"source":"test"}|2|4|{"schema":"neograph.checkpoint-state-shape/v1","channel_values":{"global_version":8,"channels":{"a":{"version":1},"cfg":{"version":2},"n":{"version":6},"log":{"version":7},"bare":{"version":8}}},"channel_versions":null,"blob_channels":["a","cfg","n","log"]}
lin|lin-4|lin-3|n|["n"]|completed|{}|{"a": 9, "n": 6, "cfg": 2, "log": 7}|9|{"source":"test"}|3|4|{"schema":"neograph.checkpoint-state-shape/v1","channel_values":{"global_version":9,"channels":{"a":{"version":9},"cfg":{"version":2},"n":{"version":6},"log":{"version":7},"bare":{"version":8}}},"channel_versions":null,"blob_channels":["a","cfg","n","log"]}
--
lin|a|1|"alpha"|"alpha"
lin|a|9|"beta"|"beta"
lin|cfg|2|{"model": "m", "options": [1, 2, 3]}|{"model":"m","options":[1,2,3]}
lin|log|5|["x"]|["x"]
lin|log|7|["x", "y"]|["x","y"]
lin|n|3|1.5|1.5
lin|n|4|2|2
lin|n|6|3|3
)DUMP";

}  // namespace

// ── The files that pin the format ──────────────────────────────────────────

// A generator, not a test: with a tree from before a checkpoint could hold a second value, it writes the
// database file that tests/fixtures/checkpoint_blob_variants/linear_history.sqlite is, and prints the
// dump of the PostgreSQL store.
//
//   NEOGRAPH_FIXTURE_OUT=/path/linear_history.sqlite NEOGRAPH_TEST_POSTGRES_URL=... \
//     neograph_checkpoint_blob_variants_tests \
//     --gtest_also_run_disabled_tests --gtest_filter='*DISABLED_WriteLinearHistoryFixture*'
TEST(BlobVariantsFixture, DISABLED_WriteLinearHistoryFixture) {
    const char* out = std::getenv("NEOGRAPH_FIXTURE_OUT");
    if (!out || !*out) GTEST_SKIP() << "NEOGRAPH_FIXTURE_OUT is not set";
    std::filesystem::remove(out);
    std::filesystem::remove(std::string(out) + "-wal");
    std::filesystem::remove(std::string(out) + "-shm");
    {
        SqliteCheckpointStore store(out);
        for (const auto& cp : linear_history()) store.save(cp);
        EXPECT_EQ(store.blob_count(), kLinearHistoryBlobs);
    }
    {
        // One file: the journal is merged into it and the mode is the default one again.
        RawSqlite db(out);
        db.exec("PRAGMA wal_checkpoint(TRUNCATE)");
        (void)db.rows("PRAGMA journal_mode=DELETE");
    }
    EXPECT_FALSE(std::filesystem::exists(std::string(out) + "-wal"));
    std::cout << "---- SQLITE DUMP ----\n" << sqlite_dump(out) << "---- END ----\n";
#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
    if (test_support::postgres_test_url()) {
        test_support::reset_backend(Backend::PostgresCoarseClock);
        {
            PostgresCheckpointStore store(test_support::postgres_test_url(), 1);
            for (const auto& cp : linear_history()) store.save(cp);
            EXPECT_EQ(store.blob_count(), kLinearHistoryBlobs);
        }
        std::cout << "---- POSTGRES DUMP ----\n" << pg_dump() << "---- END ----\n";
        test_support::reset_backend(Backend::PostgresCoarseClock);
    }
#endif
}

// ── A database written before reads as it was saved ────────────────────────

TEST(BlobVariantsCompat, ADatabaseFileWrittenBeforeReadsAsItWasSaved) {
    // tests/fixtures/checkpoint_blob_variants/README.txt says how the file was made. Opening a
    // database runs the schema statements, so the copy is the file that is opened.
    test_support::UniqueTempDir dir{"ng-blob-variants-fixture-"};
    const auto                  copy = dir.file("linear_history.sqlite");
    std::filesystem::copy_file(fixture_file("linear_history.sqlite"), copy);
    SqliteCheckpointStore store(copy);
    const auto            history = linear_history();
    for (const auto& want : history) {
        const auto got = store.load_by_id(want.id);
        ASSERT_TRUE(got) << want.id;
        expect_same_channels(*got, want);
    }
    const auto latest = store.load_latest("lin");
    ASSERT_TRUE(latest);
    EXPECT_EQ(latest->id, "lin-4");
    expect_same_channels(*latest, history.back());
    const auto listed = store.list("lin");
    ASSERT_EQ(listed.size(), 4U);
    for (std::size_t index = 0; index < listed.size(); ++index)
        expect_same_channels(listed[index], history[history.size() - 1 - index]);
    const auto listed_async = neograph::async::run_sync(store.list_async("lin", 10));
    ASSERT_EQ(listed_async.size(), 4U);
    for (std::size_t index = 0; index < listed_async.size(); ++index)
        expect_same_channels(listed_async[index], history[history.size() - 1 - index]);
    EXPECT_EQ(store.blob_count(), kLinearHistoryBlobs);

    // The store goes on from the file: a checkpoint of the same thread is saved and read.
    store.save(make_cp("lin", "lin-5", "lin-4", 4, {{"a", "beta", 9}, {"n", 4, 10}}));
    EXPECT_EQ(store.blob_count(), kLinearHistoryBlobs + 1);
    ASSERT_TRUE(store.load_by_id("lin-5"));
    EXPECT_EQ(store.load_by_id("lin-5")->channel_values["channels"]["a"]["value"], json("beta"));
    EXPECT_EQ(store.load_by_id("lin-4")->channel_values["channels"]["n"]["value"], json(3));
}

// ── A thread that only grows ───────────────────────────────────────────────

TEST_P(BlobVariants, AThreadThatOnlyGrowsWritesTheRowsOfTheFileWrittenBefore) {
    // The rows of a thread that only grows equal, column for column but for the clock, what the tree
    // before the stores could hold a second value wrote: the shape, channel_versions, the save order
    // and the values. The golden of SQLite is the fixture file; the golden of PostgreSQL is
    // kLinearHistoryPostgresDump.
    auto backend = store();
    for (const auto& cp : linear_history()) backend->save(cp);
    expect_blob_count(*backend, kLinearHistoryBlobs);
    for (const auto& want : linear_history()) expect_same_channels(saved(want.id), want);

    if (is_sqlite()) {
        test_support::UniqueTempDir dir{"ng-blob-variants-golden-"};
        const auto                  golden = dir.file("golden.sqlite");
        std::filesystem::copy_file(fixture_file("linear_history.sqlite"), golden);
        EXPECT_EQ(sqlite_dump(sqlite_path()), sqlite_dump(golden));
    }
#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
    if (is_postgres()) EXPECT_EQ(pg_dump(), kLinearHistoryPostgresDump);
#endif
}

namespace {

// Counts the statements a SQLite store runs: every statement it starts (SQLITE_TRACE_STMT, which also
// reports a trigger's program as a comment; that is part of the statement that fired it), and the
// statements the store itself counts as writes.
class StatementCount {
public:
    explicit StatementCount(SqliteCheckpointStore& store)
        : store_(store), db_(test_access::SqliteCheckpointStoreTestAccess::connection(store)) {
        if (sqlite3_trace_v2(db_, SQLITE_TRACE_STMT, &StatementCount::on_trace, this) != SQLITE_OK)
            throw std::runtime_error("sqlite3_trace_v2 failed");
    }
    ~StatementCount() { sqlite3_trace_v2(db_, 0, nullptr, nullptr); }
    StatementCount(const StatementCount&)            = delete;
    StatementCount& operator=(const StatementCount&) = delete;

    struct Counts {
        std::uint64_t statements = 0;
        std::uint64_t writes     = 0;
        bool operator==(const Counts&) const = default;
    };
    Counts now() const {
        return {statements_.load(std::memory_order_acquire),
                test_access::SqliteCheckpointStoreTestAccess::executed_write_statements(store_)};
    }

private:
    static int on_trace(unsigned type, void* context, void*, void* text) {
        if (type != SQLITE_TRACE_STMT) return 0;
        const auto* sql = static_cast<const char*>(text);
        if (sql != nullptr && sql[0] == '-' && sql[1] == '-') return 0;
        static_cast<StatementCount*>(context)->statements_.fetch_add(1, std::memory_order_acq_rel);
        return 0;
    }

    SqliteCheckpointStore&     store_;
    sqlite3*                   db_;
    std::atomic<std::uint64_t> statements_{0};
};

std::string text_of(const std::vector<StatementCount::Counts>& counts) {
    std::string out;
    for (const auto& count : counts)
        out += "{" + std::to_string(count.statements) + ", " + std::to_string(count.writes) + "} ";
    return out;
}

// A node that appends its name and the turn to "results".
class StepNode final : public GraphNode {
public:
    explicit StepNode(std::string name) : name_(std::move(name)) {}
    asio::awaitable<NodeOutput> run(NodeInput in) override {
        const auto turn = in.state.get("turn");
        NodeOutput out;
        out.writes.push_back(ChannelWrite{
            "results", json::array({name_ + "@" + (turn.is_string() ? turn.get<std::string>() : "")})});
        co_return out;
    }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

void register_step_node() {
    static const bool registered = [] {
        NodeFactory::instance().register_type(
            "blob_variants.step",
            [](const std::string& name, const json&, const NodeContext&) {
                return std::make_unique<StepNode>(name);
            },
            json{{"type", "object"}});
        return true;
    }();
    (void)registered;
}

// Two nodes one after the other: every turn continues the thread (resume_if_exists).
std::unique_ptr<GraphEngine> linear_engine(std::shared_ptr<CheckpointStore> store) {
    register_step_node();
    const json definition = json{
        {"name", "blob_variants_linear"},
        {"channels", json{{"turn", json{{"reducer", "overwrite"}, {"initial", ""}}},
                          {"cfg", json{{"reducer", "overwrite"}, {"initial", json{{"model", "m"}}}}},
                          {"results", json{{"reducer", "append"}, {"initial", json::array()}}}}},
        {"nodes", json{{"first", json{{"type", "blob_variants.step"}}},
                       {"second", json{{"type", "blob_variants.step"}}}}},
        {"edges", json::array({json{{"from", "__start__"}, {"to", "first"}},
                               json{{"from", "first"}, {"to", "second"}},
                               json{{"from", "second"}, {"to", "__end__"}}})}};
    EngineConfig config;
    config.checkpoint_store = std::move(store);
    config.stderr_notices   = false;
    config.worker_count     = 1;
    return GraphEngine::build(definition, config);
}

// The statements of each of three turns of linear_engine() on `store`.
std::vector<StatementCount::Counts> statements_of_linear_turns(const std::shared_ptr<SqliteCheckpointStore>& store) {
    auto                                engine = linear_engine(store);
    StatementCount                      count(*store);
    std::vector<StatementCount::Counts> turns;
    for (const char* turn : {"t1", "t2", "t3"}) {
        const auto before = count.now();
        RunConfig  run;
        run.thread_id        = "t";
        run.resume_if_exists = true;
        run.input            = json{{"turn", turn}};
        EXPECT_EQ(engine->run(run).status(), RunStatus::Completed);
        const auto after = count.now();
        turns.push_back({after.statements - before.statements, after.writes - before.writes});
    }
    return turns;
}

}  // namespace

TEST(BlobVariantsCost, EachSaveOfAThreadThatOnlyGrowsRunsTheStatementsItRanBefore) {
    // The statements of each save of linear_history() on SQLite, as the tree before the stores could
    // hold a second value ran them: every statement, and those that write.
    test_support::UniqueTempDir dir{"ng-blob-variants-cost-"};
    SqliteCheckpointStore       store(dir.file("cost.sqlite"));
    StatementCount              count(store);
    std::vector<StatementCount::Counts> saves;
    for (const auto& cp : linear_history()) {
        const auto before = count.now();
        store.save(cp);
        const auto after = count.now();
        saves.push_back({after.statements - before.statements, after.writes - before.writes});
    }
    const std::vector<StatementCount::Counts> before_change{{6, 4}, {7, 5}, {7, 5}, {7, 5}};
    EXPECT_EQ(text_of(saves), text_of(before_change));
}

TEST(BlobVariantsCost, EachTurnOfARunThatContinuesItsThreadRunsTheStatementsItRanBefore) {
    // The store without its commit queue, which runs the statements of the tree before the queue; the queue (the
    // default) adds a SAVEPOINT and a RELEASE to each asynchronous write, counted by the next test.
    test_support::UniqueTempDir dir{"ng-blob-variants-cost-run-"};
    const auto turns = statements_of_linear_turns(std::make_shared<SqliteCheckpointStore>(
        dir.file("run.sqlite"), SqliteCheckpointStore::CommitQueueOptions::off()));
    // Pre-[8.O-K1] counts: {{15, 9}, {19, 10}, {19, 10}}; lazy PRAGMA data_version runs only on
    // delta-eligible saves (Turn 0 step 0 skips it -> 14 stmts; step 1 queries once and skips 2
    // unchanged blobs -> -2 writes; Turns 1-2 run PRAGMA data_version on load_latest + steps -> 0
    // net extra stmts and -3 writes).
    const std::vector<StatementCount::Counts> expected{{14, 7}, {19, 7}, {19, 7}};
    EXPECT_EQ(text_of(turns), text_of(expected));
}

TEST(BlobVariantsCost, EachTurnThroughTheCommitQueueRunsTheStatementsItRanBefore) {
    test_support::UniqueTempDir                   dir{"ng-blob-variants-cost-queue-"};
    SqliteCheckpointStore::CommitQueueOptions     caps;
    caps.max_batch_members = 64;
    caps.max_batch_bytes   = 1U << 20;
    const auto store = std::make_shared<SqliteCheckpointStore>(dir.file("queue.sqlite"), std::chrono::seconds(5),
                                                               SqliteCheckpointStore::WriteGuard{},
                                                               SqliteCheckpointStore::RaiseGuard{}, caps);
    const auto turns = statements_of_linear_turns(store);
    // Pre-[8.O-K1] counts: {{19, 9}, {23, 10}, {23, 10}}; queued delta commits skip unchanged
    // channels with +4 SAVEPOINT/RELEASE statements per turn and lazy PRAGMA data_version.
    const std::vector<StatementCount::Counts> expected{{18, 7}, {23, 7}, {23, 7}};
    EXPECT_EQ(text_of(turns), text_of(expected));
}

// ── The format: what a reader accepts and refuses ──────────────────────────

namespace {

constexpr const char* kShapeV1 = "neograph.checkpoint-state-shape/v1";
constexpr const char* kShapeV2 = "neograph.checkpoint-state-shape/v2";
constexpr const char* kRefused = "Corrupt or unsupported checkpoint state shape";

// An id as a writer makes it; the readers treat an id as an opaque string.
const std::string kVariantId = "sha256:" + std::string(8, 'c') + std::string(56, '0');

// A shape of the second schema, built by hand: channel x is a blob channel at version 7, and its value
// is the second value of its address named by `id`.
json hand_built_v2_shape(const std::string& id) {
    return json{{"schema", kShapeV2},
                {"channel_values", json{{"global_version", 7}, {"channels", json{{"x", json{{"version", 7}}}}}}},
                {"channel_versions", json()},
                {"blob_channels", json::array({"x"})},
                {"blob_variants", json{{"x", id}}}};
}

// The error restore_checkpoint_storage_shape throws for `shape`, or "" when it restores.
std::string run_restore(const json& shape) {
    Checkpoint cp = cp_x("t", "c", "", "unused", 7);
    try {
        restore_checkpoint_storage_shape(cp, shape, {{"x", json("value")}});
    } catch (const std::exception& error) {
        return error.what();
    }
    return "";
}

}  // namespace

TEST(CheckpointStateShape, AShapeOfTheFirstSchemaStillRestores) {
    const json shape = checkpoint_storage_shape(cp_x("t", "c", "", "value", 7));
    EXPECT_EQ(shape["schema"], json(kShapeV1));
    EXPECT_EQ(shape.size(), 4U) << "a checkpoint without a second value is stored as before";
    EXPECT_EQ(run_restore(shape), "");
}

TEST(CheckpointStateShape, TheSecondSchemaRestoresWithItsFifthMember) {
    Checkpoint cp = cp_x("t", "c", "", "unused", 7);
    restore_checkpoint_storage_shape(cp, hand_built_v2_shape(kVariantId), {{"x", json("the second value")}});
    EXPECT_EQ(x_of(cp), "the second value");
    EXPECT_EQ(cp.channel_values["channels"]["x"]["version"], json(7));
    EXPECT_FALSE(cp.channel_values["channels"]["x"].contains("variant"));
}

TEST(CheckpointStateShape, AnUnknownSchemaStringIsRefused) {
    json shape      = hand_built_v2_shape(kVariantId);
    shape["schema"] = "neograph.checkpoint-state-shape/v3";
    EXPECT_EQ(run_restore(shape), kRefused) << "a schema string that is not one of the two is never read as either";
    const json fourth_with_four_members = json{{"schema", "neograph.checkpoint-state-shape/v0"},
                                               {"channel_values", json::object()},
                                               {"channel_versions", json()},
                                               {"blob_channels", json::array()}};
    EXPECT_EQ(run_restore(fourth_with_four_members), kRefused);
}

TEST(CheckpointStateShape, TheMembersOfEachSchemaAreClosed) {
    // The first schema has four members; the second has five, the fifth being blob_variants.
    json first_with_five = hand_built_v2_shape(kVariantId);
    first_with_five["schema"] = kShapeV1;
    EXPECT_EQ(run_restore(first_with_five), kRefused);
    const json second_with_four = json{{"schema", kShapeV2},
                                       {"channel_values", json{{"channels", json{{"x", json{{"version", 7}}}}}}},
                                       {"channel_versions", json()},
                                       {"blob_channels", json::array({"x"})}};
    EXPECT_EQ(run_restore(second_with_four), kRefused);
    json second_with_another_fifth = second_with_four;
    second_with_another_fifth["variants"] = json{{"x", kVariantId}};
    EXPECT_EQ(run_restore(second_with_another_fifth), kRefused);
}

TEST(CheckpointStateShape, TheSecondValuesOfTheSecondSchemaAreChecked) {
    auto with_variants = [](json variants) {
        json shape            = hand_built_v2_shape(kVariantId);
        shape["blob_variants"] = std::move(variants);
        return shape;
    };
    EXPECT_EQ(run_restore(with_variants(json::array())), kRefused) << "not an object";
    EXPECT_EQ(run_restore(with_variants(json::object())), kRefused)
        << "a shape of the second schema names at least one second value";
    EXPECT_EQ(run_restore(with_variants(json{{"other", kVariantId}})), kRefused)
        << "a second value of a channel that is not a blob channel";
    EXPECT_EQ(run_restore(with_variants(json{{"x", 7}})), kRefused) << "not a string";
    EXPECT_EQ(run_restore(with_variants(json{{"x", ""}})), kRefused) << "names nothing";
    // The id is opaque to a reader: it names a row, and which algorithm made it is the writer's.
    EXPECT_EQ(run_restore(with_variants(json{{"x", "blake3:a-later-form-of-id"}})), "");
}

// ── A row of the second schema, built by hand ──────────────────────────────

namespace {

class BlobVariantsHandBuilt : public BlobVariants {
protected:
    // A checkpoint "hand" next to "base": the same row, with the shape `shape`, and, if asked, the second
    // value of x at version 7 that the shape names.
    void hand_build(const json& shape, bool with_variant_row = false) {
        auto backend = store();
        backend->save(cp_x("t", "base", "", "from base", 7));
        if (with_variant_row)
            raw_exec("INSERT INTO neograph_checkpoint_blob_variants (thread_id, channel, version, digest, "
                     "blob_data) VALUES ('t', 'x', 7, '" + kVariantId + "', '\"from variant\"')",
                     "INSERT INTO neograph_checkpoint_blob_variants (thread_id, channel, version, digest, "
                     "blob_data, blob_text) VALUES ('t', 'x', 7, '" + kVariantId +
                     "', '\"from variant\"'::jsonb, '\"from variant\"')");
        const std::string text = shape.dump();
        raw_exec("INSERT INTO neograph_checkpoints (thread_id, checkpoint_id, parent_id, current_node, "
                 "next_nodes, interrupt_phase, barrier_state, channel_versions, global_version, metadata, "
                 "step, timestamp_ms, schema_version, checkpoint_shape, save_seq) "
                 "SELECT thread_id, 'hand', parent_id, current_node, next_nodes, interrupt_phase, "
                 "barrier_state, channel_versions, global_version, metadata, step, timestamp_ms, "
                 "schema_version, '" + text + "', 100 FROM neograph_checkpoints WHERE checkpoint_id = 'base'",
                 "INSERT INTO neograph_checkpoints (thread_id, checkpoint_id, parent_id, current_node, "
                 "next_nodes, interrupt_phase, barrier_state, channel_versions, global_version, metadata, "
                 "step, timestamp_ms, schema_version, checkpoint_shape, metadata_text, checkpoint_shape_text, "
                 "save_seq) SELECT thread_id, 'hand', parent_id, current_node, next_nodes, interrupt_phase, "
                 "barrier_state, channel_versions, global_version, metadata, step, timestamp_ms, "
                 "schema_version, '" + text + "'::jsonb, metadata_text, '" + text + "', "
                 "nextval('neograph_checkpoints_save_seq') FROM neograph_checkpoints "
                 "WHERE checkpoint_id = 'base'");
    }
    std::string load_error(const std::string& id) {
        try {
            (void)store()->load_by_id(id);
        } catch (const std::exception& error) {
            return error.what();
        }
        return "";
    }
};

}  // namespace

TEST_P(BlobVariantsHandBuilt, ARowOfTheSecondSchemaReadsItsSecondValue) {
    if (!is_sqlite() && !is_postgres()) GTEST_SKIP() << "the in-memory store has no stored form";
    hand_build(hand_built_v2_shape(kVariantId), true);
    EXPECT_EQ(x_of(saved("hand")), "from variant");
    EXPECT_EQ(x_of(saved("base")), "from base") << "the row beside it keeps the base address";
    const auto latest = store()->load_latest("t");
    ASSERT_TRUE(latest);
    EXPECT_EQ(latest->id, "hand");
    EXPECT_EQ(x_of(*latest), "from variant");
    const auto listed = store()->list("t");
    ASSERT_EQ(listed.size(), 2U);
    EXPECT_EQ(x_of(listed[0]), "from variant");
    EXPECT_EQ(x_of(listed[1]), "from base");
}

TEST_P(BlobVariantsHandBuilt, ARowOfTheSecondSchemaReadsItsSecondValueOnTheAsyncPathToo) {
    if (!is_sqlite() && !is_postgres()) GTEST_SKIP() << "the in-memory store has no stored form";
    hand_build(hand_built_v2_shape(kVariantId), true);
    auto       backend = store();
    const auto by_id   = neograph::async::run_sync(backend->load_by_id_async("hand"));
    ASSERT_TRUE(by_id);
    EXPECT_EQ(x_of(*by_id), "from variant");
    const auto base = neograph::async::run_sync(backend->load_by_id_async("base"));
    ASSERT_TRUE(base);
    EXPECT_EQ(x_of(*base), "from base");
    const auto latest = neograph::async::run_sync(backend->load_latest_async("t"));
    ASSERT_TRUE(latest);
    EXPECT_EQ(x_of(*latest), "from variant");
    const auto listed = neograph::async::run_sync(backend->list_async("t", 10));
    ASSERT_EQ(listed.size(), 2U);
    EXPECT_EQ(x_of(listed[0]), "from variant");
    EXPECT_EQ(x_of(listed[1]), "from base");
}

TEST_P(BlobVariantsHandBuilt, ARowOfTheSecondSchemaReadsItsSecondValueAfterTheStoreIsOpenedAgain) {
    if (!is_sqlite() && !is_postgres()) GTEST_SKIP() << "the in-memory store has no stored form";
    hand_build(hand_built_v2_shape(kVariantId), true);
    // A store opened on the data, as after a restart, runs the schema statements again.
    auto       again  = test_support::open_backend(GetParam(), sqlite_path());
    const auto loaded = again->load_by_id("hand");
    ASSERT_TRUE(loaded);
    EXPECT_EQ(x_of(*loaded), "from variant");
}

TEST_P(BlobVariantsHandBuilt, ASecondValueThatHasNoRowFailsInsteadOfReadingAnotherValue) {
    if (!is_sqlite() && !is_postgres()) GTEST_SKIP() << "the in-memory store has no stored form";
    hand_build(hand_built_v2_shape(kVariantId), false);
    EXPECT_EQ(load_error("hand"), "Checkpoint state shape requires a missing channel blob")
        << "the base value must not be returned for a checkpoint whose own value is gone";
    // The message is not read on the asynchronous path: a store without an asynchronous form of its own
    // runs the load on a worker thread and hands the exception back.
    EXPECT_ANY_THROW((void)neograph::async::run_sync(store()->load_by_id_async("hand")));
    EXPECT_EQ(x_of(saved("base")), "from base");
}

TEST_P(BlobVariantsHandBuilt, ARowWithAnUnknownSchemaStringIsRefusedAndTheRowBesideItReads) {
    if (!is_sqlite() && !is_postgres()) GTEST_SKIP() << "the in-memory store has no stored form";
    json shape      = hand_built_v2_shape(kVariantId);
    shape["schema"] = "neograph.checkpoint-state-shape/v3";
    hand_build(shape, true);
    EXPECT_EQ(load_error("hand"), kRefused);
    EXPECT_ANY_THROW((void)neograph::async::run_sync(store()->load_by_id_async("hand")));
    EXPECT_EQ(x_of(saved("base")), "from base");
}

TEST_P(BlobVariantsHandBuilt, DeletingTheThreadRemovesItsSecondValuesAndTheyAreCounted) {
    if (!is_sqlite() && !is_postgres()) GTEST_SKIP() << "the in-memory store has no stored form";
    hand_build(hand_built_v2_shape(kVariantId), true);
    store()->save(cp_x("other", "elsewhere", "", "elsewhere", 7));
    raw_exec("INSERT INTO neograph_checkpoint_blob_variants (thread_id, channel, version, digest, blob_data) "
             "VALUES ('other', 'x', 7, '" + kVariantId + "', '\"other variant\"')",
             "INSERT INTO neograph_checkpoint_blob_variants (thread_id, channel, version, digest, blob_data, "
             "blob_text) VALUES ('other', 'x', 7, '" + kVariantId + "', '\"other variant\"'::jsonb, "
             "'\"other variant\"')");
    expect_blob_count(*store(), 4U);
    store()->delete_thread("t");
    EXPECT_EQ(variant_rows("thread_id = 't'"), 0);
    EXPECT_EQ(variant_rows("thread_id = 'other'"), 1);
    expect_blob_count(*store(), 2U);
    neograph::async::run_sync(store()->delete_thread_async("other"));
    EXPECT_EQ(variant_rows(), 0);
    expect_blob_count(*store(), 0U);
}

TEST_P(BlobVariantsHandBuilt, TheTableOfSecondValuesExistsWhenAStoreOpens) {
    if (!is_sqlite() && !is_postgres()) GTEST_SKIP() << "the in-memory store has no stored form";
    (void)store();
    EXPECT_EQ(variant_rows(), 0);
}

TEST_P(BlobVariantsHandBuilt, TheTableOfSecondValuesHasTheseColumns) {
    // What is new in the stored data, column by column: (name, type, not null, place in the primary key).
    if (!is_sqlite() && !is_postgres()) GTEST_SKIP() << "the in-memory store has no stored form";
    (void)store();
    EXPECT_EQ(raw_rows("SELECT name, type, \"notnull\", pk FROM pragma_table_info('neograph_checkpoint_blob_variants') "
                       "ORDER BY cid",
                       "SELECT c.column_name, c.data_type, c.is_nullable, "
                       "COALESCE((SELECT k.ordinal_position FROM information_schema.key_column_usage AS k "
                       "  WHERE k.table_name = c.table_name AND k.column_name = c.column_name), 0) "
                       "FROM information_schema.columns AS c "
                       "WHERE c.table_name = 'neograph_checkpoint_blob_variants' ORDER BY c.ordinal_position"),
              is_sqlite() ? "thread_id|TEXT|1|1\nchannel|TEXT|1|2\nversion|INTEGER|1|3\ndigest|TEXT|1|4\n"
                            "blob_data|TEXT|1|0\n"
                          : "thread_id|text|NO|1\nchannel|text|NO|2\nversion|bigint|NO|3\ndigest|text|NO|4\n"
                            "blob_data|jsonb|NO|0\nblob_text|text|NO|0\n");
}

// ── What a reader from before the second schema does ───────────────────────

namespace {

// The rule by which a reader from before the second schema accepted a stored shape (the two checks
// restore_checkpoint_storage_shape made before it read the blob channels): exactly four members,
// and the first schema string compared whole.
bool earlier_reader_accepts(const json& shape) {
    return shape.is_object() && shape.size() == 4 && shape.contains("schema") && shape.contains("channel_values") &&
           shape.contains("channel_versions") && shape.contains("blob_channels") && shape.at("schema").is_string() &&
           shape.at("schema") == kShapeV1 && shape.at("blob_channels").is_array();
}

}  // namespace

TEST(CheckpointStateShape, AReaderFromBeforeTheSecondSchemaReadsEveryShapeOfALinearHistory) {
    for (const auto& cp : linear_history()) {
        const auto shape = checkpoint_storage_shape(cp);
        EXPECT_TRUE(earlier_reader_accepts(shape)) << cp.id << ": " << shape.dump();
    }
}

TEST(CheckpointStateShape, AReaderFromBeforeTheSecondSchemaRefusesAShapeThatNamesASecondValue) {
    // It refuses the checkpoint instead of reading the base value: the fifth member and the schema
    // string are each enough. The tree before the second schema did so too (the same shape, stored by
    // hand, was refused with "Corrupt or unsupported checkpoint state shape").
    const auto shape = hand_built_v2_shape(kVariantId);
    EXPECT_FALSE(earlier_reader_accepts(shape));
    json first_string_five_members = shape;
    first_string_five_members["schema"] = kShapeV1;
    EXPECT_FALSE(earlier_reader_accepts(first_string_five_members));
    json second_string_four_members = json{{"schema", kShapeV2},
                                           {"channel_values", shape.at("channel_values")},
                                           {"channel_versions", shape.at("channel_versions")},
                                           {"blob_channels", shape.at("blob_channels")}};
    EXPECT_FALSE(earlier_reader_accepts(second_string_four_members));
    // This tree reads it.
    EXPECT_EQ(run_restore(shape), "");
}

// ── What is new in the stored data ─────────────────────────────────────────

TEST(BlobVariantsCompat, OpeningADatabaseFileWrittenBeforeAddsOneTableAndRewritesNoRow) {
    // The rows of the file are what they were, after opening it and reading every checkpoint; the
    // schema gains the table of second values and the index of its primary key.
    test_support::UniqueTempDir dir{"ng-blob-variants-open-"};
    const auto                  copy = dir.file("linear_history.sqlite");
    std::filesystem::copy_file(fixture_file("linear_history.sqlite"), copy);
    const auto rows_before    = sqlite_dump(copy);
    ASSERT_EQ(RawSqlite(copy).rows("SELECT COUNT(*) FROM sqlite_master "
                                   "WHERE tbl_name = 'neograph_checkpoint_blob_variants'"),
              "0\n");
    {
        SqliteCheckpointStore store(copy);
        for (const auto& cp : linear_history()) ASSERT_TRUE(store.load_by_id(cp.id)) << cp.id;
    }
    EXPECT_EQ(sqlite_dump(copy), rows_before);
    EXPECT_EQ(RawSqlite(copy).rows("SELECT type, name FROM sqlite_master "
                                   "WHERE tbl_name = 'neograph_checkpoint_blob_variants' ORDER BY type, name"),
              "index|sqlite_autoindex_neograph_checkpoint_blob_variants_1\n"
              "table|neograph_checkpoint_blob_variants\n");
    EXPECT_EQ(RawSqlite(copy).rows("SELECT sql FROM sqlite_master WHERE name = 'neograph_checkpoint_blob_variants'"),
              "CREATE TABLE neograph_checkpoint_blob_variants (\n"
              "    thread_id  TEXT    NOT NULL,\n"
              "    channel    TEXT    NOT NULL,\n"
              "    version    INTEGER NOT NULL,\n"
              "    digest     TEXT    NOT NULL,\n"
              "    blob_data  TEXT    NOT NULL,\n"
              "    PRIMARY KEY (thread_id, channel, version, digest)\n"
              ")\n");
}

// ── Two values at one (channel, version) ───────────────────────────────────

namespace {

// The id a writer gives a second value: the identity of the exact text its row stores.
std::string text_id_of(const std::string& text) {
    return neograph::detail::sha256_identity("NeoGraph", "checkpoint-channel-value-text/v1", text);
}

// The value of channel x of a loaded checkpoint, and its text.
json        x_value(const Checkpoint& cp) { return cp.channel_values["channels"]["x"]["value"]; }
std::string x_text(const Checkpoint& cp) { return x_value(cp).dump(); }

Checkpoint cp_json(const std::string& id, const json& value, std::uint64_t version = 7) {
    return make_cp("t", id, "root", 0, {{"x", value, version}});
}

// A value nested deeper than the canonical form allows (256 levels).
json too_deep(const std::string& leaf) {
    std::string text;
    for (int level = 0; level < 300; ++level) text += '[';
    text += leaf;
    for (int level = 0; level < 300; ++level) text += ']';
    return json::parse(text, 400);
}

}  // namespace

TEST_P(BlobVariants, EachOfTwoValuesAtOneVersionReadsBackAndIsCounted) {
    auto backend = store();
    backend->save(cp_x("t", "a", "root", "from a", 7));
    expect_blob_count(*backend, 1U);
    backend->save(cp_x("t", "b", "root", "from b", 7));
    expect_blob_count(*backend, 2U);
    EXPECT_EQ(x_of(saved("a")), "from a");
    EXPECT_EQ(x_of(saved("b")), "from b");
    EXPECT_EQ(x_of(*backend->load_latest("t")), "from b");
    const auto listed = backend->list("t");
    ASSERT_EQ(listed.size(), 2U);
    EXPECT_EQ(x_of(listed[0]), "from b");
    EXPECT_EQ(x_of(listed[1]), "from a");
    const auto by_id_async = neograph::async::run_sync(backend->load_by_id_async("b"));
    ASSERT_TRUE(by_id_async);
    EXPECT_EQ(x_of(*by_id_async), "from b");
    const auto latest_async = neograph::async::run_sync(backend->load_latest_async("t"));
    ASSERT_TRUE(latest_async);
    EXPECT_EQ(x_of(*latest_async), "from b");
    const auto listed_async = neograph::async::run_sync(backend->list_async("t", 10));
    ASSERT_EQ(listed_async.size(), 2U);
    EXPECT_EQ(x_of(listed_async[0]), "from b");
    EXPECT_EQ(x_of(listed_async[1]), "from a");
}

TEST_P(BlobVariants, OnlyACheckpointWithASecondValueIsStoredAsTheSecondSchema) {
    if (!is_sqlite() && !is_postgres()) GTEST_SKIP() << "the in-memory store has no stored form";
    auto       backend = store();
    const auto first   = cp_x("t", "a", "root", "from a", 7);
    backend->save(first);
    backend->save(cp_x("t", "b", "root", "from b", 7));
    EXPECT_EQ(stored_shape_text("a"), checkpoint_storage_shape(first).dump())
        << "the checkpoint that keeps the first value is stored as before, byte for byte";
    const auto shape = stored_shape("b");
    EXPECT_EQ(shape["schema"], json(kShapeV2));
    EXPECT_EQ(shape.size(), 5U);
    ASSERT_TRUE(shape.contains("blob_variants"));
    EXPECT_EQ(shape["blob_variants"].size(), 1U);
    ASSERT_TRUE(shape["blob_variants"].contains("x"));
    EXPECT_TRUE(neograph::detail::is_sha256_identity(shape["blob_variants"]["x"].get<std::string>()));
    EXPECT_EQ(shape["blob_variants"]["x"], json(text_id_of("\"from b\"")))
        << "the id is the identity of the text the row stores";
    EXPECT_EQ(variant_rows(), 1);
    EXPECT_EQ(raw_rows("SELECT digest FROM neograph_checkpoint_blob_variants",
                       "SELECT digest FROM neograph_checkpoint_blob_variants"),
              text_id_of("\"from b\"") + "\n");
}

TEST_P(BlobVariants, AValueThatTwoBranchesShareIsStoredOnce) {
    auto backend = store();
    backend->save(cp_x("t", "a", "root", "same", 7));
    backend->save(cp_x("t", "b", "root", "same", 7));
    expect_blob_count(*backend, 1U);
    EXPECT_EQ(x_of(saved("a")), "same");
    EXPECT_EQ(x_of(saved("b")), "same");
    if (is_sqlite() || is_postgres()) {
        EXPECT_EQ(variant_rows(), 0);
        EXPECT_EQ(stored_shape("b")["schema"], json(kShapeV1));
    }
}

TEST_P(BlobVariants, ABranchKeepsItsValueAlongItsChain) {
    // b1 holds a second value; b2 and b3 continue b1 and leave x alone, so they hold b1's value, at
    // the same address, and one second value is stored for the whole chain, not one per checkpoint.
    auto backend = store();
    backend->save(cp_x("t", "a", "root", "from a", 7));
    backend->save(cp_x("t", "b1", "a-parent", "from b", 7));
    backend->save(make_cp("t", "b2", "b1", 1, {{"x", "from b", 7}, {"y", "y2", 8}}));
    backend->save(make_cp("t", "b3", "b2", 2, {{"x", "from b", 7}, {"y", "y3", 9}}));
    EXPECT_EQ(x_of(saved("a")), "from a");
    EXPECT_EQ(x_of(saved("b1")), "from b");
    EXPECT_EQ(x_of(saved("b2")), "from b");
    EXPECT_EQ(x_of(saved("b3")), "from b");
    expect_blob_count(*backend, 4U);
    if (is_sqlite() || is_postgres()) {
        EXPECT_EQ(variant_rows(), 1);
        for (const char* id : {"b1", "b2", "b3"})
            EXPECT_EQ(stored_shape(id)["schema"], json(kShapeV2)) << id << " names the second value";
        EXPECT_EQ(stored_shape("a")["schema"], json(kShapeV1));
    }
}

TEST_P(BlobVariants, AChildThatKeepsItsParentsVersionWithAnotherValueReadsItsOwnValue) {
    // The version alone says nothing about the value: a caller may save a child that keeps the version of
    // its parent and holds another value. Each reads back what it saved.
    auto backend = store();
    backend->save(cp_x("t", "p", "", "parent's", 4));
    backend->save(cp_x("t", "c", "p", "child's", 4));
    EXPECT_EQ(x_of(saved("p")), "parent's");
    EXPECT_EQ(x_of(saved("c")), "child's");
}

TEST_P(BlobVariants, OnlyTheChannelThatCollidesHasASecondValue) {
    auto backend = store();
    backend->save(make_cp("t", "a", "root", 0, {{"x", "from a", 7}, {"y", "same", 8}}));
    backend->save(make_cp("t", "b", "root", 0, {{"x", "from b", 7}, {"y", "same", 8}}));
    const auto b = saved("b");
    EXPECT_EQ(b.channel_values["channels"]["x"]["value"], json("from b"));
    EXPECT_EQ(b.channel_values["channels"]["y"]["value"], json("same"));
    expect_blob_count(*backend, 3U);
    if (is_sqlite() || is_postgres()) {
        const auto variants = stored_shape("b")["blob_variants"];
        EXPECT_EQ(variants.size(), 1U);
        EXPECT_TRUE(variants.contains("x"));
    }
}

TEST_P(BlobVariants, ThreeValuesAtOneVersionAreKept) {
    auto backend = store();
    for (const char* id : {"a", "b", "c"}) backend->save(cp_x("t", id, "root", std::string("from ") + id, 4));
    backend->save(cp_x("t", "d", "root", "from b", 4));
    expect_blob_count(*backend, 3U);
    EXPECT_EQ(x_of(saved("a")), "from a");
    EXPECT_EQ(x_of(saved("b")), "from b");
    EXPECT_EQ(x_of(saved("c")), "from c");
    EXPECT_EQ(x_of(saved("d")), "from b");
}

TEST_P(BlobVariants, AValueThatReallyDiffersGetsExactlyOneSecondValue) {
    auto       backend = store();
    const auto a       = json::parse(R"({"a":1,"b":[1,2]})");
    const auto b       = json::parse(R"({"a":1,"b":[1,3]})");
    backend->save(cp_json("a", a));
    backend->save(cp_json("b", b));
    // The second value again, and the first again, each from a text of its own.
    backend->save(cp_json("c", json::parse(R"({"a":1,"b":[1,3]})")));
    backend->save(cp_json("d", json::parse(R"({"a":1,"b":[1,2]})")));
    expect_blob_count(*backend, 2U);
    EXPECT_EQ(x_text(saved("a")), a.dump());
    EXPECT_EQ(x_text(saved("b")), b.dump());
    EXPECT_EQ(x_text(saved("c")), b.dump());
    EXPECT_EQ(x_text(saved("d")), a.dump());
    if (is_sqlite() || is_postgres()) {
        EXPECT_EQ(variant_rows(), 1);
        EXPECT_EQ(stored_shape("b")["blob_variants"]["x"], stored_shape("c")["blob_variants"]["x"])
            << "the two checkpoints name the same second value";
        EXPECT_EQ(stored_shape("d")["schema"], json(kShapeV1));
    }
}

// ── When two values are the same ───────────────────────────────────────────
//
// Two values are the same when their texts are the same bytes, or when they are equal under an ordered,
// typed comparison: numbers by kind and exact value, strings by their bytes, arrays and objects member by
// member in order, repeated names included. Each case below reads every line back as text, which shows
// what the comparison of the JSON type and the canonical form hide (member order, the kind of a number,
// the sign of a zero).

namespace {

// An array of `count` integers counting from 0, the last of which is `last`.
json many_integers(std::size_t count, std::int64_t last) {
    std::string text = "[";
    for (std::size_t index = 0; index + 1 < count; ++index) text += std::to_string(index) + ",";
    text += std::to_string(last) + "]";
    return json::parse(text);
}

// A string whose bytes are not UTF-8.
json not_utf8(const std::string& prefix) { return json(prefix + std::string("\xff\xfe", 2)); }

}  // namespace

TEST_P(BlobVariants, AStoredValueWithARepeatedMemberNameAndAnotherValueEachReadBackTheirOwn) {
    auto       backend = store();
    const auto stored  = json::parse(R"({"a":1,"a":1})");
    const auto other   = json::parse(R"({"a":1,"b":5})");
    backend->save(cp_json("a", stored));
    backend->save(cp_json("b", other));
    EXPECT_EQ(x_text(saved("a")), stored.dump());
    EXPECT_EQ(x_text(saved("b")), other.dump());
    expect_blob_count(*backend, 2U);
    // Repeated names in an object parse with last-write-wins deduplication in first-appearance order:
    // {"a":1,"a":1,"b":2} and {"a":1,"b":2,"b":2} both yield {"a":1,"b":2} and share one blob, while
    // values with different first-appearance order after deduplication read back their own text.
    const auto left  = json::parse(R"({"a":1,"a":1,"b":2})");
    const auto right = json::parse(R"({"a":1,"b":2,"b":2})");
    backend->save(cp_json("c", left, 9));
    backend->save(cp_json("d", right, 9));
    EXPECT_EQ(x_text(saved("c")), left.dump());
    EXPECT_EQ(x_text(saved("d")), right.dump());
    expect_blob_count(*backend, 3U);

    const auto reordered = json::parse(R"({"a":1,"b":2,"a":3})");
    const auto flipped   = json::parse(R"({"b":2,"a":3})");
    backend->save(cp_json("e", reordered, 10));
    backend->save(cp_json("f", flipped, 10));
    EXPECT_EQ(x_text(saved("e")), R"({"a":3,"b":2})");
    EXPECT_EQ(x_text(saved("f")), R"({"b":2,"a":3})");
    expect_blob_count(*backend, 5U);
}

TEST_P(BlobVariants, AValueWithoutACanonicalFormBesideAnotherValueIsStoredAndEachLineReadsItsOwn) {
    // Nested deeper than the canonical form allows, larger than it allows, with a repeated member name, or
    // holding bytes that are not UTF-8: whatever a store can save it can compare, as the first value at a
    // key and as the second one. A store that writes text writes such bytes as U+FFFD, so the line reads
    // back the text its value is written as.
    auto backend = store();
    struct Pair {
        const char* what;
        json        first;
        json        second;
    };
    const auto deep     = too_deep("1");
    const auto large    = many_integers(600000, 0);
    const auto repeated = json::parse(R"({"k":1,"k":2})");
    const auto bytes    = not_utf8("bad");
    const std::vector<Pair> pairs = {
        {"nested 300 deep, stored first", deep, json("plain")},
        {"nested 300 deep, stored second", json("plain"), deep},
        {"two values nested 300 deep", deep, too_deep("2")},
        {"600000 integers, stored first", large, json("plain")},
        {"600000 integers, stored second", json("plain"), large},
        {"two arrays of 600000 integers", large, many_integers(600000, -1)},
        {"a repeated member name, stored first", repeated, json("plain")},
        {"a repeated member name, stored second", json("plain"), repeated},
        {"two values with a repeated member name", repeated, json::parse(R"({"k":1,"k":3})")},
        {"bytes that are not UTF-8, stored first", bytes, json("plain")},
        {"bytes that are not UTF-8, stored second", json("plain"), bytes},
        {"two values with bytes that are not UTF-8", bytes, not_utf8("worse")},
    };
    std::uint64_t version = 10;
    for (const auto& pair : pairs) {
        const auto first  = "first-" + std::to_string(version);
        const auto second = "second-" + std::to_string(version);
        EXPECT_NO_THROW(backend->save(cp_json(first, pair.first, version))) << pair.what;
        EXPECT_NO_THROW(backend->save(cp_json(second, pair.second, version))) << pair.what;
        if (const auto loaded = backend->load_by_id(first)) {
            EXPECT_EQ(x_text(*loaded), pair.first.dump()) << pair.what;
        } else {
            ADD_FAILURE() << pair.what << ": no checkpoint " << first;
        }
        if (const auto loaded = backend->load_by_id(second)) {
            EXPECT_EQ(x_text(*loaded), pair.second.dump()) << pair.what;
        } else {
            ADD_FAILURE() << pair.what << ": no checkpoint " << second;
        }
        ++version;
    }
}

TEST_P(BlobVariants, NumbersOfAnotherKindOrSignAndMembersInAnotherOrderAreOtherValues) {
    // 1 and 1.0, 0.0 and -0.0, and two objects with their members in another order are other values: the
    // second line reads back its own. A signed and an unsigned integer of one value are the same value.
    auto backend = store();
    struct Pair {
        const char* what;
        json        first;
        json        second;
        bool        same;
    };
    const std::vector<Pair> pairs = {
        {"1 and 1.0", json(1), json(1.0), false},
        {"0.0 and -0.0", json(0.0), json(-0.0), false},
        {"members in another order", json::parse(R"({"a":1,"b":[1,2]})"), json::parse(R"({"b":[1,2],"a":1})"),
         false},
        {"a signed and an unsigned integer of one value", json(5LL), json(5ULL), true},
    };
    std::uint64_t version = 20;
    for (const auto& pair : pairs) {
        const auto first  = "first-" + std::to_string(version);
        const auto second = "second-" + std::to_string(version);
        const auto before = blob_count_of(*store());
        backend->save(cp_json(first, pair.first, version));
        backend->save(cp_json(second, pair.second, version));
        const auto after = blob_count_of(*store());
        if (before && after) EXPECT_EQ(*after - *before, pair.same ? 1U : 2U) << pair.what;
        const auto first_value  = x_value(saved(first));
        const auto second_value = x_value(saved(second));
        EXPECT_EQ(first_value.dump(), pair.first.dump()) << pair.what;
        EXPECT_EQ(second_value.dump(), pair.second.dump()) << pair.what;
        if (pair.first.is_number()) {
            EXPECT_EQ(first_value.is_number_float(), pair.first.is_number_float()) << pair.what;
            EXPECT_EQ(second_value.is_number_float(), pair.second.is_number_float()) << pair.what;
        }
        if (pair.first.is_number_float()) {
            EXPECT_EQ(std::signbit(first_value.get<double>()), std::signbit(pair.first.get<double>())) << pair.what;
            EXPECT_EQ(std::signbit(second_value.get<double>()), std::signbit(pair.second.get<double>())) << pair.what;
        }
        ++version;
    }
}

TEST_P(BlobVariants, AThirdValueWithTheCanonicalFormOfTheSecondButAnotherTextReadsItsOwnText) {
    auto       backend = store();
    const auto first   = json::parse(R"({"k":0})");
    const auto second  = json::parse(R"({"x":[1.0],"y":2})");
    const auto third   = json::parse(R"({"y":2,"x":[1]})");
    ASSERT_EQ(neograph::detail::canonical_json_bytes(second), neograph::detail::canonical_json_bytes(third));
    ASSERT_NE(second.dump(), third.dump());
    backend->save(cp_json("a", first));
    backend->save(cp_json("b", second));
    backend->save(cp_json("c", third));
    EXPECT_EQ(x_text(saved("a")), first.dump());
    EXPECT_EQ(x_text(saved("b")), second.dump());
    EXPECT_EQ(x_text(saved("c")), third.dump());
    expect_blob_count(*backend, 3U);
    if (is_sqlite() || is_postgres()) {
        EXPECT_EQ(variant_rows(), 2);
        EXPECT_EQ(stored_shape("b")["blob_variants"]["x"], json(text_id_of(second.dump())));
        EXPECT_EQ(stored_shape("c")["blob_variants"]["x"], json(text_id_of(third.dump())));
    }
}

TEST_P(BlobVariants, ASaveOverAStoredTextThatIsNotJsonFailsWithTheTypedErrorAndStoresNothing) {
    // The text at a value's base key is not JSON text (the row was damaged after the store wrote it). A save of
    // another checkpoint at that key is refused with the store's typed error, which names the key; nothing of the
    // save is stored (no checkpoint row, no second value) and the damaged row is not rewritten. Neither store
    // compares against anything else in its place (the JSONB projection of the PostgreSQL row included).
    if (!is_sqlite() && !is_postgres()) GTEST_SKIP() << "the in-memory store has no stored form";
    auto              backend = store();
    const auto        first   = json::parse(R"({"k":1})");
    const auto        second  = json::parse(R"({"k":2})");
    const std::string damaged = R"({"k":)";
    const std::string where   = " WHERE thread_id = 't' AND channel = 'x' AND version = 7";
    backend->save(cp_json("a", first));
    raw_exec("UPDATE neograph_checkpoint_blobs SET blob_data = '" + damaged + "'" + where,
             "UPDATE neograph_checkpoint_blobs SET blob_text = '" + damaged + "'" + where);
    bool refused = false;
    try {
        backend->save(cp_json("b", second));
    } catch (const CheckpointStoredValueDamaged& error) {
        refused = true;
        EXPECT_EQ(error.thread_id(), "t");
        EXPECT_EQ(error.channel(), "x");
        EXPECT_EQ(error.version(), 7);
    }
    EXPECT_TRUE(refused) << "the save over a damaged row was not refused with the typed error";
    EXPECT_FALSE(backend->load_by_id("b")) << "a checkpoint of the refused save was stored";
    EXPECT_EQ(variant_rows(), 0);
    EXPECT_EQ(without_newline(raw_rows("SELECT blob_data FROM neograph_checkpoint_blobs" + where,
                                       "SELECT blob_text FROM neograph_checkpoint_blobs" + where)),
              damaged);
}

TEST_P(BlobVariants, ARowWithoutItsTextIsTheValueItsJsonbTextParsesTo) {
    // A row of the PostgreSQL store written before blob_text existed has only its JSONB, which keeps neither the order
    // of members, nor repeated names, nor the sign of a zero, nor the spelling of a number. Its value is what its
    // JSONB text parses to. A save is the same value as such a row only when the ordered, typed comparison says so
    // against that value, and only then does the row take the text of the save; any other value is stored beside the
    // row, which is left as it is. For each pair the first line saves its value, the row loses its text (or holds the
    // JSONB an earlier writer stored), and a second line saves the second value at the same key.
    if (!is_postgres()) GTEST_SKIP() << "only the PostgreSQL store has rows without their text";
    auto backend = store();
    struct Pair {
        const char* what;
        json        first;
        const char* earlier_jsonb;  // the JSONB an earlier writer stored for the first value, or nullptr
        json        second;
        std::string first_reads;    // after the second save
        std::string second_reads;
        int         beside;         // values the second save stores beside the row
        std::string row_text;       // the row's text after the second save
    };
    const std::vector<Pair> pairs = {
        {"members in another order", json::parse(R"({"a":2,"b":1})"), nullptr, json::parse(R"({"b":1,"a":2})"),
         R"({"a":2,"b":1})", R"({"b":1,"a":2})", 1, "NULL"},
        {"a repeated name in the second value", json::parse(R"({"a":2})"), nullptr, json::parse(R"({"a":1,"a":2})"),
         R"({"a":2})", R"({"a":2})", 0, R"({"a":2})"},
        {"a repeated name reorders against jsonb", json::parse(R"({"b":1,"a":2,"b":3})"), nullptr,
         json::parse(R"({"b":1,"a":2,"b":3})"), R"({"a":2,"b":3})", R"({"b":3,"a":2})", 1, "NULL"},
        {"0.0 and -0.0", json(0.0), nullptr, json(-0.0), json(0.0).dump(), json(-0.0).dump(), 1, "NULL"},
        {"an integer and a real of one value", json(1), nullptr, json(1.0), "1", json(1.0).dump(), 1, "NULL"},
        {"a large integer and the real of its value", json(100000000000000000ULL), nullptr, json(1e17),
         "100000000000000000", json(1e17).dump(), 1, "NULL"},
        {"a large real and the integer of its value", json(1e17), nullptr, json(100000000000000000ULL),
         json(1e17).dump(), "100000000000000000", 1, "NULL"},
        {"two spellings of one real", json(1.5), "1.50", json(1.5), json(1.5).dump(), json(1.5).dump(), 0,
         json(1.5).dump()},
        {"one integer written signed and unsigned", json(5LL), nullptr, json(5ULL), "5", "5", 0, "5"},
    };
    std::uint64_t version = 30;
    for (const auto& pair : pairs) {
        const auto v      = std::to_string(version);
        const auto first  = "first-" + v;
        const auto second = "second-" + v;
        const auto where  = " WHERE thread_id = 't' AND channel = 'x' AND version = " + v;
        backend->save(cp_json(first, pair.first, version));
        raw_exec("", pair.earlier_jsonb
                         ? "UPDATE neograph_checkpoint_blobs SET blob_text = NULL, blob_data = '" +
                               std::string(pair.earlier_jsonb) + "'::jsonb" + where
                         : "UPDATE neograph_checkpoint_blobs SET blob_text = NULL" + where);
        const auto jsonb        = without_newline(raw_rows("", "SELECT blob_data::text FROM neograph_checkpoint_blobs" + where));
        const auto first_before = x_text(saved(first));
        const auto beside       = variant_rows();
        backend->save(cp_json(second, pair.second, version));
        const auto first_after  = x_text(saved(first));
        const auto second_reads = x_text(saved(second));
        const auto row_text     = without_newline(raw_rows("", "SELECT blob_text FROM neograph_checkpoint_blobs" + where));
        std::cout << "row without text | " << pair.what << " | first saved " << pair.first.dump() << " | JSONB "
                  << jsonb << " | first line reads " << first_before << " before, " << first_after
                  << " after | second saved " << pair.second.dump() << ", reads " << second_reads << " | beside "
                  << variant_rows() - beside << " | row text " << row_text << "\n";
        EXPECT_EQ(first_after, pair.first_reads) << pair.what;
        EXPECT_EQ(first_after, first_before) << pair.what << ": the first line reads what it read before";
        EXPECT_EQ(second_reads, pair.second_reads) << pair.what;
        EXPECT_EQ(variant_rows() - beside, pair.beside) << pair.what;
        EXPECT_EQ(row_text, pair.row_text) << pair.what;
        if (pair.second.is_number())
            EXPECT_EQ(x_value(saved(second)).is_number_float(), pair.second.is_number_float()) << pair.what;
        ++version;
    }
}

TEST_P(BlobVariants, ARowWithoutItsTextThatIsSavedWithTheValueItReadsTakesTheTextOnceAndNothingMore) {
    // The common case: a line loads a checkpoint whose row has no text and saves its value again unchanged. The value
    // it read is the value the row's JSONB parses to, so the row takes the text once, no second value is stored, and a
    // later save of the same value stores nothing.
    if (!is_postgres()) GTEST_SKIP() << "only the PostgreSQL store has rows without their text";
    auto backend = store();
    const auto where = std::string(" WHERE thread_id = 't' AND channel = 'x' AND version = 7");
    backend->save(cp_json("first", json::parse(R"({"b":[1,2],"a":{"y":1,"x":2}})")));
    raw_exec("", "UPDATE neograph_checkpoint_blobs SET blob_text = NULL" + where);
    const auto read = x_value(saved("first"));
    backend->save(make_cp("t", "next", "first", 1, {{"x", read, 7}}));
    EXPECT_EQ(variant_rows(), 0);
    EXPECT_EQ(stored_shape("next")["schema"], json(kShapeV1));
    EXPECT_EQ(raw_rows("", "SELECT blob_text FROM neograph_checkpoint_blobs" + where), read.dump() + "\n");
    EXPECT_EQ(x_text(saved("first")), read.dump());
    EXPECT_EQ(x_text(saved("next")), read.dump());
    const auto row_version = raw_rows("", "SELECT xmin::text FROM neograph_checkpoint_blobs" + where);
    backend->save(make_cp("t", "after", "next", 2, {{"x", read, 7}}));
    EXPECT_EQ(variant_rows(), 0);
    EXPECT_EQ(raw_rows("", "SELECT xmin::text FROM neograph_checkpoint_blobs" + where), row_version)
        << "the third save writes nothing to the row";
    EXPECT_EQ(x_text(saved("after")), read.dump());
}

TEST_P(BlobVariants, AChannelSavedWithAVersionAndNoValueReadsBackWithoutAValue) {
    // As on the SQL stores, a channel that has a version and no value reads back as it was saved, at a key
    // that holds another checkpoint's value and at a key that holds none.
    auto backend = store();
    backend->save(cp_x("t", "a", "root", "from a", 7));
    backend->save(make_cp("t", "b", "root", 0, {{"x", json(), 7, false}}));
    backend->save(make_cp("t", "c", "root", 0, {{"x", json(), 12, false}}));
    for (const char* id : {"b", "c"}) {
        const auto x = saved(id).channel_values["channels"]["x"];
        EXPECT_FALSE(x.contains("value")) << id << ": " << x.dump();
    }
    EXPECT_EQ(saved("b").channel_values["channels"]["x"]["version"], json(7));
    // Its other members are kept too, whatever their names.
    Checkpoint d       = make_cp("t", "d", "root", 0, {});
    const auto channel = json{{"version", 7}, {"variant", 1}, {"note", "kept"}};
    d.channel_values   = json{{"channels", json{{"x", channel}}}, {"global_version", 7}};
    backend->save(d);
    EXPECT_EQ(saved("d").channel_values["channels"]["x"].dump(), channel.dump());
    EXPECT_EQ(x_of(saved("a")), "from a");
}

// ── The comparison alone ───────────────────────────────────────────────────

namespace {

bool same(const json& left, const json& right) {
    return neograph::graph::detail::checkpoint_blob_values_equal(left, right);
}
bool same_text(const char* left, const char* right) { return same(json::parse(left), json::parse(right)); }

// An array nested `depth` deep with `leaf` at the bottom, built in its own document through the handles of
// the JSON type (no parse, no copy, no recursion).
json nested_arrays(std::size_t depth, std::int64_t leaf) {
    neograph::detail::JsonBuilder b;
    auto                          root = b.array();
    auto                          at   = root;
    for (std::size_t level = 1; level < depth; ++level) {
        auto child = b.array();
        b.push(at, child);
        at = child;
    }
    b.push(at, b.make(leaf));
    return std::move(b).finish(root);
}

}  // namespace

TEST(BlobVariantsSameValue, NullAndBooleansAreTheSameOnlyAsThemselves) {
    EXPECT_TRUE(same(json(), json(nullptr)));
    EXPECT_TRUE(same(json(true), json(true)));
    EXPECT_TRUE(same(json(false), json(false)));
    EXPECT_FALSE(same(json(true), json(false)));
    EXPECT_FALSE(same(json(), json(false)));
    EXPECT_FALSE(same(json(false), json(0)));
    EXPECT_FALSE(same(json(), json::object()));
    EXPECT_FALSE(same(json(), json("null")));
}

TEST(BlobVariantsSameValue, AnIntegerAndARealAreOtherValuesEvenWhenTheNumberIsEqual) {
    EXPECT_FALSE(same(json(1), json(1.0)));
    EXPECT_FALSE(same(json(1ULL), json(1.0)));
    EXPECT_FALSE(same(json(0), json(0.0)));
    EXPECT_FALSE(same_text("[1]", "[1.0]"));
    EXPECT_FALSE(same_text("100000000000000000", "1e17"));
    EXPECT_FALSE(same_text(R"({"n":2})", R"({"n":2.0})"));
}

TEST(BlobVariantsSameValue, TwoIntegersAreTheSameWhenTheyHaveTheSameValueWhateverTheirSignedness) {
    EXPECT_TRUE(same(json(5LL), json(5ULL)));
    EXPECT_TRUE(same(json(5ULL), json(5LL)));
    EXPECT_TRUE(same(json(0LL), json(0ULL)));
    EXPECT_TRUE(same(json(std::numeric_limits<std::int64_t>::max()),
                     json(static_cast<unsigned long long>(std::numeric_limits<std::int64_t>::max()))));
    EXPECT_TRUE(same(json(-7LL), json(-7LL)));
    EXPECT_FALSE(same(json(-1LL), json(std::numeric_limits<unsigned long long>::max())));
    EXPECT_FALSE(same(json(std::numeric_limits<unsigned long long>::max()), json(-1LL)));
    EXPECT_FALSE(same(json(5LL), json(6ULL)));
    EXPECT_FALSE(same(json(-5LL), json(5ULL)));
}

TEST(BlobVariantsSameValue, TwoRealsAreTheSameOnlyWhenTheirBitsAreEqual) {
    EXPECT_TRUE(same(json(1.5), json(1.5)));
    EXPECT_TRUE(same(json(-0.0), json(-0.0)));
    EXPECT_FALSE(same(json(0.0), json(-0.0)));
    EXPECT_FALSE(same(json(-0.0), json(0.0)));
    EXPECT_FALSE(same(json(0.1 + 0.2), json(0.3)));
    EXPECT_FALSE(same(json(1.0), json(std::nextafter(1.0, 2.0))));
}

TEST(BlobVariantsSameValue, StringsAreTheSameWhenTheirBytesAre) {
    EXPECT_TRUE(same(json("text"), json("text")));
    EXPECT_TRUE(same(json(""), json("")));
    EXPECT_FALSE(same(json("text"), json("texts")));
    EXPECT_FALSE(same(json("text"), json("tExt")));
    EXPECT_TRUE(same(json(std::string("a\0b", 3)), json(std::string("a\0b", 3))));
    EXPECT_FALSE(same(json(std::string("a\0b", 3)), json(std::string("a\0c", 3))));
    EXPECT_FALSE(same(json(std::string("a\0b", 3)), json("a")));
    EXPECT_FALSE(same(json("\xc3\xa9"), json("e\xcc\x81"))) << "composed and decomposed are other strings";
    EXPECT_TRUE(same_text(R"("é")", "\"\xc3\xa9\"")) << "an escape is the character it names";
    EXPECT_TRUE(same(not_utf8("bad"), not_utf8("bad")));
    EXPECT_FALSE(same(not_utf8("bad"), not_utf8("bat")));
    EXPECT_FALSE(same(json("1"), json(1)));
}

TEST(BlobVariantsSameValue, ArraysAreTheSameElementByElementInOrder) {
    EXPECT_TRUE(same_text("[]", "[]"));
    EXPECT_TRUE(same_text("[[1],[2,[3]]]", "[[1],[2,[3]]]"));
    EXPECT_FALSE(same_text("[]", "{}"));
    EXPECT_FALSE(same_text("[1,2]", "[2,1]"));
    EXPECT_FALSE(same_text("[1,2]", "[1,2,3]"));
    EXPECT_FALSE(same_text("[1,2,3]", "[1,2,4]")) << "the last element";
    EXPECT_FALSE(same_text("[[1],[2,[3]]]", "[[1],[2,[4]]]"));
    EXPECT_FALSE(same_text("[[1],[2]]", "[[1],[2],[]]"));
    EXPECT_FALSE(same_text("[[1,2],[3]]", "[[1],[2,3]]"));
}

TEST(BlobVariantsSameValue, ObjectsAreTheSameMemberByMemberInOrderByNameAndValue) {
    EXPECT_TRUE(same_text("{}", "{}"));
    EXPECT_TRUE(same_text(R"({"a":1,"b":{"c":[true]}})", R"({"a":1,"b":{"c":[true]}})"));
    EXPECT_FALSE(same_text(R"({"a":1,"b":2})", R"({"b":2,"a":1})"));
    EXPECT_FALSE(same_text(R"({"a":1,"b":2})", R"({"a":1,"c":2})")) << "the name of the last member";
    EXPECT_FALSE(same_text(R"({"a":1,"b":2})", R"({"a":1,"b":3})")) << "the value of the last member";
    EXPECT_FALSE(same_text(R"({"a":1})", R"({"a":1,"b":2})"));
    EXPECT_FALSE(same_text(R"({"a":{"x":1,"y":2}})", R"({"a":{"y":2,"x":1}})"));
    EXPECT_FALSE(same_text(R"({"a":null})", "{}"));
    EXPECT_FALSE(same_text(R"({"a":1})", R"(["a",1])"));
}

TEST(BlobVariantsSameValue, RepeatedNamesAreComparedAsTheMembersTheyAreInTheirPositions) {
    EXPECT_TRUE(same_text(R"({"a":1,"a":2})", R"({"a":1,"a":2})"));
    EXPECT_FALSE(same_text(R"({"a":1,"a":1})", R"({"a":1,"b":5})"));
    EXPECT_FALSE(same_text(R"({"a":1,"b":5})", R"({"a":1,"a":1})"));
    EXPECT_FALSE(same_text(R"({"a":1,"a":2})", R"({"a":1,"a":3})")) << "the second of two members named a";
    EXPECT_FALSE(same_text(R"({"a":1,"a":2})", R"({"a":2,"a":1})"));
    EXPECT_TRUE(same_text(R"({"a":1,"a":1,"b":2})", R"({"a":1,"b":2,"b":2})"));
    EXPECT_TRUE(same_text(R"({"a":1,"b":2,"b":2})", R"({"a":1,"a":1,"b":2})"));
    EXPECT_FALSE(same_text(R"({"a":1,"b":2,"a":3})", R"({"b":2,"a":3})")) << "first-appearance order preserved";
    EXPECT_FALSE(same_text(R"({"x":0,"a":1,"a":2,"y":0})", R"({"x":0,"a":1,"a":3,"y":0})")) << "in the middle";
    EXPECT_FALSE(same_text(R"({"x":0,"a":1,"a":2})", R"({"x":0,"a":1,"a":3})")) << "at the end";
    EXPECT_FALSE(same_text(R"({"a":{"k":1,"k":2}})", R"({"a":{"k":1,"k":3}})")) << "nested";
}

TEST(BlobVariantsSameValue, AValueNested200000DeepIsComparedWithoutOverflowingTheStack) {
    const auto first = nested_arrays(200000, 1);
    EXPECT_TRUE(same(first, nested_arrays(200000, 1)));
    EXPECT_FALSE(same(first, nested_arrays(200000, 2))) << "the leaf at the bottom differs";
    EXPECT_FALSE(same(first, nested_arrays(199999, 1)));
}

namespace {

// An object nested `depth` deep ({"k":{"k":...{"leaf":leaf}}}), built through the handles of the JSON type.
json nested_objects(std::size_t depth, std::int64_t leaf) {
    neograph::detail::JsonBuilder b;
    auto                          root = b.object();
    auto                          at   = root;
    for (std::size_t level = 1; level < depth; ++level) {
        auto child = b.object();
        b.add(at, "k", child);
        at = child;
    }
    b.add(at, "leaf", b.make(leaf));
    return std::move(b).finish(root);
}

// [inner, tail]: the comparison reaches tail after it has closed every frame of inner.
json then(const json& inner, const char* tail) {
    json pair = json::array();
    pair.push_back(inner);
    pair.push_back(tail);
    return pair;
}

}  // namespace

TEST(BlobVariantsSameValue, ValuesAsDeepAsTheFramesOfTheFunctionAndDeeperCompareAsAnyOther) {
    // The first levels of the walk have frames in the function, deeper ones on the heap: values one level short of
    // that depth, at it, and one and two deeper compare as any value does.
    const std::size_t inline_frames = neograph::graph::detail::kCheckpointBlobCompareInlineFrames;
    for (const std::size_t depth : {inline_frames - 1, inline_frames, inline_frames + 1, inline_frames + 2}) {
        const auto at = "nested " + std::to_string(depth);
        EXPECT_TRUE(same(nested_arrays(depth, 1), nested_arrays(depth, 1))) << at;
        EXPECT_FALSE(same(nested_arrays(depth, 1), nested_arrays(depth, 2))) << at << ": the leaf";
        EXPECT_FALSE(same(nested_arrays(depth, 1), nested_arrays(depth + 1, 1))) << at;
        EXPECT_TRUE(same(nested_objects(depth, 1), nested_objects(depth, 1))) << at;
        EXPECT_FALSE(same(nested_objects(depth, 1), nested_objects(depth, 2))) << at << ": the leaf";
        EXPECT_FALSE(same(nested_objects(depth, 1), nested_objects(depth + 1, 1))) << at;
        EXPECT_TRUE(same(then(nested_arrays(depth, 1), "tail"), then(nested_arrays(depth, 1), "tail"))) << at;
        EXPECT_FALSE(same(then(nested_arrays(depth, 1), "tail"), then(nested_arrays(depth, 1), "tall")))
            << at << ": after the deepest frames close";
        EXPECT_FALSE(same(then(nested_objects(depth, 1), "tail"), then(nested_objects(depth, 1), "tall")))
            << at << ": after the deepest frames close";
    }
}

TEST(BlobVariantsSameValue, ValuesWithoutACanonicalFormAreComparedWithoutThrowing) {
    EXPECT_NO_THROW(EXPECT_TRUE(same(too_deep("1"), too_deep("1"))));
    EXPECT_NO_THROW(EXPECT_FALSE(same(too_deep("1"), too_deep("2"))));
    EXPECT_NO_THROW(EXPECT_FALSE(same(too_deep("1"), json("plain"))));
    EXPECT_NO_THROW(EXPECT_TRUE(same(many_integers(600000, 0), many_integers(600000, 0))));
    EXPECT_NO_THROW(EXPECT_FALSE(same(many_integers(600000, 0), many_integers(600000, -1))));
    EXPECT_NO_THROW(EXPECT_FALSE(same(not_utf8("bad"), json("plain"))));
    EXPECT_NO_THROW(EXPECT_FALSE(same(json::parse(R"({"k":1,"k":2})"), json("plain"))));
}

TEST_P(BlobVariants, ASavedAgainIdTakesItsNewValueAndLeavesWhatContinuedIt) {
    // Saving an id the thread holds replaces that checkpoint. Its child kept the address it had.
    auto backend = store();
    backend->save(cp_x("t", "c1", "", "before", 3));
    backend->save(make_cp("t", "c2", "c1", 1, {{"x", "before", 3}, {"y", "y", 4}}));
    backend->save(cp_x("t", "c1", "", "after", 3));
    EXPECT_EQ(x_of(saved("c1")), "after");
    EXPECT_EQ(x_of(saved("c2")), "before") << "a checkpoint is not rewritten by the replacement of its parent";
    EXPECT_EQ(backend->list("t").size(), 2U);
    // A child saved after the replacement that keeps the old value reads the old value.
    backend->save(make_cp("t", "c3", "c1", 1, {{"x", "before", 3}, {"y", "y3", 5}}));
    EXPECT_EQ(x_of(saved("c3")), "before");
}

TEST_P(BlobVariants, ASavedAgainIdGoesBackToTheFirstValueWhenItHoldsItAgain) {
    auto backend = store();
    backend->save(cp_x("t", "a", "root", "first", 5));
    backend->save(cp_x("t", "b", "root", "second", 5));
    EXPECT_EQ(x_of(saved("b")), "second");
    backend->save(cp_x("t", "b", "root", "first", 5));
    EXPECT_EQ(x_of(saved("b")), "first");
    if (is_sqlite() || is_postgres())
        EXPECT_EQ(stored_shape("b")["schema"], json(kShapeV1)) << "no second value: stored as before";
}

TEST_P(BlobVariants, DeletingAThreadRemovesItsSecondValuesAndOnlyThose) {
    auto backend = store();
    backend->save(cp_x("t", "a", "root", "from a", 7));
    backend->save(cp_x("t", "b", "root", "from b", 7));
    backend->save(cp_x("other", "o1", "root", "o a", 7));
    backend->save(cp_x("other", "o2", "root", "o b", 7));
    expect_blob_count(*backend, 4U);
    backend->delete_thread("t");
    expect_blob_count(*backend, 2U);
    EXPECT_FALSE(backend->load_by_id("b"));
    EXPECT_EQ(x_of(saved("o1")), "o a");
    EXPECT_EQ(x_of(saved("o2")), "o b");
    if (is_sqlite() || is_postgres()) {
        EXPECT_EQ(variant_rows("thread_id = 't'"), 0);
        EXPECT_EQ(variant_rows("thread_id = 'other'"), 1);
    }
    // The thread starts again from nothing: its old second values do not come back.
    backend->save(cp_x("t", "c", "root", "from c", 7));
    EXPECT_EQ(x_of(saved("c")), "from c");
    expect_blob_count(*backend, 3U);
}

TEST_P(BlobVariants, ASecondValueSurvivesOpeningTheStoreAgain) {
    if (!is_sqlite() && !is_postgres()) GTEST_SKIP() << "the in-memory store does not outlive its object";
    store()->save(cp_x("t", "a", "root", "from a", 7));
    store()->save(cp_x("t", "b", "root", "from b", 7));
    auto again = test_support::open_backend(GetParam(), sqlite_path());
    EXPECT_EQ(x_of(*again->load_by_id("a")), "from a");
    EXPECT_EQ(x_of(*again->load_by_id("b")), "from b");
    EXPECT_EQ(x_of(*again->load_latest("t")), "from b");
    expect_blob_count(*again, 2U);
}

// ── Every write path ───────────────────────────────────────────────────────

TEST_P(BlobVariants, AnAsyncSaveKeepsASecondValueToo) {
    auto backend = store();
    neograph::async::run_sync(backend->save_async(cp_x("t", "a", "root", "from a", 7)));
    neograph::async::run_sync(backend->save_async(cp_x("t", "b", "root", "from b", 7)));
    neograph::async::run_sync(
        backend->save_async(make_cp("t", "b2", "b", 1, {{"x", "from b", 7}, {"y", "y2", 8}})));
    neograph::async::run_sync(backend->save_async(cp_json("c", json::parse(R"({"k":[1,2]})"))));
    neograph::async::run_sync(backend->save_async(cp_json("d", json::parse(R"({"k":[1,3]})"))));
    EXPECT_EQ(x_of(saved("a")), "from a");
    EXPECT_EQ(x_of(saved("b")), "from b");
    EXPECT_EQ(x_of(saved("b2")), "from b") << "a checkpoint that continues b holds b's value";
    EXPECT_EQ(x_text(saved("d")), json::parse(R"({"k":[1,3]})").dump());
    if (is_sqlite() || is_postgres()) {
        EXPECT_EQ(stored_shape("b2")["schema"], json(kShapeV2));
        EXPECT_EQ(stored_shape("b2")["blob_variants"]["x"], stored_shape("b")["blob_variants"]["x"]);
    }
}

TEST_P(BlobVariants, AFencedSaveKeepsASecondValueToo) {
    auto                       backend = store();
    const CheckpointWriteFence fence{"scope-blob-variants", "run-1", 1};
    backend->save(cp_x("t", "a", "root", "from a", 7), fence);
    backend->save(cp_x("t", "b", "root", "from b", 7), fence);
    neograph::async::run_sync(backend->save_async(cp_x("t", "c", "root", "from c", 7), fence));
    EXPECT_EQ(x_of(saved("a")), "from a");
    EXPECT_EQ(x_of(saved("b")), "from b");
    EXPECT_EQ(x_of(saved("c")), "from c");
    expect_blob_count(*backend, 3U);
}

TEST_P(BlobVariants, AStepCommitKeepsASecondValueToo) {
    // A step commit stores the checkpoint and clears the pending writes of its parent, in one write where
    // the store can; the blocking and the awaitable form, with a fence and without.
    auto                       backend = store();
    const CheckpointWriteFence fence{"scope-blob-variants", "run-step", 1};
    backend->save(cp_x("t", "root", "", "root", 1));
    PendingWrite write;
    write.task_id   = "s1:n";
    write.task_path = "s1:n";
    write.node_name = "n";
    write.writes    = json::array({json{{"channel", "x"}, {"value", "w"}}});
    write.command   = json();
    write.sends     = json::array();
    write.step      = 1;
    write.timestamp = 1;
    backend->put_writes("t", "root", write);
    backend->commit_step(cp_x("t", "a", "root", "from a", 7), nullptr, "root");
    backend->commit_step(cp_x("t", "b", "root", "from b", 7), nullptr, "root", fence);
    neograph::async::run_sync(backend->commit_step_async(cp_x("t", "c", "root", "from c", 7), nullptr, "root"));
    neograph::async::run_sync(
        backend->commit_step_async(cp_x("t", "d", "root", "from d", 7), nullptr, "root", fence));
    for (const char* id : {"a", "b", "c", "d"}) EXPECT_EQ(x_of(saved(id)), std::string("from ") + id);
    EXPECT_TRUE(backend->get_writes("t", "root").empty());
    expect_blob_count(*backend, 5U);
}

namespace {

// A checkpoint of a managed-budget thread: the engine's bank state beside channel x.
Checkpoint managed_cp(const ManagedBudgetLeaseScope& scope, const std::string& id, const std::string& parent,
                      std::int64_t step, const std::string& value, std::uint64_t version) {
    Checkpoint cp = make_cp(scope.thread_id, id, parent, step, {{"x", value, version}});
    cp.channel_values["provider_managed_budget"] = json{
        {"data",
         json{
             {"schema", "neograph.graph-managed-bank/v1"},
             {"charged", std::uint64_t{0}},
             {"reserved", std::uint64_t{0}},
             {"provider_effects", json::array()},
             {"reports", neograph::provider_codec::encode_usage(sp::Usage{})},
             {"has_report", false},
             {"ceiling", scope.original_ceiling},
             {"owner_scope", scope.owner_scope},
             {"thread_id", scope.thread_id},
             {"graph_identity", scope.graph_identity},
         }},
    };
    return cp;
}

}  // namespace

TEST_P(BlobVariants, AManagedPublicationKeepsASecondValueAndItsSourceCheckReadsIt) {
    // A managed-budget publication reads its checkpoint back and compares it with what it was given, and the
    // next lease compares its source checkpoint the same way: both read the address the row names.
    // The journal of a managed thread outlives drop_schema on PostgreSQL, so every run names a thread of its own.
    ManagedBudgetLeaseScope scope;
    scope.owner_scope      = test_support::unique_temp_name("scope-blob-variants-managed-");
    scope.thread_id        = test_support::unique_temp_name("managed-blob-variants-");
    scope.graph_identity   = "managed-blob-variants-graph";
    scope.original_ceiling = 500;
    auto       backend = store();
    const auto first   = managed_cp(scope, "m1", "", 0, "from m1", 7);
    const auto second  = managed_cp(scope, "m2", "m1", 1, "from m2", 7);
    auto       lease   = backend->acquire_managed_budget_lease(scope, "", "");
    backend->commit_step(first, lease, "");
    backend->commit_step(second, lease, "m1");
    EXPECT_EQ(lease->head_checkpoint_id(), "m2");
    EXPECT_EQ(x_of(saved("m1")), "from m1");
    EXPECT_EQ(x_of(saved("m2")), "from m2");
    backend->release_managed_budget_lease(lease);
    auto next = backend->acquire_managed_budget_lease(scope, "m2", managed_budget_checkpoint_commitment(second));
    ASSERT_NE(next, nullptr);
    EXPECT_EQ(next->head_checkpoint_id(), "m2");
}

TEST_P(BlobVariants, AnEngineRunWithoutResumeIfExistsOnAUsedThreadReadsItsOwnValuesOnEveryStore) {
    // The store-level form of the fix under the engine: a second run on a thread that has checkpoints counts its
    // versions from 0 again, and its checkpoints read its own values.
    auto backend = store();
    auto engine  = linear_engine(backend);
    for (const char* turn : {"t1", "t2"}) {
        RunConfig run;
        run.thread_id = "t";
        run.input     = json{{"turn", turn}};
        ASSERT_EQ(engine->run(run).status(), RunStatus::Completed);
        const auto latest = backend->load_latest("t");
        ASSERT_TRUE(latest);
        EXPECT_EQ(latest->channel_values["channels"]["turn"]["value"], json(turn));
        const auto results = latest->channel_values["channels"]["results"]["value"];
        ASSERT_EQ(results.size(), 2U);
        EXPECT_EQ(results[0], json(std::string("first@") + turn));
    }
}

// ── What a save costs ──────────────────────────────────────────────────────

namespace {

// A checkpoint of thread "c" with channels a, b, c and d at versions 1 to 4; `differing` of them hold a value
// of their own, the others the values of every other checkpoint made here.
Checkpoint four_channels(const std::string& id, std::size_t differing) {
    std::vector<Chan> channels;
    const char*       names[] = {"a", "b", "c", "d"};
    for (std::size_t index = 0; index < 4; ++index) {
        const std::string value = index < differing ? id + "'s " + names[index] : std::string("shared ") + names[index];
        channels.push_back({names[index], value, index + 1});
    }
    return make_cp("c", id, "", 0, channels);
}

}  // namespace

TEST(BlobVariantsCost, ASaveWithCollidingChannelsRunsOneMoreStatementForEachOnSqlite) {
    test_support::UniqueTempDir dir{"ng-blob-variants-cost-collide-"};
    SqliteCheckpointStore       store(dir.file("collide.sqlite"));
    StatementCount              count(store);
    auto                        cost_of = [&](const Checkpoint& cp) {
        const auto before = count.now();
        store.save(cp);
        const auto after = count.now();
        return StatementCount::Counts{after.statements - before.statements, after.writes - before.writes};
    };
    const auto first = cost_of(four_channels("first", 0));
    const auto again = cost_of(four_channels("again", 0));
    const auto one   = cost_of(four_channels("one", 1));
    const auto three = cost_of(four_channels("three", 3));
    EXPECT_EQ(text_of({first, again, one, three}), "{7, 5} {7, 5} {8, 6} {10, 8} ")
        << "a save whose values are all at their base address runs the statements of the first; each channel "
           "with another value adds the insert of that value";
    EXPECT_EQ(store.load_by_id("one")->channel_values["channels"]["a"]["value"], json("one's a"));
    EXPECT_EQ(store.load_by_id("three")->channel_values["channels"]["c"]["value"], json("three's c"));
    EXPECT_EQ(store.load_by_id("three")->channel_values["channels"]["d"]["value"], json("shared d"));
}

TEST_P(BlobVariants, EachSaveRunsTheStatementsCountedHereOnPostgres) {
    // Every statement the store sends (BEGIN, the thread's lock, the save, COMMIT): a save whose values are all
    // at their base address sends one save statement; a save with any number of other values sends one more.
    if (!is_postgres()) GTEST_SKIP() << "counts the statements of the PostgreSQL store";
#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
    using Access = test_access::PostgresCheckpointStoreTestAccess;
    auto backend = store();
    auto cost_of = [&](const Checkpoint& cp) {
        const auto before = Access::statements_sent();
        backend->save(cp);
        return std::to_string(Access::statements_sent() - before) + " ";
    };
    std::string linear;
    for (const auto& cp : linear_history()) linear += cost_of(cp);
    EXPECT_EQ(linear, "4 4 4 4 ");
    std::string colliding;
    for (const auto& cp : {four_channels("first", 0), four_channels("again", 0), four_channels("one", 1),
                           four_channels("three", 3)})
        colliding += cost_of(cp);
    EXPECT_EQ(colliding, "4 4 5 5 ");
    EXPECT_EQ(saved("one").channel_values["channels"]["a"]["value"], json("one's a"));
    EXPECT_EQ(saved("three").channel_values["channels"]["c"]["value"], json("three's c"));
    EXPECT_EQ(saved("three").channel_values["channels"]["d"]["value"], json("shared d"));
    for (const auto& want : linear_history()) expect_same_channels(saved(want.id), want);
#endif
}

TEST(BlobVariantsCost, TheInMemoryStoreComparesTheValuesThatAnEngineRunKeepsAtTheirKey) {
    // How many comparisons of a value with the value at its key the in-memory store makes over a run that
    // continues its thread (three turns) and two runs that start again on it, and how many pairs of values
    // those comparisons walk.
    auto store  = std::make_shared<InMemoryCheckpointStore>();
    auto engine = linear_engine(store);
    for (const char* turn : {"t1", "t2", "t3"}) {
        RunConfig run;
        run.thread_id        = "t";
        run.resume_if_exists = true;
        run.input            = json{{"turn", turn}};
        ASSERT_EQ(engine->run(run).status(), RunStatus::Completed);
    }
    const auto continuing        = store->blob_comparisons_for_test();
    const auto continuing_walked = store->blob_values_walked_for_test();
    for (const char* turn : {"u1", "u2"}) {
        RunConfig run;
        run.thread_id = "t";
        run.input     = json{{"turn", turn}};
        ASSERT_EQ(engine->run(run).status(), RunStatus::Completed);
    }
    const auto all        = store->blob_comparisons_for_test();
    const auto all_walked = store->blob_values_walked_for_test();
    std::cout << "in-memory comparisons: continuing run " << continuing << " (" << continuing_walked
              << " pairs of values walked); with the runs that start again " << all << " (" << all_walked
              << " pairs walked)\n";
    RecordProperty("continuing_comparisons", std::to_string(continuing));
    RecordProperty("continuing_values_walked", std::to_string(continuing_walked));
    RecordProperty("all_comparisons", std::to_string(all));
    RecordProperty("all_values_walked", std::to_string(all_walked));
    // Pre-[8.O-K1] counts had continuing > 0; trusted parent lineage skips comparing
    // unchanged channels across continuing engine turns, while separate runs starting again
    // still compare at their base key.
    EXPECT_EQ(continuing, 0U);
    EXPECT_EQ(continuing_walked, 0U);
    EXPECT_GT(all, 0U);
    EXPECT_GE(all_walked, all) << "a comparison walks at least the pair it compares";
    const auto latest = store->load_latest("t");
    ASSERT_TRUE(latest);
    EXPECT_EQ(latest->channel_values["channels"]["turn"]["value"], json("u2"));
}

// ── What the comparison costs a save of the in-memory store ────────────────

namespace {

// The allocations the calling thread makes while a CountAllocations is alive: tests/allocation_family.cpp, which this
// program links, replaces the whole family of global allocation functions and counts into it.
using neograph::test::allocation::CountAllocations;

// A channel value shaped as an encoded message: an object that holds an array of objects, three levels.
json message_value(std::size_t index) {
    return json::parse(R"({"role":"user","parts":[{"type":"text","text":"turn )" + std::to_string(index) + R"("}]})");
}
// The value pairs one comparison of two such values walks.
constexpr std::uint64_t kMessageValuePairs = 6;

// A checkpoint of `channels` channels, each holding message_value at a version of its own.
Checkpoint message_channels(const std::string& id, const std::string& parent, std::size_t channels) {
    std::vector<Chan> list;
    for (std::size_t index = 0; index < channels; ++index)
        list.push_back({"c" + std::to_string(index), message_value(index), 1 + index});
    return make_cp("t", id, parent, parent.empty() ? 0 : 1, list);
}

// Whether the counter sees the store's allocations: it does when the store's library resolves operator new to this
// program's definition, which a build whose library binds its own allocation functions (a Windows DLL) does not.
bool allocations_of_the_store_are_counted() {
    InMemoryCheckpointStore store;
    const auto              checkpoint = message_channels("probe", "", 1);
    CountAllocations        count;
    store.save(checkpoint);
    return count.count() != 0;
}

}  // namespace

TEST(BlobVariantsCost, ASaveOfUnchangedChannelsComparesEachOnceInMemoryAndTheComparisonsAllocateNothing) {
    // A save sends every channel, changed or not; the in-memory store compares each with the value at its key. Per
    // save of a checkpoint whose N channels did not change: the comparisons, the value pairs they walk, the allocations
    // the comparisons make (the same comparisons made again on the same pairs of values, alone), and, for the record,
    // the allocations of the whole save through operator new (the JSON documents allocate through their own block
    // cache, which this count does not see).
    if (!allocations_of_the_store_are_counted()) GTEST_SKIP() << "this build's library does not use this program's operator new";
    std::string table = "N | comparisons | pairs walked | comparison allocations | save allocations through operator new\n";
    for (const std::size_t channels : {std::size_t{1}, std::size_t{16}, std::size_t{256}}) {
        InMemoryCheckpointStore store;
        store.save(message_channels("c0", "", channels));
        const auto next        = message_channels("c1", "c0", channels);
        const auto comparisons = store.blob_comparisons_for_test();
        const auto walked      = store.blob_values_walked_for_test();
        std::uint64_t save_allocations = 0;
        {
            CountAllocations count;
            store.save(next);
            save_allocations = count.count();
        }
        const auto compared = store.blob_comparisons_for_test() - comparisons;
        const auto pairs    = store.blob_values_walked_for_test() - walked;
        std::vector<json> left;
        std::vector<json> right;
        for (std::size_t index = 0; index < channels; ++index) {
            left.push_back(message_value(index));
            right.push_back(message_value(index));
        }
        std::uint64_t comparison_allocations = 0;
        bool          all_same               = true;
        {
            CountAllocations count;
            for (std::size_t index = 0; index < channels; ++index)
                all_same = neograph::graph::detail::checkpoint_blob_values_equal(left[index], right[index]) && all_same;
            comparison_allocations = count.count();
        }
        table += std::to_string(channels) + " | " + std::to_string(compared) + " | " + std::to_string(pairs) + " | " +
                 std::to_string(comparison_allocations) + " | " + std::to_string(save_allocations) + "\n";
        EXPECT_TRUE(all_same);
        EXPECT_EQ(compared, channels) << "one comparison for each unchanged channel";
        EXPECT_EQ(pairs, channels * kMessageValuePairs);
        EXPECT_EQ(comparison_allocations, 0U) << "a value nested three deep is compared in the function's own frames";
    }
    std::cout << "in-memory save of N unchanged channels:\n" << table;
    RecordProperty("memory_unchanged_channels_per_save", table);
}

TEST(BlobVariantsCost, AValueAsDeepAsTheFramesOfTheComparisonIsComparedWithoutAnAllocationAndADeeperOneWithThem) {
    if (!allocations_of_the_store_are_counted()) GTEST_SKIP() << "this build's library does not use this program's operator new";
    const std::size_t inline_frames = neograph::graph::detail::kCheckpointBlobCompareInlineFrames;
    const auto allocations = [](const json& left, const json& right) {
        bool          equal = false;
        std::uint64_t made  = 0;
        {
            CountAllocations count;
            equal = neograph::graph::detail::checkpoint_blob_values_equal(left, right);
            made  = count.count();
        }
        EXPECT_TRUE(equal);
        return made;
    };
    for (const std::size_t depth : {std::size_t{1}, inline_frames - 1, inline_frames}) {
        EXPECT_EQ(allocations(nested_arrays(depth, 1), nested_arrays(depth, 1)), 0U) << "arrays nested " << depth;
        EXPECT_EQ(allocations(nested_objects(depth, 1), nested_objects(depth, 1)), 0U) << "objects nested " << depth;
    }
    EXPECT_EQ(allocations(nested_arrays(inline_frames + 1, 1), nested_arrays(inline_frames + 1, 1)), 1U)
        << "one level deeper: one frame on the heap";
    EXPECT_EQ(allocations(nested_objects(inline_frames + 1, 1), nested_objects(inline_frames + 1, 1)), 1U);
}

namespace {
// Whether a store type has a public member that removes the values it keeps beside the first value of a key.
template <typename Store>
constexpr bool removes_other_values = requires(Store& store) { store.erase_other_values_for_test(); };
}  // namespace

TEST(BlobVariantsTestAccess, TheInstalledHeaderDeclaresNoMemberThatRemovesWhatTheInMemoryStoreKeeps) {
    EXPECT_FALSE(removes_other_values<InMemoryCheckpointStore>)
        << "test access that removes stored values is declared outside the installed headers";
}

// ── What this writer stores for a second value, and what an earlier reader does with it ──

TEST_P(BlobVariants, TheBytesStoredForASecondValueAreTheSecondSchemaAndOneRowAndAnEarlierReaderRefusesThem) {
    if (!is_sqlite() && !is_postgres()) GTEST_SKIP() << "the in-memory store has no stored form";
    auto       backend = store();
    const auto first   = cp_x("t", "a", "root", "from a", 7);
    const auto second  = cp_x("t", "b", "root", "from b", 7);
    backend->save(first);
    backend->save(second);
    // The checkpoint with the first value: the bytes the tree before the change wrote, which an earlier
    // reader reads.
    EXPECT_EQ(stored_shape_text("a"), checkpoint_storage_shape(first).dump());
    EXPECT_TRUE(earlier_reader_accepts(stored_shape("a")));
    // The checkpoint with the second value: its first-schema shape with another schema string and a fifth
    // member that names the id; nothing else in the row differs.
    json expected = checkpoint_storage_shape(second);
    expected["schema"]        = kShapeV2;
    expected["blob_variants"] = json{{"x", text_id_of("\"from b\"")}};
    EXPECT_EQ(stored_shape_text("b"), expected.dump());
    EXPECT_FALSE(earlier_reader_accepts(stored_shape("b")))
        << "a reader from before the second schema refuses it instead of reading the base value";
    // One row of second values: thread, channel, version, the id and the text of the value.
    EXPECT_EQ(raw_rows("SELECT thread_id, channel, version, digest, blob_data FROM neograph_checkpoint_blob_variants",
                       "SELECT thread_id, channel, version, digest, blob_text FROM neograph_checkpoint_blob_variants"),
              "t|x|7|" + text_id_of("\"from b\"") + "|\"from b\"\n");
    EXPECT_EQ(raw_rows("SELECT channel, version, blob_data FROM neograph_checkpoint_blobs",
                       "SELECT channel, version, blob_text FROM neograph_checkpoint_blobs"),
              "x|7|\"from a\"\n")
        << "the base address keeps the first value";
}

// ── A reader never falls back to the base value ────────────────────────────

TEST_P(BlobVariants, ASecondValueWhoseRowIsGoneNeverReadsAsTheBaseValue) {
    // The checkpoint's own value was stored as a second value and its row is then removed (through the test's own
    // connection, or the in-memory store's test access). Every read gives that store's missing-value outcome, never
    // the first value: the SQL stores refuse the checkpoint, the in-memory store reads null, as it does for a value
    // it does not hold.
    auto backend = store();
    backend->save(cp_x("t", "a", "root", "from a", 7));
    backend->save(cp_x("t", "b", "root", "from b", 7));
    if (is_sqlite() || is_postgres()) {
        raw_exec("DELETE FROM neograph_checkpoint_blob_variants", "DELETE FROM neograph_checkpoint_blob_variants");
        EXPECT_THROW((void)backend->load_by_id("b"), std::runtime_error);
        EXPECT_THROW((void)backend->load_latest("t"), std::runtime_error);
        EXPECT_THROW((void)backend->list("t"), std::runtime_error);
        EXPECT_ANY_THROW((void)neograph::async::run_sync(backend->load_by_id_async("b")));
        EXPECT_ANY_THROW((void)neograph::async::run_sync(backend->load_latest_async("t")));
        EXPECT_ANY_THROW((void)neograph::async::run_sync(backend->list_async("t", 10)));
    } else {
        auto* memory = dynamic_cast<InMemoryCheckpointStore*>(backend.get());
        ASSERT_NE(memory, nullptr);
        neograph::graph::detail::InMemoryCheckpointStoreTestAccess::erase_other_values(*memory);
        for (const auto& loaded : {saved("b"), *backend->load_latest("t"), backend->list("t").front(),
                                   *neograph::async::run_sync(backend->load_by_id_async("b"))})
            EXPECT_TRUE(loaded.channel_values["channels"]["x"]["value"].is_null())
                << loaded.channel_values["channels"]["x"].dump();
    }
    EXPECT_EQ(x_of(saved("a")), "from a") << "the checkpoint at the base address still reads";
}

TEST_P(BlobVariants, ABaseRowWrittenBeforeItsTextWasKeptIsComparedByTheValueOfItsJsonb) {
    // A row of the PostgreSQL store written before blob_text existed has only its JSONB: a save that reaches it
    // with the value its JSONB text parses to fills in the text and stores nothing more; a save with another value
    // gets a second value. The rows with a text are the other kind, which every other case of this
    // file reaches.
    if (!is_postgres()) GTEST_SKIP() << "only the PostgreSQL store has rows without their text";
    (void)store();
    raw_exec("", "INSERT INTO neograph_checkpoint_blobs (thread_id, channel, version, blob_data) "
                 "VALUES ('t', 'x', 7, '\"from old\"'::jsonb)");
    auto backend = store();
    backend->save(cp_x("t", "same", "root", "from old", 7));
    EXPECT_EQ(x_of(saved("same")), "from old");
    EXPECT_EQ(variant_rows(), 0);
    EXPECT_EQ(stored_shape("same")["schema"], json(kShapeV1));
    EXPECT_EQ(raw_rows("", "SELECT blob_text FROM neograph_checkpoint_blobs"), "\"from old\"\n")
        << "the save filled in the text of the old row";
    raw_exec("", "UPDATE neograph_checkpoint_blobs SET blob_text = NULL");
    backend->save(cp_x("t", "other", "root", "from new", 7));
    EXPECT_EQ(x_of(saved("other")), "from new");
    EXPECT_EQ(variant_rows(), 1);
    EXPECT_EQ(stored_shape("other")["blob_variants"]["x"], json(text_id_of("\"from new\"")));
    EXPECT_EQ(x_of(saved("same")), "from old");
    // A null value beside the old row: what is stored there is read from its JSONB, so the two differ.
    raw_exec("", "UPDATE neograph_checkpoint_blobs SET blob_text = NULL");
    backend->save(make_cp("t", "null", "root", 0, {{"x", json(), 7}}));
    EXPECT_TRUE(saved("null").channel_values["channels"]["x"]["value"].is_null())
        << saved("null").channel_values["channels"]["x"].dump();
    EXPECT_EQ(variant_rows(), 2);
    EXPECT_EQ(x_of(saved("same")), "from old");
}

// ── What a second line that keeps its second value costs per save ──────────

namespace {

// Counts the updates SQLite makes to rows of the base table of channel values while it is installed.
class BaseRowUpdates {
public:
    explicit BaseRowUpdates(SqliteCheckpointStore& store)
        : db_(test_access::SqliteCheckpointStoreTestAccess::connection(store)) {
        sqlite3_update_hook(db_, &BaseRowUpdates::on_change, this);
    }
    ~BaseRowUpdates() { sqlite3_update_hook(db_, nullptr, nullptr); }
    BaseRowUpdates(const BaseRowUpdates&)            = delete;
    BaseRowUpdates& operator=(const BaseRowUpdates&) = delete;
    std::uint64_t updates() const { return updates_.load(); }

private:
    static void on_change(void* context, int operation, const char*, const char* table, sqlite3_int64) {
        if (operation == SQLITE_UPDATE && std::string_view(table) == "neograph_checkpoint_blobs")
            static_cast<BaseRowUpdates*>(context)->updates_.fetch_add(1);
    }
    sqlite3*                   db_;
    std::atomic<std::uint64_t> updates_{0};
};

// A second line of thread "tail": "first" holds x = "first line" at version 7 and K = 4 other channels; "b0"
// starts the second line with another x at version 7, and b1..bN continue it, each writing one new channel value
// (z) and keeping x and the K channels. Thread "grow" is the same line with x equal to its first value: a thread
// that only grows, saved for comparison.
constexpr std::size_t kTailSaves      = 5;
constexpr std::size_t kUnchanged      = 4;

Checkpoint line_checkpoint(const std::string& thread, const std::string& id, const std::string& parent,
                           const std::string& x, std::size_t step) {
    std::vector<Chan> channels{{"x", x, 7}};
    for (std::size_t k = 0; k < kUnchanged; ++k) channels.push_back({"k" + std::to_string(k), "kept", 1 + k});
    channels.push_back({"z", "z" + std::to_string(step), 100 + step});
    return make_cp(thread, id, parent, static_cast<std::int64_t>(step), channels);
}

Checkpoint tail_checkpoint(const std::string& id, const std::string& parent, const std::string& x, std::size_t step) {
    return line_checkpoint("tail", id, parent, x, step);
}

std::string line_id(const std::string& prefix, std::size_t step) { return prefix + std::to_string(step); }

}  // namespace

TEST(BlobVariantsCost, ASecondLineThatKeepsItsSecondValueCostsThisPerSave) {
    // For the record: the per-save cost of a second line of history that keeps one colliding channel unchanged.
    test_support::UniqueTempDir dir{"ng-blob-variants-tail-"};
    {
        SqliteCheckpointStore store(dir.file("tail.sqlite"));
        StatementCount        count(store);
        BaseRowUpdates        updates(store);
        store.save(tail_checkpoint("first", "", "first line", 0));
        std::string per_save;
        for (std::size_t step = 0; step <= kTailSaves; ++step) {
            const auto before         = count.now();
            const auto updates_before = updates.updates();
            store.save(tail_checkpoint("b" + std::to_string(step), step == 0 ? "" : "b" + std::to_string(step - 1),
                                       "second line", step));
            const auto after = count.now();
            per_save += "{" + std::to_string(after.statements - before.statements) + ", " +
                        std::to_string(after.writes - before.writes) + ", base rows updated " +
                        std::to_string(updates.updates() - updates_before) + "} ";
        }
        std::cout << "sqlite second line, per save: " << per_save << "\n";
        RecordProperty("sqlite_second_line_per_save", per_save);
        std::string expected;
        for (std::size_t step = 0; step <= kTailSaves; ++step) expected += "{10, 8, base rows updated 1} ";
        EXPECT_EQ(per_save, expected) << "each save: the 6 values, the second value's insert, the row, BEGIN and COMMIT; "
                                         "the base row of x is rewritten unchanged by the conflict update";
        EXPECT_EQ(store.load_by_id("b" + std::to_string(kTailSaves))->channel_values["channels"]["x"]["value"],
                  json("second line"));

        store.save(line_checkpoint("grow", "g", "", "first line", 0));
        std::string grow_per_save;
        for (std::size_t step = 0; step <= kTailSaves; ++step) {
            const auto before         = count.now();
            const auto updates_before = updates.updates();
            store.save(line_checkpoint("grow", line_id("g", step), step == 0 ? "g" : line_id("g", step - 1),
                                       "first line", step));
            const auto after = count.now();
            grow_per_save += "{" + std::to_string(after.statements - before.statements) + ", " +
                             std::to_string(after.writes - before.writes) + ", base rows updated " +
                             std::to_string(updates.updates() - updates_before) + "} ";
        }
        std::cout << "sqlite line that only grows, per save: " << grow_per_save << "\n";
        RecordProperty("sqlite_growing_line_per_save", grow_per_save);
        std::string grow_expected;
        for (std::size_t step = 0; step <= kTailSaves; ++step) grow_expected += "{9, 7, base rows updated 0} ";
        EXPECT_EQ(grow_per_save, grow_expected) << "the 6 values, the row, BEGIN and COMMIT; no row is rewritten";
    }
    {
        auto store = std::make_shared<InMemoryCheckpointStore>();
        store->save(tail_checkpoint("first", "", "first line", 0));
        std::string per_save;
        std::string walked_per_save;
        for (std::size_t step = 0; step <= kTailSaves; ++step) {
            const auto before        = store->blob_comparisons_for_test();
            const auto walked_before = store->blob_values_walked_for_test();
            store->save(tail_checkpoint("b" + std::to_string(step), step == 0 ? "" : "b" + std::to_string(step - 1),
                                        "second line", step));
            per_save += std::to_string(store->blob_comparisons_for_test() - before) + " ";
            walked_per_save += std::to_string(store->blob_values_walked_for_test() - walked_before) + " ";
        }
        std::cout << "in-memory second line (" << kUnchanged << " unchanged channels), comparisons per save: "
                  << per_save << "; pairs of values walked per save: " << walked_per_save << "\n";
        RecordProperty("memory_second_line_comparisons_per_save", per_save);
        RecordProperty("memory_second_line_values_walked_per_save", walked_per_save);
        EXPECT_EQ(walked_per_save, per_save) << "every value of this line is a string: one pair per comparison";
        std::string expected;
        for (std::size_t step = 0; step <= kTailSaves; ++step) expected += std::to_string(kUnchanged + 2) + " ";
        EXPECT_EQ(per_save, expected) << "the unchanged channels, and x against its first and its second value";
        EXPECT_EQ(store->load_by_id("b" + std::to_string(kTailSaves))->channel_values["channels"]["x"]["value"],
                  json("second line"));

        store->save(line_checkpoint("grow", "g", "", "first line", 0));
        std::string grow_per_save;
        for (std::size_t step = 0; step <= kTailSaves; ++step) {
            const auto before = store->blob_comparisons_for_test();
            store->save(line_checkpoint("grow", line_id("g", step), step == 0 ? "g" : line_id("g", step - 1),
                                        "first line", step));
            grow_per_save += std::to_string(store->blob_comparisons_for_test() - before) + " ";
        }
        std::cout << "in-memory line that only grows, comparisons per save: " << grow_per_save << "\n";
        RecordProperty("memory_growing_line_comparisons_per_save", grow_per_save);
        std::string grow_expected = std::to_string(kUnchanged + 2) + " ";
        for (std::size_t step = 1; step <= kTailSaves; ++step) grow_expected += std::to_string(kUnchanged + 1) + " ";
        EXPECT_EQ(grow_per_save, grow_expected) << "every channel the save did not write, against its one value "
                                                   "(the first save keeps z too)";
    }
}

TEST_P(BlobVariants, ASecondLineThatKeepsItsSecondValueCostsThisPerSaveOnPostgres) {
    if (!is_postgres()) GTEST_SKIP() << "counts the statements of the PostgreSQL store";
#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
    using Access = test_access::PostgresCheckpointStoreTestAccess;
    auto backend = store();
    // Every base row of the thread with its row version; a row whose version changed was written again.
    auto base_rows = [&](const std::string& thread) {
        std::istringstream    lines(raw_rows("", "SELECT channel || '/' || version::text || '/' || xmin::text "
                                                 "FROM neograph_checkpoint_blobs WHERE thread_id = '" + thread + "'"));
        std::set<std::string> rows;
        for (std::string line; std::getline(lines, line);)
            if (!line.empty()) rows.insert(line);
        return rows;
    };
    auto rows_written_again = [](const std::set<std::string>& before, const std::set<std::string>& after) {
        std::size_t written = 0;
        for (const auto& row : before) written += after.count(row) == 0 ? 1 : 0;
        return written;
    };
    auto measure = [&](const std::string& thread, const std::string& prefix, const std::string& first_id,
                       const std::string& x) {
        backend->save(line_checkpoint(thread, first_id, "", "first line", 0));
        std::string per_save;
        for (std::size_t step = 0; step <= kTailSaves; ++step) {
            const auto before      = Access::statements_sent();
            const auto rows_before = base_rows(thread);
            backend->save(line_checkpoint(thread, line_id(prefix, step),
                                          step == 0 ? (thread == "tail" ? "" : first_id) : line_id(prefix, step - 1),
                                          x, step));
            const auto sent = Access::statements_sent() - before;
            per_save += "{" + std::to_string(sent) + " statements, base rows updated " +
                        std::to_string(rows_written_again(rows_before, base_rows(thread))) + "} ";
        }
        return per_save;
    };
    const auto per_save = measure("tail", "b", "first", "second line");
    std::cout << "postgres second line, per save: " << per_save << "\n";
    RecordProperty("postgres_second_line_per_save", per_save);
    std::string expected;
    for (std::size_t step = 0; step <= kTailSaves; ++step) expected += "{5 statements, base rows updated 1} ";
    EXPECT_EQ(per_save, expected) << "BEGIN, the thread lock, the save that reports x, the save of the row, COMMIT; "
                                     "the conflict branch rewrites the base row of x, no other";
    EXPECT_EQ(saved("b" + std::to_string(kTailSaves)).channel_values["channels"]["x"]["value"], json("second line"));

    const auto grow_per_save = measure("grow", "g", "g", "first line");
    std::cout << "postgres line that only grows, per save: " << grow_per_save << "\n";
    RecordProperty("postgres_growing_line_per_save", grow_per_save);
    std::string grow_expected;
    for (std::size_t step = 0; step <= kTailSaves; ++step) grow_expected += "{4 statements, base rows updated 0} ";
    EXPECT_EQ(grow_per_save, grow_expected) << "BEGIN, the thread lock, the save, COMMIT; no row is rewritten";
#endif
}

INSTANTIATE_TEST_SUITE_P(Stores, BlobVariants, ::testing::ValuesIn(test_support::backends()),
                         [](const auto& info) { return test_support::backend_name(info.param); });

INSTANTIATE_TEST_SUITE_P(Stores, BlobVariantsHandBuilt, ::testing::ValuesIn(test_support::backends()),
                         [](const auto& info) { return test_support::backend_name(info.param); });

// ── The replaced allocation family ──────────────────────────────────────────
//
// tests/allocation_family.cpp replaces every form of the global allocation and release functions. These tests call each
// form by name (a new-expression chooses its form by the type, and several forms are not reachable from one) and
// then let the compiler choose by the type. Under the address sanitizer a block released by a release that does not
// match the allocation it came from is a report ("alloc-dealloc-mismatch"), so the sanitizer run of this program is
// what shows that every form is routed to the same underlying allocation and release.

namespace {

constexpr std::align_val_t kWideAlignment{64};
constexpr std::size_t      kFamilyBlockSize = 100;

struct alignas(64) WideBlock {
    unsigned char bytes[64];
};

using Obtain  = void* (*)(std::size_t);
using Release = void (*)(void*, std::size_t);

void* new_plain(std::size_t size) { return ::operator new(size); }
void* new_plain_array(std::size_t size) { return ::operator new[](size); }
void* new_wide(std::size_t size) { return ::operator new(size, kWideAlignment); }
void* new_wide_array(std::size_t size) { return ::operator new[](size, kWideAlignment); }
void* new_no_throw(std::size_t size) { return ::operator new(size, std::nothrow); }
void* new_no_throw_array(std::size_t size) { return ::operator new[](size, std::nothrow); }
void* new_wide_no_throw(std::size_t size) { return ::operator new(size, kWideAlignment, std::nothrow); }
void* new_wide_no_throw_array(std::size_t size) { return ::operator new[](size, kWideAlignment, std::nothrow); }

void delete_plain(void* block, std::size_t) { ::operator delete(block); }
void delete_sized(void* block, std::size_t size) { ::operator delete(block, size); }
void delete_wide(void* block, std::size_t) { ::operator delete(block, kWideAlignment); }
void delete_sized_wide(void* block, std::size_t size) { ::operator delete(block, size, kWideAlignment); }
void delete_no_throw(void* block, std::size_t) { ::operator delete(block, std::nothrow); }
void delete_wide_no_throw(void* block, std::size_t) { ::operator delete(block, kWideAlignment, std::nothrow); }
void delete_plain_array(void* block, std::size_t) { ::operator delete[](block); }
void delete_sized_array(void* block, std::size_t size) { ::operator delete[](block, size); }
void delete_wide_array(void* block, std::size_t) { ::operator delete[](block, kWideAlignment); }
void delete_sized_wide_array(void* block, std::size_t size) { ::operator delete[](block, size, kWideAlignment); }
void delete_no_throw_array(void* block, std::size_t) { ::operator delete[](block, std::nothrow); }
void delete_wide_no_throw_array(void* block, std::size_t) { ::operator delete[](block, kWideAlignment, std::nothrow); }

struct ReleaseForm {
    const char* name;
    Release     release;
};

// One allocation form with the release forms that match it.
struct FamilyForm {
    const char*              name;
    bool                     no_throw;
    bool                     wide;
    Obtain                   obtain;
    std::vector<ReleaseForm> releases;
};

// Eight allocation forms; their release lists together name every one of the twelve release forms.
std::vector<FamilyForm> family_forms() {
    return {
        {"new(size)", false, false, new_plain, {{"delete(p)", delete_plain}, {"delete(p, size)", delete_sized}}},
        {"new[](size)", false, false, new_plain_array,
         {{"delete[](p)", delete_plain_array}, {"delete[](p, size)", delete_sized_array}}},
        {"new(size, align)", false, true, new_wide,
         {{"delete(p, align)", delete_wide}, {"delete(p, size, align)", delete_sized_wide}}},
        {"new[](size, align)", false, true, new_wide_array,
         {{"delete[](p, align)", delete_wide_array}, {"delete[](p, size, align)", delete_sized_wide_array}}},
        {"new(size, nothrow)", true, false, new_no_throw,
         {{"delete(p)", delete_plain}, {"delete(p, nothrow)", delete_no_throw}}},
        {"new[](size, nothrow)", true, false, new_no_throw_array,
         {{"delete[](p)", delete_plain_array}, {"delete[](p, nothrow)", delete_no_throw_array}}},
        {"new(size, align, nothrow)", true, true, new_wide_no_throw,
         {{"delete(p, align)", delete_wide}, {"delete(p, align, nothrow)", delete_wide_no_throw}}},
        {"new[](size, align, nothrow)", true, true, new_wide_no_throw_array,
         {{"delete[](p, align)", delete_wide_array}, {"delete[](p, align, nothrow)", delete_wide_no_throw_array}}},
    };
}

bool is_aligned_wide(const void* block) { return reinterpret_cast<std::uintptr_t>(block) % 64 == 0; }

// Where a block goes so that the compiler cannot pair an allocation with its release and drop both.
void* volatile family_sink = nullptr;

}  // namespace

TEST(AllocationFamily, EachFormCountsOneAllocationAndItsBlockIsReleasedByEveryMatchingRelease) {
    for (const auto& form : family_forms()) {
        for (const auto& release : form.releases) {
            SCOPED_TRACE(std::string(form.name) + " released by " + release.name);
            void*         block = nullptr;
            std::uint64_t made  = 0;
            {
                CountAllocations count;
                block = form.obtain(kFamilyBlockSize);
                made  = count.count();
            }
            ASSERT_NE(block, nullptr);
            family_sink = block;
            EXPECT_EQ(made, 1U);
            if (form.wide) EXPECT_TRUE(is_aligned_wide(block));
            std::memset(block, 0x5a, kFamilyBlockSize);  // the whole block is the program's: the sanitizer checks it
            release.release(block, kFamilyBlockSize);
        }
    }
}

TEST(AllocationFamily, ACountIsOnlyOfTheThreadAndTheScopeThatAskedForIt) {
    const auto allocate_and_release = [] {
        void* block = ::operator new(8);
        family_sink = block;
        ::operator delete(block);
    };
    // The thread is made first: making a thread allocates, and this thread's count must not hold that.
    std::atomic<bool> go{false};
    std::thread       other([&] {
        while (!go.load()) std::this_thread::yield();
        allocate_and_release();
    });
    std::uint64_t outer_before = 0;
    std::uint64_t inner        = 0;
    std::uint64_t outer_after  = 0;
    std::uint64_t outside      = 0;
    std::uint64_t other_thread = 0;
    {
        CountAllocations outer;
        allocate_and_release();
        outer_before = outer.count();
        {
            CountAllocations nested;
            allocate_and_release();
            allocate_and_release();
            inner = nested.count();
        }
        allocate_and_release();
        outer_after = outer.count();
        go.store(true);
        other.join();
        other_thread = outer.count();
    }
    {
        CountAllocations after;
        outside = after.count();
    }
    allocate_and_release();  // nobody counts it
    EXPECT_EQ(outer_before, 1U);
    EXPECT_EQ(inner, 2U) << "a nested count counts into itself";
    EXPECT_EQ(outer_after, 2U) << "the outer count resumes after the nested one and did not see its allocations";
    EXPECT_EQ(other_thread, 2U) << "an allocation of another thread is not counted";
    EXPECT_EQ(outside, 0U);
}

TEST(AllocationFamily, AForcedFailureThrowsOrReturnsNullByFormAndTheNextAllocationSucceeds) {
    for (const auto& form : family_forms()) {
        SCOPED_TRACE(form.name);
        bool          first_threw  = false;
        void*         first        = nullptr;
        bool          second_threw = false;
        void*         second       = nullptr;
        std::uint64_t pending      = 0;
        std::uint64_t made         = 0;
        {
            CountAllocations                                count;
            neograph::test::allocation::FailNextAllocations fail(1);
            try {
                first = form.obtain(kFamilyBlockSize);
            } catch (const std::bad_alloc&) {
                first_threw = true;
            }
            pending = fail.remaining();
            try {
                second = form.obtain(kFamilyBlockSize);
            } catch (const std::bad_alloc&) {
                second_threw = true;
            }
            made = count.count();
        }
        EXPECT_EQ(first, nullptr);
        EXPECT_EQ(first_threw, !form.no_throw) << "a throwing form throws and a no-throw form returns null";
        EXPECT_EQ(pending, 0U) << "the failure was used up by the first allocation";
        EXPECT_FALSE(second_threw);
        ASSERT_NE(second, nullptr);
        EXPECT_EQ(made, 1U) << "a failed allocation is not counted";
        form.releases.front().release(second, kFamilyBlockSize);
    }
}

TEST(AllocationFamily, SeveralForcedFailuresAreUsedInOrderAndEndWithTheirScope) {
    std::uint64_t pending_start = 0;
    int           failures      = 0;
    void*         fourth        = nullptr;
    std::uint64_t pending_end   = 0;
    std::uint64_t after_scope   = 1;
    {
        neograph::test::allocation::FailNextAllocations fail(3);
        pending_start = fail.remaining();
        for (int attempt = 0; attempt < 3; ++attempt) {
            try {
                family_sink = ::operator new(8);  // would be a leak if it ever returned
            } catch (const std::bad_alloc&) {
                ++failures;
            }
        }
        fourth      = ::operator new(8);
        pending_end = fail.remaining();
    }
    {
        neograph::test::allocation::FailNextAllocations unused(5);
    }
    after_scope = neograph::test::allocation::forced_failures_pending();
    ASSERT_NE(fourth, nullptr);
    ::operator delete(fourth);
    EXPECT_EQ(pending_start, 3U);
    EXPECT_EQ(failures, 3);
    EXPECT_EQ(pending_end, 0U);
    EXPECT_EQ(after_scope, 0U) << "forced failures that were not used do not outlive their scope";
}

TEST(AllocationFamily, AForcedFailureBelongsToTheThreadThatAskedForIt) {
    std::atomic<bool> go{false};
    std::atomic<bool> done{false};
    bool              other_got_block = false;
    std::thread       other([&] {
        while (!go.load()) std::this_thread::yield();
        void* block     = ::operator new(8);
        other_got_block = block != nullptr;
        ::operator delete(block);
        done.store(true);
    });
    std::uint64_t pending = 0;
    {
        neograph::test::allocation::FailNextAllocations fail(2);
        go.store(true);
        while (!done.load()) std::this_thread::yield();
        pending = fail.remaining();
    }
    other.join();
    EXPECT_TRUE(other_got_block);
    EXPECT_EQ(pending, 2U) << "the other thread's allocation did not use this thread's forced failures";
}

TEST(AllocationFamily, TheFormAnExpressionChoosesCountsOneAllocationAndIsReleasedByItsOwnRelease) {
    std::uint64_t counts[7] = {};
    {
        CountAllocations count;
        int*             plain = new int(1);
        family_sink            = plain;
        delete plain;
        counts[0] = count.count();
    }
    {
        CountAllocations count;
        int*             array = new int[4];
        family_sink            = array;
        delete[] array;
        counts[1] = count.count();
    }
    {
        CountAllocations count;
        int*             no_throw = new (std::nothrow) int(1);
        family_sink               = no_throw;
        delete no_throw;
        counts[2] = count.count();
    }
    {
        CountAllocations count;
        WideBlock*       wide = new WideBlock;
        family_sink           = wide;
        const bool aligned    = is_aligned_wide(wide);
        delete wide;
        counts[3] = count.count() + (aligned ? 0 : 100);
    }
    {
        CountAllocations count;
        WideBlock*       wide = new WideBlock[2];
        family_sink           = wide;
        const bool aligned    = is_aligned_wide(wide);
        delete[] wide;
        counts[4] = count.count() + (aligned ? 0 : 100);
    }
    {
        CountAllocations count;
        WideBlock*       wide = new (std::nothrow) WideBlock;
        family_sink           = wide;
        const bool aligned    = is_aligned_wide(wide);
        delete wide;
        counts[5] = count.count() + (aligned ? 0 : 100);
    }
    {
        CountAllocations count;
        WideBlock*       wide = new (std::nothrow) WideBlock[2];
        family_sink           = wide;
        const bool aligned    = is_aligned_wide(wide);
        delete[] wide;
        counts[6] = count.count() + (aligned ? 0 : 100);
    }
    for (const auto made : counts) EXPECT_EQ(made, 1U);
}

TEST(BlobVariantsCustody, WrapperOrderMatchesWhileChannelValuesFollowStrictTypedOrder) {
    using neograph::detail::JsonTree;
    using neograph::graph::detail::checkpoint_blob_values_equal;
    using neograph::graph::detail::checkpoint_custody_projections_equal;

    const auto make_envelope = [](const json& channels, bool version_first, bool channels_last) {
        json ch_map = json::object();
        for (const auto& [name, spec] : channels.items()) {
            json entry = json::object();
            if (version_first) {
                entry["version"] = spec.at("version");
                entry["value"]   = spec.at("value");
            } else {
                entry["value"]   = spec.at("value");
                entry["version"] = spec.at("version");
            }
            ch_map[name] = std::move(entry);
        }
        json root = json::object();
        if (!channels_last) root["channels"] = std::move(ch_map);
        root["global_version"]             = 7;
        root["native_checkpoint_required"] = true;
        if (channels_last) root["channels"] = std::move(ch_map);
        return root;
    };

    const auto repeated_first  = json::parse(R"({"a":1,"b":2,"a":3})");
    const auto repeated_second = json::parse(R"({"a":1,"a":3,"b":2})");
    const auto flipped         = json::parse(R"({"b":2,"a":3})");
    // JsonTree::equal ignores member order, whereas checkpoint_blob_values_equal is ordered.
    EXPECT_TRUE(JsonTree::equal(repeated_first, flipped));
    EXPECT_FALSE(checkpoint_blob_values_equal(repeated_first, flipped));

    json left_channels = json::object();
    left_channels["repeated"] = {{"value", repeated_first}, {"version", 1}};
    left_channels["int_u"]    = {{"value", json(5LL)}, {"version", 2}};
    left_channels["deep"]     = {{"value", nested_arrays(10000, 1)}, {"version", 3}};
    for (int i = 0; i < 12; ++i) left_channels["ch_" + std::to_string(i)] = {{"value", i}, {"version", i + 4}};

    json right_channels = json::object();
    for (int i = 11; i >= 0; --i) right_channels["ch_" + std::to_string(i)] = {{"value", i}, {"version", i + 4}};
    right_channels["deep"]     = {{"value", nested_arrays(10000, 1)}, {"version", 3}};
    right_channels["int_u"]    = {{"value", json(5ULL)}, {"version", 2}};
    right_channels["repeated"] = {{"value", repeated_second}, {"version", 1}};

    const auto custody   = make_envelope(left_channels, false, false);
    const auto candidate = make_envelope(right_channels, true, true);
    EXPECT_FALSE(checkpoint_blob_values_equal(custody, candidate));
    EXPECT_TRUE(checkpoint_custody_projections_equal(custody, candidate));

    auto member_order_diff = candidate;
    member_order_diff["channels"]["repeated"]["value"] = flipped;
    EXPECT_TRUE(JsonTree::equal(custody, member_order_diff));
    EXPECT_FALSE(checkpoint_custody_projections_equal(custody, member_order_diff));

    auto zero_custody = make_envelope(json{{"z", {{"value", json(-0.0)}, {"version", 1}}}}, false, false);
    auto zero_flipped = make_envelope(json{{"z", {{"value", json(0.0)}, {"version", 1}}}}, true, true);
    EXPECT_TRUE(JsonTree::equal(zero_custody, zero_flipped));
    EXPECT_FALSE(checkpoint_custody_projections_equal(zero_custody, zero_flipped));

    auto int_custody  = make_envelope(json{{"n", {{"value", json(1)}, {"version", 1}}}}, false, false);
    auto real_flipped = make_envelope(json{{"n", {{"value", json(1.0)}, {"version", 1}}}}, true, true);
    EXPECT_FALSE(checkpoint_custody_projections_equal(int_custody, real_flipped));

    auto extra_root = candidate;
    extra_root["extra"] = 1;
    EXPECT_FALSE(checkpoint_custody_projections_equal(custody, extra_root));

    auto extra_attr = candidate;
    extra_attr["channels"]["repeated"]["extra"] = 1;
    EXPECT_FALSE(checkpoint_custody_projections_equal(custody, extra_attr));

    auto scalar_channel = candidate;
    scalar_channel["channels"]["repeated"] = "not-an-object";
    EXPECT_FALSE(checkpoint_custody_projections_equal(custody, scalar_channel));

    auto null_channels = candidate;
    null_channels["channels"] = nullptr;
    EXPECT_FALSE(checkpoint_custody_projections_equal(custody, null_channels));

    EXPECT_FALSE(checkpoint_custody_projections_equal(json::array({1, 2}), json::array({2, 1})));
    EXPECT_TRUE(checkpoint_custody_projections_equal(json::array({1, 2}), json::array({1, 2})));
}

TEST(BlobVariantsCustody, RestoreCheckpointAcceptsStoreWrapperReorderingAndRejectsTypedValueChanges) {
    const auto overwrite = ReducerRegistry::instance().get("overwrite");
    const auto append    = ReducerRegistry::instance().get("append");
    GraphState state;
    state.init_channel("x", ReducerType::OVERWRITE, overwrite, json::parse(R"({"a":1,"b":2,"a":3})"));
    state.init_channel("n", ReducerType::OVERWRITE, overwrite, json(1));
    state.init_channel("z", ReducerType::OVERWRITE, overwrite, json(-0.0));
    state.init_channel("messages", ReducerType::APPEND, append, json::array());
    state.apply_writes({neograph::graph::provider_messages_write(
        {sp::Message{"", sp::Role::User, {sp::Text{"custody"}}}})});

    const auto [snap_json, snap_native] = state.checkpoint_snapshot();
    ASSERT_TRUE(snap_native);

    InMemoryCheckpointStore store;
    Checkpoint              cp;
    cp.id               = "cp-custody-1";
    cp.thread_id        = "thread-custody-1";
    cp.current_node     = "n";
    cp.interrupt_phase  = CheckpointPhase::Completed;
    cp.channel_values   = snap_json;
    cp.channel_versions = json{{"x", 0}, {"n", 0}, {"z", 0}, {"messages", 1}};
    cp.native_history   = snap_native;
    store.save(cp);

    const auto loaded = store.load_by_id("cp-custody-1");
    ASSERT_TRUE(loaded);
    ASSERT_TRUE(loaded->native_history);
    // InMemoryCheckpointStore reorders wrapper members ({"version", "value"} and trailing "channels")
    // compared with snap_json (which matches native_history->projection_ verbatim).
    EXPECT_FALSE(neograph::graph::detail::checkpoint_blob_values_equal(snap_json, loaded->channel_values));

    GraphState restored;
    restored.init_channel("x", ReducerType::OVERWRITE, overwrite, nullptr);
    restored.init_channel("n", ReducerType::OVERWRITE, overwrite, nullptr);
    restored.init_channel("z", ReducerType::OVERWRITE, overwrite, nullptr);
    restored.init_channel("messages", ReducerType::APPEND, append, json::array());
    EXPECT_NO_THROW(restored.restore_checkpoint(
        loaded->channel_values, restored.ephemeral_checkpoint_guard(), loaded->native_history));

    const auto expect_custody_refusal = [&](const json& tampered, const char* what) {
        try {
            restored.restore_checkpoint(
                tampered, restored.ephemeral_checkpoint_guard(), loaded->native_history);
            FAIL() << "Expected custody refusal for " << what;
        } catch (const std::invalid_argument& err) {
            EXPECT_NE(std::string(err.what()).find(
                          "In-memory checkpoint projection differs from original typed custody"),
                      std::string::npos)
                << what << ": " << err.what();
        }
    };

    auto member_tampered = loaded->channel_values;
    member_tampered["channels"]["x"]["value"] = json::parse(R"({"b":2,"a":3})");
    EXPECT_TRUE(neograph::detail::JsonTree::equal(snap_json, member_tampered));
    expect_custody_refusal(member_tampered, "reordered member name after repeated-key parse");

    auto zero_tampered = loaded->channel_values;
    zero_tampered["channels"]["z"]["value"] = json(0.0);
    EXPECT_TRUE(neograph::detail::JsonTree::equal(snap_json, zero_tampered));
    expect_custody_refusal(zero_tampered, "signed zero flip");

    auto int_real_tampered = loaded->channel_values;
    int_real_tampered["channels"]["n"]["value"] = json(1.0);
    EXPECT_FALSE(neograph::detail::JsonTree::equal(snap_json, int_real_tampered));
    expect_custody_refusal(int_real_tampered, "integer vs real flip");
}

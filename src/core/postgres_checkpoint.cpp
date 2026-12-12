// PostgresCheckpointStore — see include/neograph/graph/postgres_checkpoint.h
//
// Stage 3 / Sem 3.3: rewritten on libpq directly. The earlier libpqxx
// implementation stopped linking on Ubuntu 24.04 (libpqxx-7.8t64 was
// built against C++17 but its headers reference std::source_location
// overloads that only exist in C++20 — a cross-std ABI split that bit
// NeoGraph's bump to C++20 in 2.0). libpq is the C API libpqxx wraps;
// it has a stable ABI and is already a transitive dep.
//
// The parameter-passing shape is unchanged in spirit: one prepared
// "save everything" statement with a CTE that upserts blobs and the
// checkpoint row in one round-trip. The blob array used to come in
// via libpqxx's vector<T>-to-PG-array conversion; we now pass it as
// a jsonb array and let PG's jsonb_to_recordset unpack it — simpler
// to escape than building a Postgres text-array literal manually.

#include <neograph/postgres_defaults.h>
#include <neograph/graph/postgres_checkpoint.h>
#include "checkpoint_blob_variants.h"
#include "checkpoint_delta_internal.h"
#include "managed_budget_journal.h"
#include "process_owned.h"
#include "own_json.h"
#include "process_generation.h"

#include <libpq-fe.h>

// PG socket wrapping is platform-split: on POSIX PQsocket returns an
// int fd and asio::posix::stream_descriptor wraps it directly; on
// Windows it returns a SOCKET and we reach for asio::ip::tcp::socket
// which can take over an existing native SOCKET via assign().
#ifdef _WIN32
#include <asio/ip/tcp.hpp>
#include <winsock2.h>
#else
#include <asio/posix/stream_descriptor.hpp>
#include <poll.h>
#endif
#include <cerrno>
#include <asio/associated_cancellation_slot.hpp>
#include <asio/associated_executor.hpp>
#include <asio/async_result.hpp>
#include <asio/bind_cancellation_slot.hpp>
#include <asio/cancellation_state.hpp>
#include <asio/co_spawn.hpp>
#include <asio/deferred.hpp>
#include <asio/error.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/experimental/parallel_group.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/system_error.hpp>
#include <asio/this_coro.hpp>
#include <asio/thread_pool.hpp>
#include <asio/use_awaitable.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using neograph::detail::parse_own_json;

namespace neograph::graph {

// Out-of-line PgConn destructor — keeps libpq-fe.h out of the header.
PgConn::~PgConn() {
    if (raw) PQfinish(raw);
}

namespace {

// ── PGresult RAII + error helpers ─────────────────────────────────────

struct PgResult {
    PGresult* raw = nullptr;
    PgResult()    = default;
    explicit PgResult(PGresult* r) : raw(r) {}
    ~PgResult() {
        if (raw) PQclear(raw);
    }
    PgResult(const PgResult&)            = delete;
    PgResult& operator=(const PgResult&) = delete;
    PgResult(PgResult&& o) noexcept : raw(o.raw) { o.raw = nullptr; }
    PgResult& operator=(PgResult&& o) noexcept {
        if (raw) PQclear(raw);
        raw   = o.raw;
        o.raw = nullptr;
        return *this;
    }
    operator PGresult*() const { return raw; }
};

// A broken connection error — used to signal the with_conn retry path.
struct BrokenConnection : std::runtime_error {
    explicit BrokenConnection(const std::string& what) : std::runtime_error(what) {}
};

struct JournalConnectionFailure : std::runtime_error {
    explicit JournalConnectionFailure(const std::string& what) : std::runtime_error(what) {}
};

// Is this a recoverable connection-failure error? Mirrors libpqxx's
// broken_connection detection: SQLSTATE class 08 ("Connection Exception")
// plus a dead-socket PQstatus check. Transient errors in this class
// are safe to retry on a fresh connection; anything else (constraint
// violation, syntax error, permissions) is a logic bug and must not
// masquerade as a transient failure.
bool is_broken_connection(PGresult* res, pg_conn* c) {
    if (PQstatus(c) != CONNECTION_OK) return true;
    if (!res) return true;
    const char* sqlstate = PQresultErrorField(res, PG_DIAG_SQLSTATE);
    if (sqlstate && std::strlen(sqlstate) >= 2 && sqlstate[0] == '0' && sqlstate[1] == '8') {
        return true;
    }
    return false;
}

// Throw on non-success result. Distinguishes broken_connection from
// other errors so the with_conn retry layer can handle them differently.
void check_ok(PGresult* res, pg_conn* c, const char* context) {
    if (!res) {
        std::string msg = context ? context : "pg exec";
        msg += ": ";
        msg += PQerrorMessage(c);
        throw BrokenConnection(msg);
    }
    ExecStatusType st = PQresultStatus(res);
    if (st == PGRES_COMMAND_OK || st == PGRES_TUPLES_OK) return;
    std::string msg = context ? context : "pg exec";
    msg += ": ";
    const char* err = PQresultErrorMessage(res);
    if (err && *err)
        msg += err;
    else
        msg += PQerrorMessage(c);
    if (is_broken_connection(res, c)) {
        throw BrokenConnection(msg);
    }
    throw std::runtime_error(msg);
}

// Every statement this store sends, by any of the wrappers below; read by tests that count the
// statements an operation takes.
std::atomic<std::uint64_t> g_statements_sent{0};

void note_statement_sent() noexcept { g_statements_sent.fetch_add(1, std::memory_order_relaxed); }

// ── Minimal wrappers around PQexecParams / PQexecPrepared ─────────────
//
// Both take vectors of std::string (owning) for the parameter values —
// libpq's interface is (int, const char*const* values, const int* lengths,
// const int* formats), always text format, null = (const char*)nullptr.
// Callers build the vector of strings (one per $N) + optional null bitmap.

PgResult exec_params(pg_conn*                        c,
                     const char*                     sql,
                     const std::vector<std::string>& params,
                     const std::vector<bool>&        nulls = {}) {
    std::vector<const char*> vals(params.size(), nullptr);
    for (size_t i = 0; i < params.size(); ++i) {
        bool is_null = (i < nulls.size() && nulls[i]);
        vals[i]      = is_null ? nullptr : params[i].c_str();
    }
    note_statement_sent();
    PgResult result{PQexecParams(c, sql, static_cast<int>(params.size()),
                                 /*paramTypes=*/nullptr, vals.data(),
                                 /*lengths=*/nullptr,
                                 /*formats=*/nullptr,
                                 /*resultFormat=*/0)};
    check_ok(result, c, "exec_params");
    return result;
}

PgResult exec_prepared(pg_conn*                        c,
                       const char*                     name,
                       const std::vector<std::string>& params,
                       const std::vector<bool>&        nulls = {}) {
    std::vector<const char*> vals(params.size(), nullptr);
    for (size_t i = 0; i < params.size(); ++i) {
        bool is_null = (i < nulls.size() && nulls[i]);
        vals[i]      = is_null ? nullptr : params[i].c_str();
    }
    note_statement_sent();
    PgResult result{PQexecPrepared(c, name, static_cast<int>(params.size()), vals.data(),
                                   /*lengths=*/nullptr,
                                   /*formats=*/nullptr,
                                   /*resultFormat=*/0)};
    check_ok(result, c, "exec_prepared");
    return result;
}

PgResult exec_prepared_cached(const PostgresCheckpointStore* store,
                              pg_conn*                        c,
                              const char*                     sql,
                              const std::vector<std::string>& params,
                              const std::vector<bool>&        nulls = {});
void invalidate_conn_prepared(const PostgresCheckpointStore* store, pg_conn* c);
bool has_pg_write_guard(const PostgresCheckpointStore* store);

// Simple query (no params) via PQexec. Used only for DDL bundles that
// have multiple statements separated by semicolons (PQexecParams
// rejects that shape).
PgResult exec_sql(pg_conn* c, const char* sql) {
    note_statement_sent();
    PgResult result{PQexec(c, sql)};
    check_ok(result, c, "exec_sql");
    return result;
}

// ── Result-row accessors ──────────────────────────────────────────────
//
// All columns come back as text (we use resultFormat=0). Callers
// convert via these helpers. Null cells return empty / default values
// — matches the previous libpqxx::field::is_null + as<T>() shape.

std::string col_text(PGresult* r, int row, int col) {
    if (PQgetisnull(r, row, col)) return {};
    return std::string(PQgetvalue(r, row, col), PQgetlength(r, row, col));
}
int64_t col_i64(PGresult* r, int row, int col) {
    if (PQgetisnull(r, row, col)) return 0;
    return std::stoll(PQgetvalue(r, row, col));
}
int col_int(PGresult* r, int row, int col) {
    if (PQgetisnull(r, row, col)) return 0;
    return std::stoi(PQgetvalue(r, row, col));
}
size_t col_sz(PGresult* r, int row, int col) {
    if (PQgetisnull(r, row, col)) return 0;
    return static_cast<size_t>(std::stoull(PQgetvalue(r, row, col)));
}

// Column index by name — one-time lookup per query. Previous libpqxx
// code wrote row["checkpoint_id"] repeatedly; this helper mirrors that
// ergonomics without re-scanning the column list on every access.
int col_idx(PGresult* r, const char* name) {
    int i = PQfnumber(r, name);
    if (i < 0) throw std::runtime_error(std::string("pg result: column not found: ") + name);
    return i;
}

// ── JSON helpers (unchanged from the libpqxx era) ─────────────────────

std::string to_jsonb_text(const json& j) {
    return j.is_null() ? std::string("null") : j.dump();
}

json parse_jsonb_text(std::string_view sv) {
    if (sv.empty()) return json();
    return parse_own_json(sv);
}

json next_nodes_to_json(const std::vector<std::string>& v) {
    json arr = json::array();
    for (const auto& s : v)
        arr.push_back(s);
    return arr;
}
std::vector<std::string> next_nodes_from_json(const json& j) {
    std::vector<std::string> out;
    if (!j.is_array()) return out;
    for (const auto& item : j) {
        if (item.is_string()) out.push_back(item.get<std::string>());
    }
    return out;
}

json barrier_state_to_json(const std::map<std::string, std::set<std::string>>& bs) {
    json obj = json::object();
    for (const auto& [name, set] : bs) {
        json arr = json::array();
        for (const auto& s : set)
            arr.push_back(s);
        obj[name] = arr;
    }
    return obj;
}
std::map<std::string, std::set<std::string>> barrier_state_from_json(const json& j) {
    std::map<std::string, std::set<std::string>> out;
    if (!j.is_object()) return out;
    for (auto [name, arr] : j.items()) {
        std::set<std::string> set;
        if (arr.is_array()) {
            for (const auto& s : arr) {
                if (s.is_string()) set.insert(s.get<std::string>());
            }
        }
        out.emplace(name, std::move(set));
    }
    return out;
}

json extract_channel_versions(const json& channel_values) {
    json out = json::object();
    if (!channel_values.is_object()) return out;
    if (!channel_values.contains("channels")) return out;
    const auto& chs = channel_values.at("channels");
    if (!chs.is_object()) return out;
    for (const auto& [name, ch] : chs.items()) {
        if (checkpoint_channel_blob_eligible(ch)) {
            out[name] = ch["version"];
        }
    }
    return out;
}

json materialize_channel_values(const json&                        channel_versions,
                                const std::map<std::string, json>& blobs,
                                uint64_t                           global_version) {
    json full_channels = json::object();
    if (channel_versions.is_object()) {
        for (auto [name, ver] : channel_versions.items()) {
            json entry          = json::object();
            entry["version"]    = ver;
            auto it             = blobs.find(name);
            entry["value"]      = (it != blobs.end()) ? it->second : json();
            full_channels[name] = entry;
        }
    }
    json out              = json::object();
    out["channels"]       = full_channels;
    out["global_version"] = global_version;
    return out;
}

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// ── Schema DDL and once-only retained-envelope migration ──────────────

constexpr const char* kSchemaDDL = R"SQL(
CREATE TABLE IF NOT EXISTS neograph_checkpoint_writes (
    thread_id            TEXT   NOT NULL,
    parent_checkpoint_id TEXT   NOT NULL,
    seq                  INT    NOT NULL,
    task_id              TEXT   NOT NULL,
    task_path            TEXT   NOT NULL DEFAULT '',
    node_name            TEXT   NOT NULL DEFAULT '',
    writes_json          JSONB  NOT NULL DEFAULT '[]'::jsonb,
    command_json         JSONB  NOT NULL DEFAULT 'null'::jsonb,
    sends_json           JSONB  NOT NULL DEFAULT '[]'::jsonb,
    step                 BIGINT NOT NULL DEFAULT 0,
    timestamp_ms         BIGINT NOT NULL DEFAULT 0,
    PRIMARY KEY (thread_id, parent_checkpoint_id, task_id, seq)
);

CREATE TABLE IF NOT EXISTS neograph_checkpoint_blobs (
    thread_id  TEXT   NOT NULL,
    channel    TEXT   NOT NULL,
    version    BIGINT NOT NULL,
    blob_data  JSONB  NOT NULL,
    blob_text  TEXT,
    PRIMARY KEY (thread_id, channel, version)
);

CREATE TABLE IF NOT EXISTS neograph_checkpoints (
    thread_id          TEXT    NOT NULL,
    checkpoint_id      TEXT    NOT NULL,
    parent_id          TEXT    NOT NULL DEFAULT '',
    current_node       TEXT    NOT NULL DEFAULT '',
    next_nodes         JSONB   NOT NULL DEFAULT '[]'::jsonb,
    interrupt_phase    TEXT    NOT NULL DEFAULT 'completed',
    barrier_state      JSONB   NOT NULL DEFAULT '{}'::jsonb,
    channel_versions   JSONB   NOT NULL DEFAULT '{}'::jsonb,
    global_version     BIGINT  NOT NULL DEFAULT 0,
    metadata           JSONB   NOT NULL DEFAULT '{}'::jsonb,
    step               BIGINT  NOT NULL DEFAULT 0,
    timestamp_ms       BIGINT  NOT NULL DEFAULT 0,
    schema_version     INT     NOT NULL DEFAULT 2,
    checkpoint_shape   JSONB,
    metadata_text      TEXT,
    checkpoint_shape_text TEXT,
    save_seq           BIGINT,
    PRIMARY KEY (thread_id, checkpoint_id)
);

-- A thread's latest checkpoint is the one saved last, as in the in-memory
-- store: save_seq is the save order, and a re-save of an ID takes the next
-- value. A timestamp or step cannot order saves: a later run on a thread
-- restarts at step 0, two gates of one step save the same step, and saves
-- inside one millisecond share the timestamp. Adding the nullable column
-- and its default rewrites no row: rows saved before it keep save_seq NULL
-- and their (timestamp_ms, step) order, behind every numbered row. The
-- default numbers a row whose writer does not set save_seq. Guarding the
-- in-place migration DDL behind catalog checks avoids acquiring
-- AccessExclusiveLock on tables whose schema is already current.
DO $$
BEGIN
    IF NOT EXISTS (
        SELECT 1 FROM pg_attribute
        WHERE attrelid = 'neograph_checkpoint_blobs'::regclass
          AND attname = 'blob_text'
          AND NOT attisdropped
    ) THEN
        ALTER TABLE neograph_checkpoint_blobs ADD COLUMN IF NOT EXISTS blob_text TEXT;
    END IF;

    IF NOT EXISTS (
        SELECT 1 FROM pg_attribute
        WHERE attrelid = 'neograph_checkpoints'::regclass
          AND attname = 'checkpoint_shape'
          AND NOT attisdropped
    ) THEN
        ALTER TABLE neograph_checkpoints ADD COLUMN IF NOT EXISTS checkpoint_shape JSONB;
    END IF;

    IF NOT EXISTS (
        SELECT 1 FROM pg_attribute
        WHERE attrelid = 'neograph_checkpoints'::regclass
          AND attname = 'metadata_text'
          AND NOT attisdropped
    ) THEN
        ALTER TABLE neograph_checkpoints ADD COLUMN IF NOT EXISTS metadata_text TEXT;
    END IF;

    IF NOT EXISTS (
        SELECT 1 FROM pg_attribute
        WHERE attrelid = 'neograph_checkpoints'::regclass
          AND attname = 'checkpoint_shape_text'
          AND NOT attisdropped
    ) THEN
        ALTER TABLE neograph_checkpoints ADD COLUMN IF NOT EXISTS checkpoint_shape_text TEXT;
    END IF;

    IF NOT EXISTS (
        SELECT 1 FROM pg_attribute
        WHERE attrelid = 'neograph_checkpoints'::regclass
          AND attname = 'save_seq'
          AND NOT attisdropped
    ) THEN
        ALTER TABLE neograph_checkpoints ADD COLUMN IF NOT EXISTS save_seq BIGINT;
    END IF;

    IF NOT EXISTS (
        SELECT 1 FROM pg_attrdef d
        JOIN pg_attribute a ON a.attrelid = d.adrelid AND a.attnum = d.adnum
        WHERE d.adrelid = 'neograph_checkpoints'::regclass
          AND a.attname = 'save_seq'
          AND NOT a.attisdropped
    ) THEN
        CREATE SEQUENCE IF NOT EXISTS neograph_checkpoints_save_seq
            OWNED BY neograph_checkpoints.save_seq;
        ALTER TABLE neograph_checkpoints
            ALTER COLUMN save_seq SET DEFAULT nextval('neograph_checkpoints_save_seq');
    END IF;

    IF to_regclass('neograph_checkpoints_recent') IS NOT NULL THEN
        DROP INDEX IF EXISTS neograph_checkpoints_recent;
    END IF;

    IF to_regclass('neograph_checkpoints_save_order') IS NULL THEN
        CREATE INDEX IF NOT EXISTS neograph_checkpoints_save_order
            ON neograph_checkpoints (thread_id, save_seq DESC NULLS LAST, timestamp_ms DESC, step DESC);
    END IF;
END $$;

-- The value of a checkpoint that is not the same value as the one stored at its
-- (thread_id, channel, version), under an id made from the text it is stored as. The row of that
-- checkpoint names the id (column digest) in its shape. A row is written once.
CREATE TABLE IF NOT EXISTS neograph_checkpoint_blob_variants (
    thread_id  TEXT   NOT NULL,
    channel    TEXT   NOT NULL,
    version    BIGINT NOT NULL,
    digest     TEXT   NOT NULL,
    blob_data  JSONB  NOT NULL,
    blob_text  TEXT   NOT NULL,
    PRIMARY KEY (thread_id, channel, version, digest)
);

CREATE TABLE IF NOT EXISTS neograph_checkpoint_managed_budget_obligations (
    thread_id TEXT PRIMARY KEY
);

CREATE TABLE IF NOT EXISTS neograph_checkpoint_managed_budget_migrations (
    migration_id TEXT PRIMARY KEY
);

CREATE TABLE IF NOT EXISTS neograph_checkpoint_managed_budget_heads (
    thread_id TEXT PRIMARY KEY,
    head_json JSONB NOT NULL
);

CREATE TABLE IF NOT EXISTS neograph_checkpoint_managed_budget_effects (
    thread_id TEXT NOT NULL,
    bank_generation TEXT NOT NULL,
    effect_id TEXT NOT NULL,
    effect_json JSONB NOT NULL,
    PRIMARY KEY (thread_id, bank_generation, effect_id)
);

CREATE TABLE IF NOT EXISTS checkpoint_run_fences (
    owner_scope TEXT NOT NULL,
    run_id      TEXT NOT NULL,
    fence       NUMERIC(20, 0) NOT NULL CHECK (fence > 0),
    PRIMARY KEY (owner_scope, run_id)
);

)SQL";

constexpr const char* kSqlFenceRaise = R"SQL(
INSERT INTO checkpoint_run_fences (owner_scope, run_id, fence)
VALUES ($1, $2, $3::numeric)
ON CONFLICT (owner_scope, run_id) DO UPDATE
    SET fence = GREATEST(checkpoint_run_fences.fence, EXCLUDED.fence)
RETURNING fence
)SQL";

// A writer's compare: a share lock on the run's fence row, held until the write transaction ends. Writers of one run
// at the same fence do not wait for each other; a raise (kSqlFenceRaise updates the row) waits until they commit, and
// a writer that comes after a raise reads the raised fence.
constexpr const char* kSqlFenceShare = R"SQL(
SELECT fence FROM checkpoint_run_fences
WHERE owner_scope = $1 AND run_id = $2
FOR SHARE
)SQL";

// A run without a fence row yet: the first writer creates it at its fence. A concurrent raise wins the conflict or
// waits for this transaction; either way the row returned is the stored fence the writer is compared with.
constexpr const char* kSqlFenceCreate = R"SQL(
INSERT INTO checkpoint_run_fences (owner_scope, run_id, fence)
VALUES ($1, $2, $3::numeric)
ON CONFLICT (owner_scope, run_id) DO UPDATE
    SET fence = GREATEST(checkpoint_run_fences.fence, EXCLUDED.fence)
RETURNING fence
)SQL";

// load_fence: the stored fence, without a lock.
constexpr const char* kSqlFenceSelect = R"SQL(
SELECT fence FROM checkpoint_run_fences
WHERE owner_scope = $1 AND run_id = $2
)SQL";

// A writer whose fence is above the stored one moves the row up to it.
constexpr const char* kSqlFenceAdvance = R"SQL(
UPDATE checkpoint_run_fences SET fence = $3::numeric
WHERE owner_scope = $1 AND run_id = $2 AND fence < $3::numeric
RETURNING fence
)SQL";

std::uint64_t raise_fence_on_conn(pg_conn* conn,
                                  const std::string& owner_scope,
                                  const std::string& run_id,
                                  std::uint64_t min_fence) {
    auto res = exec_params(conn, kSqlFenceRaise, {owner_scope, run_id, std::to_string(min_fence)});
    if (PQntuples(res) != 1) {
        throw std::runtime_error("PostgresCheckpointStore: raise_fence returned no row");
    }
    return std::stoull(col_text(res, 0, 0));
}

std::uint64_t check_fence_on_conn(const PostgresCheckpointStore* store,
                                  pg_conn* conn,
                                  const CheckpointWriteFence& fence) {
    fence.validate();
    if (!fence.active()) return 0;
    const std::string fence_str = std::to_string(fence.fence);
    const auto refuse = [&fence](std::uint64_t stored) {
        throw CheckpointWriteFenceError(CheckpointWriteFenceRefusal{
            fence.owner_scope, fence.run_id, fence.fence, stored});
    };
    auto shared = exec_prepared_cached(store, conn, kSqlFenceShare, {fence.owner_scope, fence.run_id});
    if (PQntuples(shared) == 0) {
        auto created = exec_prepared_cached(store, conn, kSqlFenceCreate, {fence.owner_scope, fence.run_id, fence_str});
        if (PQntuples(created) != 1) {
            throw std::runtime_error("PostgresCheckpointStore: fence row was not created");
        }
        const std::uint64_t stored = std::stoull(col_text(created, 0, 0));
        if (stored > fence.fence) refuse(stored);
        return stored;
    }
    const std::uint64_t stored = std::stoull(col_text(shared, 0, 0));
    if (stored > fence.fence) refuse(stored);
    if (stored == fence.fence) return stored;
    auto advanced = exec_prepared_cached(store, conn, kSqlFenceAdvance, {fence.owner_scope, fence.run_id, fence_str});
    if (PQntuples(advanced) != 1) {
        throw std::runtime_error("PostgresCheckpointStore: fence row did not advance");
    }
    return std::stoull(col_text(advanced, 0, 0));
}

std::uint64_t check_fence_on_conn(pg_conn* conn, const CheckpointWriteFence& fence) {
    return check_fence_on_conn(nullptr, conn, fence);
}

// Fences, obligations, migration markers, heads and effects outlive drop_schema.
constexpr const char* kDropDDL = R"SQL(
DROP TABLE IF EXISTS neograph_checkpoint_writes;
DROP TABLE IF EXISTS neograph_checkpoint_blob_variants;
DROP TABLE IF EXISTS neograph_checkpoint_blobs;
DROP TABLE IF EXISTS neograph_checkpoints;
)SQL";

// ── save-all statement ────────────────────────────────────────────────
//
// CTE-driven — one statement, one round-trip. The blob payload is a
// JSON array of {t,c,v,b} rows; jsonb_to_recordset unpacks it inside
// PG. The conflict branch of the blob insert changes nothing in a row: it
// reports a row whose stored text differs from the payload's, and every row
// written before blob_text existed (its value is what its JSONB text parses
// to, which only the caller can compare). When one is reported the statement
// writes no checkpoint row and returns those channels, with what is stored;
// the caller decides on the values and finishes the save with
// kSqlSaveWithVariants. That's a simpler escape path than building a PG text-array
// literal for vector<string> in C++.
//
// Sent via PQexecParams (not a server-side prepared statement) so
// drop_schema doesn't have to worry about stale cached plans: each
// save() round-trip re-parses, which costs ~100µs vs a ~10ms commit
// fsync — statistical noise on the hot path. The earlier libpqxx
// version used a prepared statement mainly because PQprepare fit
// libpqxx's ergonomics; the libpq rewrite can skip it.

constexpr const char* kSqlSaveAll = R"SQL(
WITH blob_ins AS (
    INSERT INTO neograph_checkpoint_blobs
        (thread_id, channel, version, blob_data, blob_text)
    SELECT t, c, v, b::jsonb, b
      FROM jsonb_to_recordset($1::jsonb) AS x(t text, c text, v bigint, b text)
    ON CONFLICT (thread_id, channel, version) DO UPDATE
        SET blob_text = neograph_checkpoint_blobs.blob_text
        WHERE neograph_checkpoint_blobs.blob_text IS DISTINCT FROM EXCLUDED.blob_text
    RETURNING thread_id, channel, version, blob_text, blob_data
), differing AS (
    SELECT s.channel, s.blob_text,
           CASE WHEN s.blob_text IS NULL THEN s.blob_data::text END AS blob_data
      FROM blob_ins AS s
      JOIN jsonb_to_recordset($1::jsonb) AS x(t text, c text, v bigint, b text)
        ON x.t = s.thread_id AND x.c = s.channel AND x.v = s.version
     WHERE s.blob_text IS DISTINCT FROM x.b
), obligation_ins AS (
    INSERT INTO neograph_checkpoint_managed_budget_obligations (thread_id)
    SELECT $2 WHERE $15::boolean
    ON CONFLICT (thread_id) DO NOTHING
    RETURNING 1
), checkpoint_ins AS (
INSERT INTO neograph_checkpoints
    (thread_id, checkpoint_id, parent_id, current_node, next_nodes,
     interrupt_phase, barrier_state, channel_versions, global_version,
     metadata, step, timestamp_ms, schema_version, checkpoint_shape,
     metadata_text, checkpoint_shape_text, save_seq)
SELECT $2, $3, $4, $5, $6::jsonb, $7, $8::jsonb, $9::jsonb, $10::bigint,
       $11::text::jsonb, $12::bigint, $13::bigint, $14::int, $16::text::jsonb, $11::text, $16::text,
       nextval('neograph_checkpoints_save_seq')
 WHERE NOT EXISTS (SELECT 1 FROM differing)
ON CONFLICT (thread_id, checkpoint_id) DO UPDATE SET
    parent_id        = EXCLUDED.parent_id,
    current_node     = EXCLUDED.current_node,
    next_nodes       = EXCLUDED.next_nodes,
    interrupt_phase  = EXCLUDED.interrupt_phase,
    barrier_state    = EXCLUDED.barrier_state,
    channel_versions = EXCLUDED.channel_versions,
    global_version   = EXCLUDED.global_version,
    metadata         = EXCLUDED.metadata,
    step             = EXCLUDED.step,
    timestamp_ms     = EXCLUDED.timestamp_ms,
    schema_version   = EXCLUDED.schema_version,
    checkpoint_shape = EXCLUDED.checkpoint_shape,
    metadata_text    = EXCLUDED.metadata_text,
    checkpoint_shape_text = EXCLUDED.checkpoint_shape_text,
    save_seq         = EXCLUDED.save_seq
RETURNING save_seq
)
SELECT channel, blob_text, blob_data, NULL::bigint AS save_seq FROM differing
UNION ALL
SELECT NULL::text AS channel, NULL::text AS blob_text, NULL::text AS blob_data, save_seq FROM checkpoint_ins
)SQL";

// The second statement of a save whose channel values kSqlSaveAll reported at an address that holds a
// different text ($1: the second values, each with its id; $16: the shape, which names them; $17: the
// rows without text whose value the save holds, which take its text). The values at their base address
// were written by kSqlSaveAll in the same transaction.
constexpr const char* kSqlSaveWithVariants = R"SQL(
WITH text_fill AS (
    UPDATE neograph_checkpoint_blobs AS stored
       SET blob_text = f.b
      FROM jsonb_to_recordset($17::jsonb) AS f(t text, c text, v bigint, b text)
     WHERE stored.thread_id = f.t AND stored.channel = f.c AND stored.version = f.v
       AND stored.blob_text IS NULL
    RETURNING 1
), variant_ins AS (
    INSERT INTO neograph_checkpoint_blob_variants
        (thread_id, channel, version, digest, blob_data, blob_text)
    SELECT t, c, v, d, b::jsonb, b
      FROM jsonb_to_recordset($1::jsonb) AS y(t text, c text, v bigint, d text, b text)
    ON CONFLICT (thread_id, channel, version, digest) DO NOTHING
    RETURNING 1
), obligation_ins AS (
    INSERT INTO neograph_checkpoint_managed_budget_obligations (thread_id)
    SELECT $2 WHERE $15::boolean
    ON CONFLICT (thread_id) DO NOTHING
    RETURNING 1
)
INSERT INTO neograph_checkpoints
    (thread_id, checkpoint_id, parent_id, current_node, next_nodes,
     interrupt_phase, barrier_state, channel_versions, global_version,
     metadata, step, timestamp_ms, schema_version, checkpoint_shape,
     metadata_text, checkpoint_shape_text, save_seq)
VALUES ($2, $3, $4, $5, $6::jsonb, $7, $8::jsonb, $9::jsonb, $10,
        $11::text::jsonb, $12, $13, $14, $16::text::jsonb, $11::text, $16::text,
        nextval('neograph_checkpoints_save_seq'))
ON CONFLICT (thread_id, checkpoint_id) DO UPDATE SET
    parent_id        = EXCLUDED.parent_id,
    current_node     = EXCLUDED.current_node,
    next_nodes       = EXCLUDED.next_nodes,
    interrupt_phase  = EXCLUDED.interrupt_phase,
    barrier_state    = EXCLUDED.barrier_state,
    channel_versions = EXCLUDED.channel_versions,
    global_version   = EXCLUDED.global_version,
    metadata         = EXCLUDED.metadata,
    step             = EXCLUDED.step,
    timestamp_ms     = EXCLUDED.timestamp_ms,
    schema_version   = EXCLUDED.schema_version,
    checkpoint_shape = EXCLUDED.checkpoint_shape,
    metadata_text    = EXCLUDED.metadata_text,
    checkpoint_shape_text = EXCLUDED.checkpoint_shape_text,
    save_seq         = EXCLUDED.save_seq
RETURNING save_seq
)SQL";

// Single-CTE delta save ([8.O-K1]): checks parent existence + save_seq inside the
// thread transaction, inserts only changed channel blobs, and inserts the
// checkpoint row when no collisions occur.
constexpr const char* kSqlSaveDelta = R"SQL(
WITH parent_ok AS (
    SELECT 1
      FROM neograph_checkpoints
     WHERE thread_id = $2
       AND checkpoint_id = $17
       AND save_seq = $18::bigint
), blob_ins AS (
    INSERT INTO neograph_checkpoint_blobs
        (thread_id, channel, version, blob_data, blob_text)
    SELECT x.t, x.c, x.v, x.b::jsonb, x.b
      FROM jsonb_to_recordset($1::jsonb) AS x(t text, c text, v bigint, b text)
     WHERE EXISTS (SELECT 1 FROM parent_ok)
    ON CONFLICT (thread_id, channel, version) DO UPDATE
        SET blob_text = neograph_checkpoint_blobs.blob_text
        WHERE neograph_checkpoint_blobs.blob_text IS DISTINCT FROM EXCLUDED.blob_text
    RETURNING thread_id, channel, version, blob_text, blob_data
), differing AS (
    SELECT s.channel, s.blob_text,
           CASE WHEN s.blob_text IS NULL THEN s.blob_data::text END AS blob_data
      FROM blob_ins AS s
      JOIN jsonb_to_recordset($1::jsonb) AS x(t text, c text, v bigint, b text)
        ON x.t = s.thread_id AND x.c = s.channel AND x.v = s.version
     WHERE s.blob_text IS DISTINCT FROM x.b
), obligation_ins AS (
    INSERT INTO neograph_checkpoint_managed_budget_obligations (thread_id)
    SELECT $2 WHERE $15::boolean AND EXISTS (SELECT 1 FROM parent_ok)
    ON CONFLICT (thread_id) DO NOTHING
    RETURNING 1
), checkpoint_ins AS (
INSERT INTO neograph_checkpoints
    (thread_id, checkpoint_id, parent_id, current_node, next_nodes,
     interrupt_phase, barrier_state, channel_versions, global_version,
     metadata, step, timestamp_ms, schema_version, checkpoint_shape,
     metadata_text, checkpoint_shape_text, save_seq)
SELECT $2, $3, $4, $5, $6::jsonb, $7, $8::jsonb, $9::jsonb, $10::bigint,
       $11::text::jsonb, $12::bigint, $13::bigint, $14::int, $16::text::jsonb, $11::text, $16::text,
       nextval('neograph_checkpoints_save_seq')
 WHERE EXISTS (SELECT 1 FROM parent_ok)
   AND NOT EXISTS (SELECT 1 FROM differing)
ON CONFLICT (thread_id, checkpoint_id) DO UPDATE SET
    parent_id        = EXCLUDED.parent_id,
    current_node     = EXCLUDED.current_node,
    next_nodes       = EXCLUDED.next_nodes,
    interrupt_phase  = EXCLUDED.interrupt_phase,
    barrier_state    = EXCLUDED.barrier_state,
    channel_versions = EXCLUDED.channel_versions,
    global_version   = EXCLUDED.global_version,
    metadata         = EXCLUDED.metadata,
    step             = EXCLUDED.step,
    timestamp_ms     = EXCLUDED.timestamp_ms,
    schema_version   = EXCLUDED.schema_version,
    checkpoint_shape = EXCLUDED.checkpoint_shape,
    metadata_text    = EXCLUDED.metadata_text,
    checkpoint_shape_text = EXCLUDED.checkpoint_shape_text,
    save_seq         = EXCLUDED.save_seq
RETURNING save_seq
)
SELECT 'stale'::text AS status, NULL::text AS channel, NULL::text AS blob_text,
       NULL::text AS blob_data, NULL::bigint AS save_seq
 WHERE NOT EXISTS (SELECT 1 FROM parent_ok)
UNION ALL
SELECT 'diff'::text AS status, channel, blob_text, blob_data, NULL::bigint AS save_seq
  FROM differing
UNION ALL
SELECT 'ok'::text AS status, NULL::text AS channel, NULL::text AS blob_text,
       NULL::text AS blob_data, save_seq
  FROM checkpoint_ins
)SQL";

// Newest first: a re-saved ID took the newest save_seq. Legacy rows follow.
constexpr const char* kSaveOrder =
    " ORDER BY save_seq DESC NULLS LAST, timestamp_ms DESC, step DESC";

constexpr const char* kSqlRequiresManagedBudget =
    "SELECT 1 FROM neograph_checkpoint_managed_budget_obligations WHERE thread_id = $1";

// The transaction-scoped namespace lock also serializes a missing head's first
// insertion. A hash collision merely serializes unrelated threads.
constexpr const char* kSqlJournalLock =
    "SELECT pg_advisory_xact_lock(hashtextextended($1, 0))";
constexpr const char* kSqlJournalHead =
    "SELECT head_json FROM neograph_checkpoint_managed_budget_heads "
    "WHERE thread_id = $1 FOR UPDATE";
constexpr const char* kSqlJournalWriteHead =
    "INSERT INTO neograph_checkpoint_managed_budget_heads (thread_id, head_json) "
    "VALUES ($1, $2::jsonb) ON CONFLICT (thread_id) "
    "DO UPDATE SET head_json = EXCLUDED.head_json";
constexpr const char* kSqlJournalEffect =
    "SELECT effect_json FROM neograph_checkpoint_managed_budget_effects "
    "WHERE thread_id = $1 AND bank_generation = $2 AND effect_id = $3 FOR UPDATE";
constexpr const char* kSqlJournalWriteEffect =
    "INSERT INTO neograph_checkpoint_managed_budget_effects "
    "(thread_id, bank_generation, effect_id, effect_json) VALUES ($1, $2, $3, $4::jsonb) "
    "ON CONFLICT (thread_id, bank_generation, effect_id) "
    "DO UPDATE SET effect_json = EXCLUDED.effect_json";
constexpr const char* kSqlJournalObligation =
    "INSERT INTO neograph_checkpoint_managed_budget_obligations (thread_id) "
    "VALUES ($1) ON CONFLICT (thread_id) DO NOTHING";

constexpr const char* kSqlSaveAllFenced = R"SQL(
WITH lock_slot AS MATERIALIZED (
    SELECT pg_advisory_xact_lock(hashtextextended($2::text, 0)) AS locked
), fence_check AS MATERIALIZED (
    SELECT f.fence
      FROM lock_slot
      JOIN checkpoint_run_fences AS f
        ON f.owner_scope = $17::text
       AND f.run_id = $18::text
     FOR SHARE OF f
), fence_upsert AS MATERIALIZED (
    INSERT INTO checkpoint_run_fences (owner_scope, run_id, fence)
    SELECT $17::text, $18::text, $19::numeric
      FROM lock_slot
     WHERE NOT EXISTS (SELECT 1 FROM fence_check)
    ON CONFLICT (owner_scope, run_id) DO UPDATE
        SET fence = GREATEST(checkpoint_run_fences.fence, EXCLUDED.fence)
    RETURNING fence
), fence_eff AS MATERIALIZED (
    SELECT fence FROM fence_check
    UNION ALL
    SELECT fence FROM fence_upsert
), gate AS MATERIALIZED (
    SELECT 1 AS ok
      FROM lock_slot
     WHERE EXISTS (SELECT 1 FROM fence_eff WHERE fence = $19::numeric)
), blob_ins AS (
    INSERT INTO neograph_checkpoint_blobs
        (thread_id, channel, version, blob_data, blob_text)
    SELECT x.t, x.c, x.v, x.b::jsonb, x.b
      FROM gate
      CROSS JOIN jsonb_to_recordset($1::jsonb) AS x(t text, c text, v bigint, b text)
    ON CONFLICT (thread_id, channel, version) DO UPDATE
        SET blob_text = neograph_checkpoint_blobs.blob_text
        WHERE neograph_checkpoint_blobs.blob_text IS DISTINCT FROM EXCLUDED.blob_text
    RETURNING thread_id, channel, version, blob_text, blob_data
), differing AS (
    SELECT s.channel, s.blob_text,
           CASE WHEN s.blob_text IS NULL THEN s.blob_data::text END AS blob_data
      FROM blob_ins AS s
      JOIN jsonb_to_recordset($1::jsonb) AS x(t text, c text, v bigint, b text)
        ON x.t = s.thread_id AND x.c = s.channel AND x.v = s.version
     WHERE s.blob_text IS DISTINCT FROM x.b
), obligation_ins AS (
    INSERT INTO neograph_checkpoint_managed_budget_obligations (thread_id)
    SELECT $2::text FROM gate WHERE $15::boolean
    ON CONFLICT (thread_id) DO NOTHING
    RETURNING 1
), checkpoint_ins AS (
INSERT INTO neograph_checkpoints
    (thread_id, checkpoint_id, parent_id, current_node, next_nodes,
     interrupt_phase, barrier_state, channel_versions, global_version,
     metadata, step, timestamp_ms, schema_version, checkpoint_shape,
     metadata_text, checkpoint_shape_text, save_seq)
SELECT $2::text, $3::text, $4::text, $5::text, $6::jsonb, $7::text, $8::jsonb, $9::jsonb, $10::bigint,
       $11::text::jsonb, $12::bigint, $13::bigint, $14::int, $16::text::jsonb, $11::text, $16::text,
       nextval('neograph_checkpoints_save_seq')
  FROM gate
 WHERE NOT EXISTS (SELECT 1 FROM differing)
ON CONFLICT (thread_id, checkpoint_id) DO UPDATE SET
    parent_id        = EXCLUDED.parent_id,
    current_node     = EXCLUDED.current_node,
    next_nodes       = EXCLUDED.next_nodes,
    interrupt_phase  = EXCLUDED.interrupt_phase,
    barrier_state    = EXCLUDED.barrier_state,
    channel_versions = EXCLUDED.channel_versions,
    global_version   = EXCLUDED.global_version,
    metadata         = EXCLUDED.metadata,
    step             = EXCLUDED.step,
    timestamp_ms     = EXCLUDED.timestamp_ms,
    schema_version   = EXCLUDED.schema_version,
    checkpoint_shape = EXCLUDED.checkpoint_shape,
    metadata_text    = EXCLUDED.metadata_text,
    checkpoint_shape_text = EXCLUDED.checkpoint_shape_text,
    save_seq         = EXCLUDED.save_seq
RETURNING save_seq
)
SELECT 'diff'::text AS status, channel, blob_text, blob_data, NULL::bigint AS save_seq,
       NULL::text AS stored_fence
  FROM differing
UNION ALL
SELECT 'ok'::text AS status, NULL::text AS channel, NULL::text AS blob_text,
       NULL::text AS blob_data, save_seq, NULL::text AS stored_fence
  FROM checkpoint_ins
UNION ALL
SELECT 'fence'::text AS status, NULL::text AS channel, NULL::text AS blob_text,
       NULL::text AS blob_data, NULL::bigint AS save_seq,
       (SELECT fence::text FROM fence_eff LIMIT 1) AS stored_fence
 WHERE NOT EXISTS (SELECT 1 FROM gate)
)SQL";

constexpr const char* kSqlSaveDeltaFenced = R"SQL(
WITH lock_slot AS MATERIALIZED (
    SELECT pg_advisory_xact_lock(hashtextextended($2::text, 0)) AS locked
), fence_check AS MATERIALIZED (
    SELECT f.fence
      FROM lock_slot
      JOIN checkpoint_run_fences AS f
        ON f.owner_scope = $19::text
       AND f.run_id = $20::text
     FOR SHARE OF f
), fence_upsert AS MATERIALIZED (
    INSERT INTO checkpoint_run_fences (owner_scope, run_id, fence)
    SELECT $19::text, $20::text, $21::numeric
      FROM lock_slot
     WHERE NOT EXISTS (SELECT 1 FROM fence_check)
    ON CONFLICT (owner_scope, run_id) DO UPDATE
        SET fence = GREATEST(checkpoint_run_fences.fence, EXCLUDED.fence)
    RETURNING fence
), fence_eff AS MATERIALIZED (
    SELECT fence FROM fence_check
    UNION ALL
    SELECT fence FROM fence_upsert
), gate AS MATERIALIZED (
    SELECT 1 AS ok
      FROM lock_slot
     WHERE EXISTS (SELECT 1 FROM fence_eff WHERE fence = $21::numeric)
), parent_ok AS MATERIALIZED (
    SELECT 1 AS ok
      FROM neograph_checkpoints, gate
     WHERE thread_id = $2::text
       AND checkpoint_id = $17::text
       AND save_seq = $18::bigint
), blob_ins AS (
    INSERT INTO neograph_checkpoint_blobs
        (thread_id, channel, version, blob_data, blob_text)
    SELECT x.t, x.c, x.v, x.b::jsonb, x.b
      FROM jsonb_to_recordset($1::jsonb) AS x(t text, c text, v bigint, b text)
     WHERE EXISTS (SELECT 1 FROM parent_ok)
    ON CONFLICT (thread_id, channel, version) DO UPDATE
        SET blob_text = neograph_checkpoint_blobs.blob_text
        WHERE neograph_checkpoint_blobs.blob_text IS DISTINCT FROM EXCLUDED.blob_text
    RETURNING thread_id, channel, version, blob_text, blob_data
), differing AS (
    SELECT s.channel, s.blob_text,
           CASE WHEN s.blob_text IS NULL THEN s.blob_data::text END AS blob_data
      FROM blob_ins AS s
      JOIN jsonb_to_recordset($1::jsonb) AS x(t text, c text, v bigint, b text)
        ON x.t = s.thread_id AND x.c = s.channel AND x.v = s.version
     WHERE s.blob_text IS DISTINCT FROM x.b
), obligation_ins AS (
    INSERT INTO neograph_checkpoint_managed_budget_obligations (thread_id)
    SELECT $2::text WHERE $15::boolean AND EXISTS (SELECT 1 FROM parent_ok)
    ON CONFLICT (thread_id) DO NOTHING
    RETURNING 1
), checkpoint_ins AS (
INSERT INTO neograph_checkpoints
    (thread_id, checkpoint_id, parent_id, current_node, next_nodes,
     interrupt_phase, barrier_state, channel_versions, global_version,
     metadata, step, timestamp_ms, schema_version, checkpoint_shape,
     metadata_text, checkpoint_shape_text, save_seq)
SELECT $2::text, $3::text, $4::text, $5::text, $6::jsonb, $7::text, $8::jsonb, $9::jsonb, $10::bigint,
       $11::text::jsonb, $12::bigint, $13::bigint, $14::int, $16::text::jsonb, $11::text, $16::text,
       nextval('neograph_checkpoints_save_seq')
 WHERE EXISTS (SELECT 1 FROM parent_ok)
   AND NOT EXISTS (SELECT 1 FROM differing)
ON CONFLICT (thread_id, checkpoint_id) DO UPDATE SET
    parent_id        = EXCLUDED.parent_id,
    current_node     = EXCLUDED.current_node,
    next_nodes       = EXCLUDED.next_nodes,
    interrupt_phase  = EXCLUDED.interrupt_phase,
    barrier_state    = EXCLUDED.barrier_state,
    channel_versions = EXCLUDED.channel_versions,
    global_version   = EXCLUDED.global_version,
    metadata         = EXCLUDED.metadata,
    step             = EXCLUDED.step,
    timestamp_ms     = EXCLUDED.timestamp_ms,
    schema_version   = EXCLUDED.schema_version,
    checkpoint_shape = EXCLUDED.checkpoint_shape,
    metadata_text    = EXCLUDED.metadata_text,
    checkpoint_shape_text = EXCLUDED.checkpoint_shape_text,
    save_seq         = EXCLUDED.save_seq
RETURNING save_seq
)
SELECT 'fence'::text AS status, NULL::text AS channel, NULL::text AS blob_text,
       NULL::text AS blob_data, NULL::bigint AS save_seq,
       (SELECT fence::text FROM fence_eff LIMIT 1) AS stored_fence
 WHERE NOT EXISTS (SELECT 1 FROM gate)
UNION ALL
SELECT 'stale'::text AS status, NULL::text AS channel, NULL::text AS blob_text,
       NULL::text AS blob_data, NULL::bigint AS save_seq,
       NULL::text AS stored_fence
 WHERE EXISTS (SELECT 1 FROM gate)
   AND NOT EXISTS (SELECT 1 FROM parent_ok)
UNION ALL
SELECT 'diff'::text AS status, channel, blob_text, blob_data, NULL::bigint AS save_seq,
       NULL::text AS stored_fence
  FROM differing
UNION ALL
SELECT 'ok'::text AS status, NULL::text AS channel, NULL::text AS blob_text,
       NULL::text AS blob_data, save_seq, NULL::text AS stored_fence
  FROM checkpoint_ins
)SQL";

constexpr const char* kSqlPutWriteSeq =
    "SELECT COALESCE(MAX(seq), -1) + 1 AS next_seq "
    "FROM neograph_checkpoint_writes "
    "WHERE thread_id = $1::text AND parent_checkpoint_id = $2::text";

constexpr const char* kSqlPutWriteInsert =
    "INSERT INTO neograph_checkpoint_writes "
    "(thread_id, parent_checkpoint_id, seq, task_id, task_path, "
    " node_name, writes_json, command_json, sends_json, step, "
    " timestamp_ms) "
    "VALUES ($1::text, $2::text, $3::int, $4::text, $5::text, $6::text, "
    "        $7::jsonb, $8::jsonb, $9::jsonb, $10::bigint, $11::bigint)";

constexpr const char* kSqlPutWriteFast = R"SQL(
WITH lock_slot AS MATERIALIZED (
    SELECT pg_advisory_xact_lock(
        hashtextextended($1::text, hashtext($2::text)::bigint)
    ) AS locked
), fence_check AS MATERIALIZED (
    SELECT f.fence
      FROM lock_slot
      JOIN checkpoint_run_fences AS f
        ON $11::boolean
       AND f.owner_scope = $12::text
       AND f.run_id = $13::text
     FOR SHARE OF f
), fence_upsert AS MATERIALIZED (
    INSERT INTO checkpoint_run_fences (owner_scope, run_id, fence)
    SELECT $12::text, $13::text, $14::numeric
      FROM lock_slot
     WHERE $11::boolean
       AND NOT EXISTS (SELECT 1 FROM fence_check)
    ON CONFLICT (owner_scope, run_id) DO UPDATE
        SET fence = GREATEST(checkpoint_run_fences.fence, EXCLUDED.fence)
    RETURNING fence
), fence_eff AS MATERIALIZED (
    SELECT fence FROM fence_check
    UNION ALL
    SELECT fence FROM fence_upsert
), inserted AS (
    INSERT INTO neograph_checkpoint_writes
        (thread_id, parent_checkpoint_id, seq, task_id, task_path,
         node_name, writes_json, command_json, sends_json, step,
         timestamp_ms)
    SELECT $1::text, $2::text,
           COALESCE((
               SELECT MAX(seq)
                 FROM neograph_checkpoint_writes
                WHERE thread_id = $1::text
                  AND parent_checkpoint_id = $2::text
           ), -1) + 1,
           $3::text, $4::text, $5::text,
           $6::jsonb, $7::jsonb, $8::jsonb,
           $9::bigint, $10::bigint
      FROM lock_slot
     WHERE (NOT $11::boolean)
        OR EXISTS (SELECT 1 FROM fence_eff WHERE fence = $14::numeric)
    RETURNING 1 AS ok
)
SELECT (SELECT ok FROM inserted LIMIT 1) AS inserted_ok,
       (SELECT fence::text FROM fence_eff LIMIT 1) AS stored_fence
)SQL";

constexpr const char* kSqlPutWriteBatchFast = R"SQL(
WITH lock_slot AS MATERIALIZED (
    SELECT pg_advisory_xact_lock(
        hashtextextended($1::text, hashtext($2::text)::bigint)
    ) AS locked
), fence_check AS MATERIALIZED (
    SELECT f.fence
      FROM lock_slot
      JOIN checkpoint_run_fences AS f
        ON $4::boolean
       AND f.owner_scope = $5::text
       AND f.run_id = $6::text
     FOR SHARE OF f
), fence_upsert AS MATERIALIZED (
    INSERT INTO checkpoint_run_fences (owner_scope, run_id, fence)
    SELECT $5::text, $6::text, $7::numeric
      FROM lock_slot
     WHERE $4::boolean
       AND NOT EXISTS (SELECT 1 FROM fence_check)
    ON CONFLICT (owner_scope, run_id) DO UPDATE
        SET fence = GREATEST(checkpoint_run_fences.fence, EXCLUDED.fence)
    RETURNING fence
), fence_eff AS MATERIALIZED (
    SELECT fence FROM fence_check
    UNION ALL
    SELECT fence FROM fence_upsert
), gate AS MATERIALIZED (
    SELECT ((NOT $4::boolean) OR EXISTS (SELECT 1 FROM fence_eff WHERE fence = $7::numeric)) AS fast_ok
), base_seq AS MATERIALIZED (
    SELECT COALESCE(MAX(seq), -1) AS max_seq
      FROM neograph_checkpoint_writes, lock_slot
     WHERE thread_id = $1::text
       AND parent_checkpoint_id = $2::text
), inserted AS (
    INSERT INTO neograph_checkpoint_writes
        (thread_id, parent_checkpoint_id, seq, task_id, task_path,
         node_name, writes_json, command_json, sends_json, step,
         timestamp_ms)
    SELECT $1::text, $2::text, bs.max_seq + x.ord,
           x.task_id, x.task_path, x.node_name,
           x.writes_json::jsonb, x.command_json::jsonb, x.sends_json::jsonb,
           x.step, x.timestamp_ms
      FROM base_seq bs, gate g,
           jsonb_to_recordset($3::jsonb) AS x(
               ord int, task_id text, task_path text, node_name text,
               writes_json text, command_json text, sends_json text,
               step bigint, timestamp_ms bigint
           )
     WHERE g.fast_ok
    RETURNING seq
)
SELECT (SELECT COUNT(*) FROM inserted) AS inserted_count,
       (SELECT fence::text FROM fence_eff LIMIT 1) AS stored_fence
)SQL";

constexpr const char* kSqlClearWritesSql =
    "DELETE FROM neograph_checkpoint_writes "
    "WHERE thread_id = $1::text AND parent_checkpoint_id = $2::text";

constexpr const char* kSqlClearWritesFast = R"SQL(
WITH fence_check AS MATERIALIZED (
    SELECT fence
      FROM checkpoint_run_fences
     WHERE $3::boolean
       AND owner_scope = $4::text
       AND run_id = $5::text
     FOR SHARE
), fence_upsert AS MATERIALIZED (
    INSERT INTO checkpoint_run_fences (owner_scope, run_id, fence)
    SELECT $4::text, $5::text, $6::numeric
     WHERE $3::boolean
       AND NOT EXISTS (SELECT 1 FROM fence_check)
    ON CONFLICT (owner_scope, run_id) DO UPDATE
        SET fence = GREATEST(checkpoint_run_fences.fence, EXCLUDED.fence)
    RETURNING fence
), fence_eff AS MATERIALIZED (
    SELECT fence FROM fence_check
    UNION ALL
    SELECT fence FROM fence_upsert
), gate AS MATERIALIZED (
    SELECT ((NOT $3::boolean) OR EXISTS (SELECT 1 FROM fence_eff WHERE fence = $6::numeric)) AS ok
), deleted AS (
    DELETE FROM neograph_checkpoint_writes
     WHERE thread_id = $1::text
       AND parent_checkpoint_id = $2::text
       AND (SELECT ok FROM gate)
     RETURNING 1
)
SELECT (SELECT ok FROM gate) AS ok,
       (SELECT fence::text FROM fence_eff LIMIT 1) AS stored_fence,
       (SELECT count(*) FROM deleted) AS deleted_count
)SQL";

constexpr const char* kSqlGetWrites =
    "SELECT task_id, task_path, node_name, writes_json, command_json, "
    "       sends_json, step, timestamp_ms "
    "FROM neograph_checkpoint_writes "
    "WHERE thread_id = $1::text AND parent_checkpoint_id = $2::text "
    "ORDER BY seq ASC";

using Journal = detail::ManagedBudgetJournalAccess;

json journal_row(PGresult* result) {
    return PQntuples(result) == 0 ? json() : parse_jsonb_text(col_text(result, 0, 0));
}

std::string journal_key(const std::shared_ptr<OwnedManagedBudgetLease>& lease) {
    if (!lease) throw std::invalid_argument("Managed budget operation requires an owned lease");
    return Journal::storage_key(lease->scope());
}

template <typename Fn>
auto journal_transaction(pg_conn* c, const std::string& key, Fn&& operation,
                         const PostgresCheckpointStore* store = nullptr) {
    try {
        (void)exec_sql(c, "BEGIN");
        if (store) {
            (void)exec_prepared_cached(store, c, kSqlJournalLock, {key});
        } else {
            (void)exec_params(c, kSqlJournalLock, {key});
        }
        auto result = operation();
        (void)exec_sql(c, "COMMIT");
        return result;
    } catch (const BrokenConnection& error) {
        // A lost COMMIT response must never replay a bank mutation.
        throw JournalConnectionFailure(
            std::string("Managed budget transaction outcome uncertain: ") + error.what());
    } catch (...) {
        const auto error = std::current_exception();
        try { (void)exec_sql(c, "ROLLBACK"); } catch (...) {}
        std::rethrow_exception(error);
    }
}

void journal_write_head(pg_conn* c, const std::string& key, const json& head,
                        const PostgresCheckpointStore* store = nullptr) {
    if (store) {
        (void)exec_prepared_cached(store, c, kSqlJournalWriteHead, {key, head.dump()});
        (void)exec_prepared_cached(store, c, kSqlJournalObligation, {key});
    } else {
        (void)exec_params(c, kSqlJournalWriteHead, {key, head.dump()});
        (void)exec_params(c, kSqlJournalObligation, {key});
    }
}

// Selector used by load_latest / load_by_id / list.
constexpr const char* kSelectCols =
    "thread_id, checkpoint_id, parent_id, current_node, next_nodes, "
    "interrupt_phase, barrier_state, channel_versions, global_version, "
    "metadata, metadata_text, step, timestamp_ms, schema_version, "
    "checkpoint_shape, checkpoint_shape_text, save_seq";

const char* sql_load_latest() {
    static const std::string sql = std::string("SELECT ") + kSelectCols +
                                   " FROM neograph_checkpoints WHERE thread_id = $1::text" +
                                   kSaveOrder + " LIMIT 1";
    return sql.c_str();
}

const char* sql_load_by_id() {
    static const std::string sql = std::string("SELECT ") + kSelectCols +
                                   " FROM neograph_checkpoints WHERE checkpoint_id = $1::text LIMIT 1";
    return sql.c_str();
}

constexpr const char* kSqlLoadMetadataById =
    "SELECT thread_id, checkpoint_id, schema_version "
    "FROM neograph_checkpoints WHERE checkpoint_id = $1::text LIMIT 1";

const char* sql_list_checkpoints() {
    static const std::string sql = std::string("SELECT ") + kSelectCols +
                                   " FROM neograph_checkpoints WHERE thread_id = $1::text" +
                                   kSaveOrder + " LIMIT $2::int";
    return sql.c_str();
}

// JSONB is a query projection, not authenticated custody: it reorders object
// members and collapses duplicate keys. Never fall back when raw text exists
// but is invalid. Old JSONB-only rows still need genuine archive verification.
json stored_json(PGresult* result, int row, const char* raw_name, const char* projection_name) {
    const auto raw_column = col_idx(result, raw_name);
    if (!PQgetisnull(result, row, raw_column))
        return parse_own_json(col_text(result, row, raw_column));
    return parse_jsonb_text(col_text(result, row, col_idx(result, projection_name)));
}

constexpr const char* kSqlRetainedMigration =
    "INSERT INTO neograph_checkpoint_managed_budget_migrations (migration_id) "
    "VALUES ('retained-provider-finite-scope/v2') ON CONFLICT (migration_id) DO NOTHING "
    "RETURNING migration_id";
constexpr const char* kSqlRetainedMetadata =
    "SELECT thread_id, metadata, metadata_text FROM neograph_checkpoints";

bool retained_row_requires_obligation(PGresult* result, int row) {
    try {
        Checkpoint checkpoint;
        checkpoint.metadata = stored_json(result, row, "metadata_text", "metadata");
        restore_checkpoint_storage_envelope(checkpoint);
        return Journal::checkpoint_requires_obligation(checkpoint);
    } catch (const std::exception&) {
        return true; // Malformed retained custody is denial-only evidence.
    }
}

void initialize_schema(pg_conn* connection) {
    // Schema DDL, marker, and backfill run under the namespace advisory lock
    // so concurrent store constructors and slot rebuilds serialize cleanly.
    journal_transaction(connection, "neograph:retained-provider-finite-scope/v2", [&] {
        (void)exec_sql(connection, kSchemaDDL);
        auto marker = exec_sql(connection, kSqlRetainedMigration);
        if (PQntuples(marker) != 0) {
            auto retained = exec_sql(connection, kSqlRetainedMetadata);
            for (int row = 0; row < PQntuples(retained); ++row)
                if (retained_row_requires_obligation(retained, row))
                    (void)exec_params(connection, kSqlJournalObligation,
                                      {col_text(retained, row, col_idx(retained, "thread_id"))});
        }
        return true;
    });
}

asio::awaitable<void> initialize_schema_async(pg_conn* connection);

// Row → Checkpoint-shell converter. `r` is a PGresult holding one row;
// caller passes `row = 0` for single-row results or iterates.
Checkpoint row_to_shell(PGresult* r, int row) {
    Checkpoint cp;
    cp.thread_id    = col_text(r, row, col_idx(r, "thread_id"));
    cp.id           = col_text(r, row, col_idx(r, "checkpoint_id"));
    cp.parent_id    = col_text(r, row, col_idx(r, "parent_id"));
    cp.current_node = col_text(r, row, col_idx(r, "current_node"));
    cp.next_nodes =
        next_nodes_from_json(parse_jsonb_text(col_text(r, row, col_idx(r, "next_nodes"))));
    cp.interrupt_phase = parse_checkpoint_phase(col_text(r, row, col_idx(r, "interrupt_phase")));
    cp.barrier_state =
        barrier_state_from_json(parse_jsonb_text(col_text(r, row, col_idx(r, "barrier_state"))));
    cp.metadata       = stored_json(r, row, "metadata_text", "metadata");
    cp.step           = col_i64(r, row, col_idx(r, "step"));
    cp.timestamp      = col_i64(r, row, col_idx(r, "timestamp_ms"));
    cp.schema_version = col_int(r, row, col_idx(r, "schema_version"));
    return cp;
}

struct LoadedShell {
    Checkpoint    cp;
    json          channel_versions;
    json          checkpoint_shape;
    int64_t       global_version = 0;
    std::uint64_t save_seq       = 0;
};

LoadedShell row_to_loaded(PGresult* r, int row) {
    LoadedShell ls;
    ls.cp               = row_to_shell(r, row);
    ls.channel_versions = parse_jsonb_text(col_text(r, row, col_idx(r, "channel_versions")));
    ls.checkpoint_shape = stored_json(r, row, "checkpoint_shape_text", "checkpoint_shape");
    ls.global_version   = col_i64(r, row, col_idx(r, "global_version"));
    const int seq_col   = col_idx(r, "save_seq");
    if (!PQgetisnull(r, row, seq_col)) {
        const int64_t seq = col_i64(r, row, seq_col);
        if (seq > 0) ls.save_seq = static_cast<std::uint64_t>(seq);
    }
    return ls;
}

constexpr const char* kSqlFetchBaseBlobs = R"SQL(
SELECT b.channel, b.blob_data, b.blob_text
FROM neograph_checkpoint_blobs AS b
JOIN jsonb_each_text($2::jsonb) AS cv(channel, version)
  ON b.channel = cv.channel
 AND b.version = cv.version::bigint
WHERE b.thread_id = $1
)SQL";

constexpr const char* kSqlFetchVariantBlobs = R"SQL(
SELECT v.channel, v.blob_data, v.blob_text
FROM neograph_checkpoint_blob_variants AS v
JOIN jsonb_to_recordset($2::jsonb) AS req(c text, v bigint, d text)
  ON v.channel = req.c
 AND v.version = req.v
 AND v.digest = req.d
WHERE v.thread_id = $1
)SQL";

struct BlobFetchBatches {
    json at_base      = json::object();
    json variant_reqs = json::array();
};

BlobFetchBatches partition_blob_requests(const json&                             channel_versions,
                                         const std::map<std::string, std::string>& variants) {
    BlobFetchBatches batches;
    if (!channel_versions.is_object() || channel_versions.empty()) return batches;
    for (auto [name, ver] : channel_versions.items()) {
        const auto variant = variants.find(name);
        if (variant == variants.end()) {
            batches.at_base[name] = ver.get<int64_t>();
        } else {
            batches.variant_reqs.push_back(
                json{{"c", name}, {"v", ver.get<int64_t>()}, {"d", variant->second}});
        }
    }
    return batches;
}

// Fetch blobs for all (thread, channel, version[, digest]) addresses named in
// channel_versions/variants in at most 2 batched queries (1 base + 1 variant).
std::map<std::string, json> fetch_blobs(pg_conn*                                  c,
                                        const std::string&                        thread_id,
                                        const json&                               channel_versions,
                                        const std::map<std::string, std::string>& variants,
                                        const PostgresCheckpointStore*            store = nullptr) {
    std::map<std::string, json> out;
    const auto                  batches = partition_blob_requests(channel_versions, variants);
    if (!batches.at_base.empty()) {
        auto res = store
                       ? exec_prepared_cached(store, c, kSqlFetchBaseBlobs,
                                              {thread_id, batches.at_base.dump()})
                       : exec_params(c, kSqlFetchBaseBlobs, {thread_id, batches.at_base.dump()});
        for (int row = 0; row < PQntuples(res); ++row) {
            out.emplace(col_text(res, row, 0), stored_json(res, row, "blob_text", "blob_data"));
        }
    }
    if (!batches.variant_reqs.empty()) {
        auto res = store
                       ? exec_prepared_cached(store, c, kSqlFetchVariantBlobs,
                                              {thread_id, batches.variant_reqs.dump()})
                       : exec_params(c, kSqlFetchVariantBlobs, {thread_id, batches.variant_reqs.dump()});
        for (int row = 0; row < PQntuples(res); ++row) {
            out.emplace(col_text(res, row, 0), stored_json(res, row, "blob_text", "blob_data"));
        }
    }
    return out;
}

// The second values the shape of a row names. A shape that this build does not read is refused here.
std::map<std::string, std::string> shape_variants(const json& checkpoint_shape) {
    if (checkpoint_shape.is_null()) return {};
    return detail::checkpoint_shape_blob_variants(checkpoint_shape);
}

Checkpoint finish_load(pg_conn* c, LoadedShell ls, const PostgresCheckpointStore* store = nullptr) {
    auto blobs = fetch_blobs(c, ls.cp.thread_id, ls.channel_versions,
                             shape_variants(ls.checkpoint_shape), store);
    ls.cp.channel_values = materialize_channel_values(ls.channel_versions, blobs,
                                                      static_cast<uint64_t>(ls.global_version));
    if (!ls.checkpoint_shape.is_null())
        restore_checkpoint_storage_shape(ls.cp, ls.checkpoint_shape, blobs);
    restore_checkpoint_storage_envelope(ls.cp);
    return ls.cp;
}

struct PgLineageChannel {
    int64_t     version = 0;
    std::string variant_digest;
};

struct PgLineageEntry {
    std::string                             thread_id;
    std::uint64_t                           save_seq = 0;
    std::map<std::string, PgLineageChannel> channels;
    std::uint32_t                           schema_version   = 0;
    bool                                    saved_in_process = false;
};

struct PreparedPgSave {
    std::vector<std::string>                params;
    std::map<std::string, std::string>      inherited_variants;
    std::map<std::string, PgLineageChannel> channels;
    bool                                    is_delta = false;
};

PreparedPgSave build_pg_save_params_impl(
    const Checkpoint& cp,
    const detail::CheckpointSaveDelta* delta,
    const PgLineageEntry* parent_entry) {
    const auto     metadata = checkpoint_storage_metadata(cp);
    PreparedPgSave out;
    const bool use_delta =
        delta != nullptr && parent_entry != nullptr &&
        !delta->inherited_channels.empty() &&
        delta->parent_token != 0 &&
        cp.parent_id == delta->parent_id &&
        parent_entry->thread_id == cp.thread_id &&
        parent_entry->save_seq == delta->parent_token;
    out.is_delta = use_delta;

    json payload = json::array();
    if (cp.channel_values.is_object() && cp.channel_values.contains("channels")) {
        const auto& channels = cp.channel_values.at("channels");
        if (channels.is_object()) {
            for (const auto& [name, channel] : channels.items()) {
                if (!checkpoint_channel_blob_eligible(channel)) continue;
                const int64_t ver = channel.at("version").get<int64_t>();
                if (use_delta && delta->inherited_channels.contains(name)) {
                    const auto pit = parent_entry->channels.find(name);
                    if (pit != parent_entry->channels.end() && pit->second.version == ver) {
                        if (!pit->second.variant_digest.empty()) {
                            out.inherited_variants.emplace(name, pit->second.variant_digest);
                        }
                        out.channels.emplace(name, pit->second);
                        continue;
                    }
                }
                payload.push_back(json{{"t", cp.thread_id}, {"c", name},
                    {"v", ver},
                    {"b", to_jsonb_text(channel.at("value"))}});
                out.channels.emplace(name, PgLineageChannel{ver, {}});
            }
        }
    }
    const auto versions = extract_channel_versions(cp.channel_values);
    int64_t global_version = 0;
    if (cp.channel_values.is_object() && cp.channel_values.contains("global_version")) {
        const auto& value = cp.channel_values.at("global_version");
        if (value.is_number_unsigned()) {
            const auto version = value.get<uint64_t>();
            if (version <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
                global_version = static_cast<int64_t>(version);
        } else if (value.is_number_integer()) {
            const auto version = value.get<int64_t>();
            if (version >= 0) global_version = version;
        }
    }
    const std::string shape_text = out.inherited_variants.empty()
        ? checkpoint_storage_shape(cp).dump()
        : detail::checkpoint_storage_shape_with_variants(cp, out.inherited_variants).dump();
    out.params = {payload.dump(), cp.thread_id, cp.id, cp.parent_id, cp.current_node,
        to_jsonb_text(next_nodes_to_json(cp.next_nodes)), to_string(cp.interrupt_phase),
        to_jsonb_text(barrier_state_to_json(cp.barrier_state)), versions.dump(),
        std::to_string(global_version), to_jsonb_text(metadata), std::to_string(cp.step),
        std::to_string(cp.timestamp), std::to_string(cp.schema_version),
        Journal::checkpoint_requires_obligation(cp) ? "true" : "false",
        shape_text};
    if (use_delta) {
        out.params.push_back(delta->parent_id);
        out.params.push_back(std::to_string(parent_entry->save_seq));
    }
    return out;
}

std::vector<std::string> checkpoint_save_params(const Checkpoint& cp) {
    return build_pg_save_params_impl(cp, nullptr, nullptr).params;
}

// The value of a channel of a checkpoint.
json channel_value(const Checkpoint& cp, const std::string& channel) {
    return cp.channel_values.at("channels").at(channel).at("value");
}

// The parameters of kSqlSaveWithVariants for a save that kSqlSaveAll (or kSqlSaveDelta) answered with `differing`.
std::vector<std::string> save_with_variants_params(
    const Checkpoint& cp,
    std::vector<std::string> params,
    PGresult* differing,
    const std::map<std::string, std::string>* initial_variants = nullptr,
    std::map<std::string, PgLineageChannel>* io_channels = nullptr) {
    std::map<std::string, std::string> variants =
        initial_variants ? *initial_variants : std::map<std::string, std::string>{};
    json                               rows        = json::array();
    json                               fills       = json::array();
    const int                          stored_text = col_idx(differing, "blob_text");
    for (int row = 0; row < PQntuples(differing); ++row) {
        const auto name  = col_text(differing, row, col_idx(differing, "channel"));
        const auto value = channel_value(cp, name);
        json       stored_value;
        try {
            stored_value = stored_json(differing, row, "blob_text", "blob_data");
        } catch (const json::parse_error&) {
            throw CheckpointStoredValueDamaged(
                cp.thread_id, name, cp.channel_values.at("channels").at(name).at("version").get<int64_t>());
        }
        if (detail::checkpoint_blob_values_equal(stored_value, value)) {
            if (PQgetisnull(differing, row, stored_text))
                fills.push_back(json{{"t", cp.thread_id}, {"c", name},
                                     {"v", cp.channel_values.at("channels").at(name).at("version").get<int64_t>()},
                                     {"b", to_jsonb_text(value)}});
            continue;
        }
        auto text = to_jsonb_text(value);
        auto id   = detail::checkpoint_blob_variant_id(text);
        rows.push_back(json{{"t", cp.thread_id}, {"c", name},
                            {"v", cp.channel_values.at("channels").at(name).at("version").get<int64_t>()},
                            {"d", id}, {"b", std::move(text)}});
        if (io_channels) (*io_channels)[name].variant_digest = id;
        variants.emplace(name, std::move(id));
    }
    params.resize(16);
    params.at(0)  = rows.dump();
    params.at(15) = detail::checkpoint_storage_shape_with_variants(cp, variants).dump();
    params.push_back(fills.dump());
    return params;
}

[[noreturn]] void throw_lost_checkpoint(const Checkpoint& cp) {
    throw std::runtime_error("PostgresCheckpointStore: checkpoint " + cp.id +
                             " could not be stored beside the values of its thread");
}

std::uint64_t extract_pg_save_seq(PGresult* res, int row = 0) {
    const int idx = col_idx(res, "save_seq");
    if (PQgetisnull(res, row, idx)) {
        throw std::runtime_error("PostgresCheckpointStore: save statement returned null save_seq");
    }
    const int64_t val = col_i64(res, row, idx);
    if (val <= 0) {
        throw std::runtime_error("PostgresCheckpointStore: save statement returned non-positive save_seq");
    }
    return static_cast<std::uint64_t>(val);
}

// Saves the row and the values of a checkpoint, inside the transaction of its thread: one statement
// when no value of it differs from the value at its address, two when one does.
std::uint64_t save_checkpoint_row(
    const PostgresCheckpointStore* store,
    pg_conn* c,
    const Checkpoint& cp,
    const std::vector<std::string>& params,
    std::map<std::string, PgLineageChannel>* io_channels = nullptr) {
    auto res = exec_prepared_cached(store, c, kSqlSaveAll, params);
    if (PQntuples(res) == 1 && PQgetisnull(res, 0, col_idx(res, "channel"))) {
        return extract_pg_save_seq(res, 0);
    }
    auto stored = exec_prepared_cached(
        store, c, kSqlSaveWithVariants,
        save_with_variants_params(cp, params, res, nullptr, io_channels));
    if (PQntuples(stored) != 1) throw_lost_checkpoint(cp);
    return extract_pg_save_seq(stored, 0);
}

void journal_check_source(pg_conn* c, const std::string& key,
                          const std::string& id, const std::string& commitment) {
    if (id.empty()) return;
    const auto sql = std::string("SELECT ") + kSelectCols +
        " FROM neograph_checkpoints WHERE thread_id = $1 AND checkpoint_id = $2 FOR UPDATE";
    auto result = exec_params(c, sql.c_str(), {key, id});
    if (PQntuples(result) != 1 ||
        managed_budget_checkpoint_commitment(finish_load(c, row_to_loaded(result, 0))) != commitment)
        throw std::runtime_error("Managed budget source checkpoint is missing or changed");
}

void apply_checkpoint_session_tuning(pg_conn* raw) {
    if (!raw || PQserverVersion(raw) < 120000) return;
    PGresult* r = PQexec(raw, "SET plan_cache_mode = force_generic_plan");
    if (r) PQclear(r);
}

// Wrap a raw connection URL open + status check, throwing on failure.
std::unique_ptr<PgConn> open_conn(const std::string& url) {
    pg_conn* raw = PQconnectdb(url.c_str());
    if (!raw || PQstatus(raw) != CONNECTION_OK) {
        std::string msg = "PostgresCheckpointStore: connection failed: ";
        msg += raw ? PQerrorMessage(raw) : "null PGconn";
        if (raw) PQfinish(raw);
        throw std::runtime_error(msg);
    }
    apply_checkpoint_session_tuning(raw);
    return std::make_unique<PgConn>(raw);
}

asio::awaitable<std::unique_ptr<PgConn>> open_conn_async(const std::string& url);
asio::awaitable<void>                    exec_sql_async(pg_conn* c, const char* sql);

struct PoolSlotWaiter {
    enum class Kind { Sync, Async };

    explicit PoolSlotWaiter(Kind k = Kind::Sync) : kind(k) {}

    Kind                                 kind;
    std::optional<size_t>                slot;
    bool                                 claimed = false;
    std::condition_variable              sync_wake;
    // Read, replaced, and cleared only under PoolWaitState::store->pool_mutex_ so
    // wake-ups, parking, and cancellations are strictly serialized.
    std::function<void(std::error_code)> wake_cb;
};

struct ConnPreparedState {
    std::uint64_t                                epoch   = 0;
    std::unordered_map<const char*, std::string> names;
    std::uint64_t                                next_id = 0;
};

struct PutWriteBatchKey {
    std::string   thread_id;
    std::string   parent_checkpoint_id;
    bool          fence_active = false;
    std::string   owner_scope;
    std::string   run_id;
    std::uint64_t fence = 0;
    auto          operator<=>(const PutWriteBatchKey&) const = default;
};

struct PutWriteEntry {
    std::string                          task_id;
    std::string                          task_path;
    std::string                          node_name;
    std::string                          writes_str;
    std::string                          command_str;
    std::string                          sends_str;
    int64_t                              step      = 0;
    int64_t                              timestamp = 0;
    std::function<void(std::error_code)> wake_cb;
    bool                                 done      = false;
    bool                                 promoted  = false;
    bool                                 in_batch  = false;
    bool                                 cancelled = false;
    std::exception_ptr                   error;
};

struct PutWriteLane {
    bool                                       in_flight = false;
    std::deque<std::shared_ptr<PutWriteEntry>> pending;
};

struct PutWriteCoalescer {
    std::mutex                               mutex;
    std::map<PutWriteBatchKey, PutWriteLane> lanes;
};

struct PoolWaitState {
    static constexpr std::size_t kMaxDeltaLineageEntries   = 512;
    static constexpr std::size_t kMaxFreshUnmanagedThreads = 1024;

    ::neograph::detail::OpenedInProcess              opened;
    std::mutex                                       lifecycle_mutex;
    PostgresCheckpointStore*                         store = nullptr;
    std::deque<std::shared_ptr<PoolSlotWaiter>>      waiters;
    std::vector<size_t>                              lifo_free;
    std::function<void()>                            before_park;
    std::mutex                                       hook_mutex;
    PostgresCheckpointStore::WriteGuard              write_guard;
    PostgresCheckpointStore::RaiseGuard              raise_guard;
    PostgresCheckpointStore::BeforeWriteHook         before_write_hook;
    std::mutex                                       delta_mutex;
    std::unordered_map<std::string, PgLineageEntry>  delta_by_id;
    std::deque<std::string>                          delta_order;
    std::unordered_set<std::string>                  fresh_unmanaged_threads;
    std::deque<std::string>                          fresh_unmanaged_order;
    std::atomic<std::uint64_t>                       schema_epoch{1};
    std::mutex                                       prep_mutex;
    std::unordered_map<pg_conn*, ConnPreparedState>  prepared_by_conn;
    PutWriteCoalescer                                put_coalescer;
};

struct PoolWaitRegistry {
    std::mutex                                                                         mutex;
    std::unordered_map<const PostgresCheckpointStore*, std::shared_ptr<PoolWaitState>> states;
};

PoolWaitRegistry& pool_wait_registry() {
    // Process-lifetime ProcessOwned holder avoids static destruction racing a late store while
    // giving each forked child a fresh, empty, unlocked registry cleanly.
    static auto* registry = new ::neograph::detail::ProcessOwned<PoolWaitRegistry>();
    return registry->get([] { return std::make_unique<PoolWaitRegistry>(); });
}

void register_pool_wait_state(PostgresCheckpointStore* store) {
    auto            state = std::make_shared<PoolWaitState>();
    state->store          = store;
    auto&           registry = pool_wait_registry();
    std::lock_guard lock(registry.mutex);
    auto [it, inserted] = registry.states.emplace(store, std::move(state));
    if (!inserted) {
        throw std::logic_error("PostgresCheckpointStore: duplicate pool sidecar");
    }
}

std::shared_ptr<PoolWaitState> pool_wait_state(const PostgresCheckpointStore* store) {
    auto&           registry = pool_wait_registry();
    std::lock_guard lock(registry.mutex);
    auto            it = registry.states.find(store);
    if (it == registry.states.end()) {
        throw std::logic_error("PostgresCheckpointStore: missing pool sidecar");
    }
    return it->second;
}

void unregister_pool_wait_state(PostgresCheckpointStore* store, std::mutex& pool_mutex) {
    std::shared_ptr<PoolWaitState> state;
    {
        auto&           registry = pool_wait_registry();
        std::lock_guard lock(registry.mutex);
        auto            it = registry.states.find(store);
        if (it != registry.states.end()) {
            state = std::move(it->second);
            registry.states.erase(it);
        }
    }
    if (!state) return;
    std::deque<std::shared_ptr<PoolSlotWaiter>> orphaned_waiters;
    {
        std::lock_guard lifecycle_lock(state->lifecycle_mutex);
        std::lock_guard pool_lock(pool_mutex);
        state->store = nullptr;
        orphaned_waiters.swap(state->waiters);
    }
    for (const auto& waiter : orphaned_waiters) {
        if (auto cb = std::exchange(waiter->wake_cb, nullptr)) {
            try {
                cb(asio::error::operation_aborted);
            } catch (...) {
            }
        }
    }
}

struct PoolWakeAction {
    std::shared_ptr<PoolSlotWaiter>      sync_waiter;
    std::function<void(std::error_code)> async_cb;
};

PoolWakeAction release_slot_locked(PoolWaitState& state, std::queue<size_t>& free_q, size_t idx) {
    PoolWakeAction wake;
    if (!state.waiters.empty()) {
        auto waiter = std::move(state.waiters.front());
        state.waiters.pop_front();
        waiter->slot = idx;
        if (waiter->kind == PoolSlotWaiter::Kind::Sync) {
            wake.sync_waiter = std::move(waiter);
        } else {
            wake.async_cb = std::exchange(waiter->wake_cb, nullptr);
        }
    } else {
        state.lifo_free.push_back(idx);
        free_q.push(idx);
    }
    return wake;
}

void dispatch_pool_wake(PoolWakeAction wake) noexcept {
    try {
        if (wake.sync_waiter) {
            wake.sync_waiter->sync_wake.notify_one();
        } else if (wake.async_cb) {
            wake.async_cb(std::error_code{});
        }
    } catch (...) {
    }
}

std::optional<PgLineageEntry> lookup_pg_lineage(
    const PostgresCheckpointStore* store,
    const std::string& checkpoint_id,
    const std::string& expected_thread_id,
    std::uint64_t expected_save_seq) {
    auto            state = pool_wait_state(store);
    std::lock_guard lock(state->delta_mutex);
    const auto      it = state->delta_by_id.find(checkpoint_id);
    if (it == state->delta_by_id.end()) return std::nullopt;
    if (it->second.thread_id != expected_thread_id ||
        it->second.save_seq != expected_save_seq) {
        return std::nullopt;
    }
    return it->second;
}

void publish_pg_lineage(
    const PostgresCheckpointStore* store,
    const std::string& checkpoint_id,
    PgLineageEntry entry) {
    auto            state = pool_wait_state(store);
    std::lock_guard lock(state->delta_mutex);
    const auto [it, inserted] = state->delta_by_id.insert_or_assign(checkpoint_id, std::move(entry));
    if (!inserted) {
        for (auto qit = state->delta_order.begin(); qit != state->delta_order.end(); ++qit) {
            if (*qit == checkpoint_id) {
                state->delta_order.erase(qit);
                break;
            }
        }
    }
    state->delta_order.push_back(checkpoint_id);
    while (state->delta_order.size() > PoolWaitState::kMaxDeltaLineageEntries) {
        state->delta_by_id.erase(state->delta_order.front());
        state->delta_order.pop_front();
    }
}

void evict_pg_lineage_id(const PostgresCheckpointStore* store, const std::string& checkpoint_id) {
    auto            state = pool_wait_state(store);
    std::lock_guard lock(state->delta_mutex);
    if (state->delta_by_id.erase(checkpoint_id) == 0) return;
    for (auto it = state->delta_order.begin(); it != state->delta_order.end(); ++it) {
        if (*it == checkpoint_id) {
            state->delta_order.erase(it);
            break;
        }
    }
}

void evict_pg_lineage_thread(const PostgresCheckpointStore* store, const std::string& thread_id) {
    auto            state = pool_wait_state(store);
    std::lock_guard lock(state->delta_mutex);
    if (state->fresh_unmanaged_threads.erase(thread_id) != 0) {
        for (auto oit = state->fresh_unmanaged_order.begin();
             oit != state->fresh_unmanaged_order.end(); ++oit) {
            if (*oit == thread_id) {
                state->fresh_unmanaged_order.erase(oit);
                break;
            }
        }
    }
    if (state->delta_by_id.empty()) return;
    for (auto it = state->delta_order.begin(); it != state->delta_order.end();) {
        const auto found = state->delta_by_id.find(*it);
        if (found == state->delta_by_id.end() || found->second.thread_id == thread_id) {
            if (found != state->delta_by_id.end()) state->delta_by_id.erase(found);
            it = state->delta_order.erase(it);
        } else {
            ++it;
        }
    }
}

void clear_pg_lineage(const PostgresCheckpointStore* store) {
    auto            state = pool_wait_state(store);
    std::lock_guard lock(state->delta_mutex);
    state->delta_by_id.clear();
    state->delta_order.clear();
    state->fresh_unmanaged_threads.clear();
    state->fresh_unmanaged_order.clear();
}

void note_pg_fresh_unmanaged_thread(const PostgresCheckpointStore* store,
                                    const std::string& thread_id) {
    auto            state = pool_wait_state(store);
    std::lock_guard lock(state->delta_mutex);
    if (!state->fresh_unmanaged_threads.insert(thread_id).second) return;
    state->fresh_unmanaged_order.push_back(thread_id);
    while (state->fresh_unmanaged_order.size() > PoolWaitState::kMaxFreshUnmanagedThreads) {
        state->fresh_unmanaged_threads.erase(state->fresh_unmanaged_order.front());
        state->fresh_unmanaged_order.pop_front();
    }
}

bool consume_pg_fresh_unmanaged_thread(const PostgresCheckpointStore* store,
                                       const std::string& thread_id) {
    auto            state = pool_wait_state(store);
    std::lock_guard lock(state->delta_mutex);
    if (state->fresh_unmanaged_threads.erase(thread_id) == 0) return false;
    for (auto it = state->fresh_unmanaged_order.begin();
         it != state->fresh_unmanaged_order.end(); ++it) {
        if (*it == thread_id) {
            state->fresh_unmanaged_order.erase(it);
            break;
        }
    }
    return true;
}

void evict_pg_fresh_unmanaged_thread(const PostgresCheckpointStore* store,
                                     const std::string& thread_id) {
    auto            state = pool_wait_state(store);
    std::lock_guard lock(state->delta_mutex);
    if (state->fresh_unmanaged_threads.erase(thread_id) == 0) return;
    for (auto it = state->fresh_unmanaged_order.begin();
         it != state->fresh_unmanaged_order.end(); ++it) {
        if (*it == thread_id) {
            state->fresh_unmanaged_order.erase(it);
            break;
        }
    }
}

PgLineageEntry lineage_entry_from_loaded_shell(const LoadedShell& ls) {
    PgLineageEntry entry;
    entry.thread_id = ls.cp.thread_id;
    entry.save_seq  = ls.save_seq;
    const auto variants = shape_variants(ls.checkpoint_shape);
    if (ls.channel_versions.is_object()) {
        for (const auto& [name, ver] : ls.channel_versions.items()) {
            int64_t v = 0;
            if (ver.is_number_integer()) {
                v = ver.get<int64_t>();
            } else if (ver.is_number_unsigned()) {
                const auto u = ver.get<uint64_t>();
                if (u <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
                    v = static_cast<int64_t>(u);
                } else {
                    continue;
                }
            } else {
                continue;
            }
            const auto vit = variants.find(name);
            entry.channels.emplace(
                name, PgLineageChannel{v, vit != variants.end() ? vit->second : std::string{}});
        }
    }
    return entry;
}

void invalidate_conn_prepared(const PostgresCheckpointStore* store, pg_conn* c) {
    if (!store || !c) return;
    auto state = pool_wait_state(store);
    std::lock_guard lock(state->prep_mutex);
    state->prepared_by_conn.erase(c);
}

bool has_pg_write_guard(const PostgresCheckpointStore* store) {
    if (!store) return false;
    auto state = pool_wait_state(store);
    std::lock_guard lock(state->hook_mutex);
    return static_cast<bool>(state->write_guard);
}

std::string ensure_prepared_sync(const PostgresCheckpointStore* store,
                                 pg_conn*                        c,
                                 const char*                     sql,
                                 int                             n_params) {
    auto state = pool_wait_state(store);
    const std::uint64_t cur_epoch = state->schema_epoch.load(std::memory_order_acquire);
    std::uint64_t stmt_epoch = cur_epoch;
    std::uint64_t next_id    = 0;
    bool          need_dealloc = false;
    {
        std::lock_guard lock(state->prep_mutex);
        auto& entry = state->prepared_by_conn[c];
        if (entry.epoch != cur_epoch) {
            need_dealloc = !entry.names.empty();
            entry.names.clear();
            entry.epoch = cur_epoch;
        }
        if (const auto it = entry.names.find(sql); it != entry.names.end()) {
            return it->second;
        }
        stmt_epoch = cur_epoch;
        next_id    = ++entry.next_id;
    }
    if (need_dealloc && PQtransactionStatus(c) == PQTRANS_IDLE) {
        PgResult dealloc{PQexec(c, "DEALLOCATE ALL")};
        if (!dealloc || is_broken_connection(dealloc, c)) {
            check_ok(dealloc, c, "DEALLOCATE ALL");
        }
    }
    std::string stmt_name = "ng_cp_" + std::to_string(stmt_epoch) + "_" + std::to_string(next_id);
    PgResult prep{PQprepare(c, stmt_name.c_str(), sql, n_params, nullptr)};
    check_ok(prep, c, "PQprepare");
    {
        std::lock_guard lock(state->prep_mutex);
        const auto now_epoch = state->schema_epoch.load(std::memory_order_acquire);
        if (now_epoch == stmt_epoch) {
            auto& entry = state->prepared_by_conn[c];
            if (entry.epoch == stmt_epoch) {
                entry.names.emplace(sql, stmt_name);
            }
        }
    }
    return stmt_name;
}

PgResult exec_prepared_cached(const PostgresCheckpointStore* store,
                              pg_conn*                        c,
                              const char*                     sql,
                              const std::vector<std::string>& params,
                              const std::vector<bool>&        nulls) {
    if (!store) {
        return exec_params(c, sql, params, nulls);
    }
    const std::string stmt_name =
        ensure_prepared_sync(store, c, sql, static_cast<int>(params.size()));
    return exec_prepared(c, stmt_name.c_str(), params, nulls);
}

void prewarm_checkpoint_conn(const PostgresCheckpointStore* store, pg_conn* c) {
#ifdef LIBPQ_HAS_PIPELINING
    if (!store || !c) return;
    if (PQlibVersion() < 140000) return;
    if (PQstatus(c) != CONNECTION_OK ||
        PQtransactionStatus(c) != PQTRANS_IDLE ||
        PQpipelineStatus(c) != PQ_PIPELINE_OFF) {
        return;
    }
    auto state = pool_wait_state(store);
    if (!state) return;

    struct HotStmt {
        const char* sql;
        int         n_params;
    };
    const HotStmt hot_stmts[] = {
        {kSqlPutWriteFast, 14},
        {kSqlPutWriteBatchFast, 7},
        {kSqlGetWrites, 2},
        {kSqlClearWritesFast, 6},
        {kSqlSaveAll, 16},
        {kSqlSaveDelta, 18},
        {kSqlSaveAllFenced, 19},
        {kSqlSaveDeltaFenced, 21},
        {sql_load_latest(), 1},
        {sql_load_by_id(), 1},
        {kSqlLoadMetadataById, 1},
        {kSqlFetchBaseBlobs, 2},
        {kSqlFetchVariantBlobs, 2},
        {kSqlFenceShare, 2},
        {kSqlRequiresManagedBudget, 1},
    };

    const std::uint64_t cur_epoch = state->schema_epoch.load(std::memory_order_acquire);
    struct PendingPrep {
        const char* sql;
        int         n_params;
        std::string name;
    };
    std::vector<PendingPrep> to_prepare;
    bool need_dealloc = false;
    {
        std::lock_guard lock(state->prep_mutex);
        auto& entry = state->prepared_by_conn[c];
        if (entry.epoch != cur_epoch) {
            need_dealloc = !entry.names.empty();
            entry.names.clear();
            entry.epoch = cur_epoch;
        }
        to_prepare.reserve(std::size(hot_stmts));
        for (const auto& h : hot_stmts) {
            if (!h.sql) continue;
            if (entry.names.find(h.sql) == entry.names.end()) {
                const auto id = ++entry.next_id;
                to_prepare.push_back(PendingPrep{
                    h.sql,
                    h.n_params,
                    "ng_cp_" + std::to_string(cur_epoch) + "_" + std::to_string(id),
                });
            }
        }
    }
    if (need_dealloc) {
        PGresult* dr = PQexec(c, "DEALLOCATE ALL");
        if (dr) PQclear(dr);
    }
    if (to_prepare.empty()) return;

    const bool was_nonblocking = (PQisnonblocking(c) != 0);
    if (!was_nonblocking && PQsetnonblocking(c, 1) != 0) {
        return;
    }
    auto restore_nb = [&]() {
        if (!was_nonblocking) {
            (void)PQsetnonblocking(c, 0);
        }
    };

    if (PQenterPipelineMode(c) != 1) {
        restore_nb();
        return;
    }

    const int sock = PQsocket(c);
    if (sock < 0) {
        (void)PQexitPipelineMode(c);
        restore_nb();
        return;
    }

    auto wait_sock = [&](bool wait_read, bool wait_write) -> bool {
        if (!wait_read && !wait_write) return true;
#ifdef _WIN32
        WSAPOLLFD pfd{};
        pfd.fd     = static_cast<SOCKET>(sock);
        pfd.events = static_cast<SHORT>((wait_read ? POLLRDNORM : 0) |
                                        (wait_write ? POLLWRNORM : 0));
        for (;;) {
            const int rc = WSAPoll(&pfd, 1, 5000);
            if (rc > 0) return true;
            if (rc == 0) return false;
            if (WSAGetLastError() != WSAEINTR) return false;
        }
#else
        struct pollfd pfd{};
        pfd.fd     = sock;
        pfd.events = static_cast<short>((wait_read ? POLLIN : 0) |
                                        (wait_write ? POLLOUT : 0));
        for (;;) {
            const int rc = ::poll(&pfd, 1, 5000);
            if (rc > 0) return true;
            if (rc == 0) return false;
            if (errno != EINTR) return false;
        }
#endif
    };

    auto run_pipeline_drain = [&](std::size_t expected, auto&& on_result) -> bool {
        if (PQpipelineSync(c) != 1) return false;
        bool need_flush = true;
        bool got_sync   = false;
        std::size_t result_idx = 0;
        while (!got_sync) {
            if (need_flush) {
                const int fr = PQflush(c);
                if (fr < 0) return false;
                if (fr == 0) need_flush = false;
            }
            if (PQconsumeInput(c) != 1) return false;
            int nulls_in_a_row = 0;
            while (!PQisBusy(c)) {
                PGresult* res = PQgetResult(c);
                if (!res) {
                    if (++nulls_in_a_row >= 2) break;
                    continue;
                }
                nulls_in_a_row = 0;
                const ExecStatusType st = PQresultStatus(res);
                if (st == PGRES_PIPELINE_SYNC) {
                    got_sync = true;
                    PQclear(res);
                    break;
                }
                if (result_idx < expected) {
                    on_result(result_idx, st);
                    ++result_idx;
                }
                PQclear(res);
            }
            if (got_sync) break;
            if (!wait_sock(true, need_flush)) return false;
        }
        while (!PQisBusy(c)) {
            PGresult* tail = PQgetResult(c);
            if (!tail) break;
            PQclear(tail);
        }
        return true;
    };

    std::size_t sent_count = 0;
    for (const auto& p : to_prepare) {
        if (PQsendPrepare(c, p.name.c_str(), p.sql, p.n_params, nullptr) != 1) {
            break;
        }
        ++sent_count;
    }

    std::vector<bool> cmd_ok(sent_count, false);
    const bool got_sync = (sent_count > 0) &&
                          run_pipeline_drain(sent_count, [&](std::size_t idx, ExecStatusType st) {
                              if (st == PGRES_COMMAND_OK) cmd_ok[idx] = true;
                          });

    if (got_sync) {
        if (state->schema_epoch.load(std::memory_order_acquire) == cur_epoch) {
            std::lock_guard lock(state->prep_mutex);
            auto&           entry = state->prepared_by_conn[c];
            if (entry.epoch == cur_epoch) {
                for (std::size_t i = 0; i < sent_count; ++i) {
                    if (cmd_ok[i]) {
                        entry.names.emplace(to_prepare[i].sql, to_prepare[i].name);
                    }
                }
            }
        }
        // Issue zero-row generic-plan bind warmup for read-only SELECTs prepared above.
        static constexpr const char* kAbsent = "__ng_cp_prewarm_absent__";
        struct WarmCpSelect {
            const char*                   sql;
            int                           n_params;
            std::array<const char*, 2>    params;
        };
        const WarmCpSelect warm_candidates[] = {
            {sql_load_latest(), 1, {kAbsent, nullptr}},
            {sql_load_by_id(), 1, {kAbsent, nullptr}},
            {kSqlLoadMetadataById, 1, {kAbsent, nullptr}},
            {kSqlGetWrites, 2, {kAbsent, kAbsent}},
            {kSqlFetchBaseBlobs, 2, {kAbsent, "{}"}},
            {kSqlFetchVariantBlobs, 2, {kAbsent, "[]"}},
            {kSqlRequiresManagedBudget, 1, {kAbsent, nullptr}},
        };
        std::size_t warm_sent = 0;
        for (const auto& w : warm_candidates) {
            for (std::size_t i = 0; i < sent_count; ++i) {
                if (cmd_ok[i] && to_prepare[i].sql == w.sql) {
                    if (PQsendQueryPrepared(c, to_prepare[i].name.c_str(), w.n_params, w.params.data(),
                                            nullptr, nullptr, 0) == 1) {
                        ++warm_sent;
                    }
                    break;
                }
            }
        }
        static constexpr std::pair<const char*, int> kWarmWriteSqls[] = {
            {kSqlPutWriteFast, 14},
            {kSqlPutWriteBatchFast, 7},
            {kSqlClearWritesFast, 6},
            {kSqlSaveAll, 16},
            {kSqlSaveDelta, 18},
            {kSqlSaveAllFenced, 19},
            {kSqlSaveDeltaFenced, 21},
            {kSqlFenceShare, 2},
        };
        for (const auto& w : kWarmWriteSqls) {
            for (std::size_t i = 0; i < sent_count; ++i) {
                if (cmd_ok[i] && to_prepare[i].sql == w.first) {
                    std::string explain_sql = "EXPLAIN (COSTS OFF) EXECUTE ";
                    explain_sql += to_prepare[i].name;
                    explain_sql.push_back('(');
                    for (int p = 0; p < w.second; ++p) {
                        if (p > 0) explain_sql.push_back(',');
                        explain_sql += "NULL";
                    }
                    explain_sql.push_back(')');
                    if (PQsendQueryParams(c, explain_sql.c_str(), 0, nullptr, nullptr, nullptr, nullptr, 0) == 1) {
                        ++warm_sent;
                    }
                    break;
                }
            }
        }
        const bool warm_ok = (warm_sent == 0) || run_pipeline_drain(warm_sent, [](std::size_t, ExecStatusType) {});
        (void)PQexitPipelineMode(c);
        if (!warm_ok && PQpipelineStatus(c) != PQ_PIPELINE_OFF) {
            PQreset(c);
        }
    } else {
        (void)PQexitPipelineMode(c);
        if (PQpipelineStatus(c) != PQ_PIPELINE_OFF) {
            PQreset(c);
        }
    }
    restore_nb();
#else
    (void)store;
    (void)c;
#endif
}

std::uint64_t save_checkpoint_row_delta(
    const PostgresCheckpointStore* store,
    pg_conn* c,
    const Checkpoint& cp,
    PreparedPgSave& prepared) {
    if (!prepared.is_delta) {
        return save_checkpoint_row(store, c, cp, prepared.params, &prepared.channels);
    }
    auto res = exec_prepared_cached(store, c, kSqlSaveDelta, prepared.params);
    if (PQntuples(res) == 0) throw_lost_checkpoint(cp);
    const std::string status = col_text(res, 0, col_idx(res, "status"));
    if (status == "stale") {
        evict_pg_lineage_id(store, prepared.params.at(16));
        auto full         = build_pg_save_params_impl(cp, nullptr, nullptr);
        prepared.is_delta = false;
        prepared.params   = std::move(full.params);
        prepared.channels = std::move(full.channels);
        return save_checkpoint_row(store, c, cp, prepared.params, &prepared.channels);
    }
    if (status == "ok") {
        return extract_pg_save_seq(res, 0);
    }
    auto stored = exec_prepared_cached(
        store, c, kSqlSaveWithVariants,
        save_with_variants_params(
            cp, prepared.params, res, &prepared.inherited_variants, &prepared.channels));
    if (PQntuples(stored) != 1) throw_lost_checkpoint(cp);
    return extract_pg_save_seq(stored, 0);
}

void invoke_pg_before_write(const PostgresCheckpointStore* store,
                            const std::string& thread_id,
                            const CheckpointWriteFence& fence) {
    fence.validate();
    auto state = pool_wait_state(store);
    PostgresCheckpointStore::BeforeWriteHook hook;
    {
        std::lock_guard lock(state->hook_mutex);
        hook = state->before_write_hook;
    }
    if (hook) hook(thread_id, fence);
}

void invoke_pg_write_guard(const PostgresCheckpointStore* store,
                           pg_conn* conn,
                           const std::string& thread_id) {
    auto state = pool_wait_state(store);
    PostgresCheckpointStore::WriteGuard guard;
    {
        std::lock_guard lock(state->hook_mutex);
        guard = state->write_guard;
    }
    if (guard) guard(conn, thread_id);
}

void invoke_pg_raise_guard(const PostgresCheckpointStore* store,
                           const std::string& owner_scope,
                           const std::string& run_id,
                           std::uint64_t min_fence) {
    auto state = pool_wait_state(store);
    PostgresCheckpointStore::RaiseGuard guard;
    {
        std::lock_guard lock(state->hook_mutex);
        guard = state->raise_guard;
    }
    if (guard) guard(owner_scope, run_id, min_fence);
}

}  // namespace

// ── Construction / lifetime ───────────────────────────────────────────

namespace detail {
void ensure_pg_delta_ops_registered() noexcept;

struct PgDeltaImpl {
    static std::pair<std::optional<Checkpoint>, std::uint64_t> load_latest(
        CheckpointStore& base, const std::string& thread_id);
    static std::pair<std::optional<Checkpoint>, std::uint64_t> load_by_id(
        CheckpointStore& base, const std::string& id);
    static asio::awaitable<std::pair<std::optional<Checkpoint>, std::uint64_t>> load_latest_async(
        std::shared_ptr<CheckpointStore> base, std::string thread_id);
    static asio::awaitable<std::pair<std::optional<Checkpoint>, std::uint64_t>> load_by_id_async(
        std::shared_ptr<CheckpointStore> base, std::string id);
    static asio::awaitable<std::optional<CheckpointIdentityMetadata>> load_metadata_by_id_async(
        std::shared_ptr<CheckpointStore> base, std::string id);
    static std::optional<CheckpointIdentityMetadata> peek_saved_metadata(
        CheckpointStore& base, const std::string& id, const std::string& expected_thread_id);
    static void note_fresh_unmanaged_thread(
        CheckpointStore& base, const std::string& thread_id);

    static std::uint64_t save_sync(
        PostgresCheckpointStore& store,
        const Checkpoint& cp,
        const CheckpointWriteFence& write_fence,
        const CheckpointSaveDelta* delta,
        bool publish);
    static asio::awaitable<std::uint64_t> save_async_on(
        PostgresCheckpointStore& store,
        Checkpoint cp,
        CheckpointWriteFence write_fence,
        std::shared_ptr<const CheckpointSaveDelta> delta,
        bool publish);

    static std::uint64_t publish_managed_sync(
        PostgresCheckpointStore& store,
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const Checkpoint& checkpoint,
        const CheckpointWriteFence& write_fence,
        const CheckpointSaveDelta* delta,
        bool publish);
    static asio::awaitable<std::uint64_t> publish_managed_async_on(
        PostgresCheckpointStore& store,
        std::shared_ptr<OwnedManagedBudgetLease> lease,
        Checkpoint checkpoint,
        CheckpointWriteFence write_fence,
        std::shared_ptr<const CheckpointSaveDelta> delta,
        bool publish);

    static std::uint64_t save_op(
        CheckpointStore& store,
        const Checkpoint& cp,
        const CheckpointWriteFence& fence,
        const CheckpointSaveDelta* delta);
    static asio::awaitable<std::uint64_t> save_op_async(
        std::shared_ptr<CheckpointStore> store,
        Checkpoint cp,
        CheckpointWriteFence fence,
        std::shared_ptr<const CheckpointSaveDelta> delta);
    static std::uint64_t publish_managed_op(
        CheckpointStore& store,
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const Checkpoint& cp,
        const CheckpointWriteFence& fence,
        const CheckpointSaveDelta* delta);
    static asio::awaitable<std::uint64_t> publish_managed_op_async(
        std::shared_ptr<CheckpointStore> store,
        std::shared_ptr<OwnedManagedBudgetLease> lease,
        Checkpoint cp,
        CheckpointWriteFence fence,
        std::shared_ptr<const CheckpointSaveDelta> delta);
};
}  // namespace detail

PostgresCheckpointStore::PostgresCheckpointStore(const std::string& conn_str, size_t pool_size)
    : PostgresCheckpointStore(conn_str, pool_size, {}, {}) {}

PostgresCheckpointStore::PostgresCheckpointStore(const std::string& conn_str,
                                                 size_t pool_size,
                                                 WriteGuard write_guard,
                                                 RaiseGuard raise_guard)
    : conn_str_(conn_str), opened_in_{::neograph::detail::register_process_generation()} {
    if (pool_size == 0) {
        throw std::invalid_argument("PostgresCheckpointStore: pool_size must be >= 1");
    }
    pool_.reserve(pool_size);
    for (size_t i = 0; i < pool_size; ++i) {
        pool_.emplace_back(open_conn(conn_str));
        free_.push(i);
    }
    ensure_schema();
    register_pool_wait_state(this);
    auto state         = pool_wait_state(this);
    state->lifo_free.reserve(pool_size);
    for (size_t i = pool_size; i > 0; --i) {
        state->lifo_free.push_back(i - 1);
    }
    state->write_guard = std::move(write_guard);
    state->raise_guard = std::move(raise_guard);
    detail::ensure_pg_delta_ops_registered();
    for (size_t i = 0; i < pool_.size(); ++i) {
        if (pool_[i] && pool_[i]->raw) {
            prewarm_checkpoint_conn(this, pool_[i]->raw);
        }
    }
}

void PostgresCheckpointStore::set_write_guard(WriteGuard write_guard) {
    check_opened_in_this_process();
    auto state = pool_wait_state(this);
    std::lock_guard lock(state->hook_mutex);
    state->write_guard = std::move(write_guard);
}

void PostgresCheckpointStore::set_raise_guard(RaiseGuard raise_guard) {
    check_opened_in_this_process();
    auto state = pool_wait_state(this);
    std::lock_guard lock(state->hook_mutex);
    state->raise_guard = std::move(raise_guard);
}

void PostgresCheckpointStore::set_before_write_hook(BeforeWriteHook before_write_hook) {
    check_opened_in_this_process();
    auto state = pool_wait_state(this);
    std::lock_guard lock(state->hook_mutex);
    state->before_write_hook = std::move(before_write_hook);
}

PostgresCheckpointStore::PostgresCheckpointStore(PoolOnlyTag, size_t pool_size)
    : pool_(pool_size), opened_in_{::neograph::detail::register_process_generation()} {
    if (pool_size == 0) {
        throw std::invalid_argument("PostgresCheckpointStore: pool_size must be >= 1");
    }
    for (size_t i = 0; i < pool_size; ++i)
        free_.push(i);
    register_pool_wait_state(this);
    auto state = pool_wait_state(this);
    state->lifo_free.reserve(pool_size);
    for (size_t i = pool_size; i > 0; --i)
        state->lifo_free.push_back(i - 1);
    detail::ensure_pg_delta_ops_registered();
}

PostgresCheckpointStore::~PostgresCheckpointStore() {
    if (opened_in_another_process()) {
        // The copy that a child made by fork inherited: its connections are the parent's sessions, on sockets that
        // both processes share. Each is let go of without PQfinish, which would send the server the end of the session
        // and close it under the parent; the pool's wait state stays registered, because a thread of the parent may
        // have held the registry's lock at the fork. Nothing is sent and no lock is taken: the connections stay as the
        // child inherited them until it execs or exits.
        for (auto& connection : pool_) static_cast<void>(connection.release());
        return;
    }
    unregister_pool_wait_state(this, pool_mutex_);
}

namespace {
// The name the refusal of a child's copy gives the store.
constexpr std::string_view kStoreName = "PostgresCheckpointStore";

// What an asynchronous operation of a child's copy that the base class would run answers: the refusal, thrown where
// it is awaited, on the caller's thread, so that nothing is handed to the checkpoint pool, whose threads may not be in
// this process.
template <class T>
asio::awaitable<T> refused_in_another_process() {
    co_await asio::this_coro::executor;
    throw StoreOpenedInAnotherProcess(kStoreName);
}
}  // namespace

bool PostgresCheckpointStore::opened_in_another_process() const noexcept {
    return opened_in_.generation != ::neograph::detail::process_generation();
}

void PostgresCheckpointStore::check_opened_in_this_process() const {
    if (opened_in_another_process()) [[unlikely]]
        throw StoreOpenedInAnotherProcess(kStoreName);
}

void PostgresCheckpointStore::ensure_schema() {
    // Direct call on slot 0 — only invoked at construction (and from
    // drop_schema below), so no contention to worry about.
    initialize_schema(pool_[0]->raw);
}

void PostgresCheckpointStore::drop_schema() {
    check_opened_in_this_process();
    // Drain the pool — DROP TABLE acquires AccessExclusiveLock, so any
    // other in-flight connection holding even a SELECT could deadlock.
    // We can safely take pool_mutex_ here because drop_schema is
    // test-only and never called concurrently with regular ops.
    {
        std::unique_lock lock(pool_mutex_);
        if (!pool_[0]) rebuild_slot(0);
        exec_sql(pool_[0]->raw, kDropDDL);
        initialize_schema(pool_[0]->raw);
        auto state = pool_wait_state(this);
        state->schema_epoch.fetch_add(1, std::memory_order_acq_rel);
        {
            std::lock_guard prep_lock(state->prep_mutex);
            state->prepared_by_conn.erase(pool_[0]->raw);
        }
        PGresult* dealloc = PQexec(pool_[0]->raw, "DEALLOCATE ALL");
        if (dealloc) PQclear(dealloc);
    }
    clear_pg_lineage(this);
}

// Blocks the calling thread until a connection is free. A connection that is in use by an asynchronous operation is
// returned by a handler of that operation's executor, so a thread that runs such an executor must not call this: it
// awaits acquire_slot_async instead, which suspends the coroutine and leaves the thread to run that handler.
size_t PostgresCheckpointStore::acquire_slot() {
    auto             state = pool_wait_state(this);
    std::unique_lock lock(pool_mutex_);
    if (state->waiters.empty() && !state->lifo_free.empty()) {
        size_t idx = state->lifo_free.back();
        state->lifo_free.pop_back();
        free_.pop();
        return idx;
    }

    auto waiter = std::make_shared<PoolSlotWaiter>();
    state->waiters.push_back(waiter);
    waiter->sync_wake.wait(lock, [&] { return waiter->slot.has_value(); });
    return *waiter->slot;
}

asio::awaitable<size_t> PostgresCheckpointStore::acquire_slot_async() {
    auto ex    = co_await asio::this_coro::executor;
    auto state = pool_wait_state(this);

    auto                  waiter = std::make_shared<PoolSlotWaiter>(PoolSlotWaiter::Kind::Async);
    std::function<void()> before_park;
    {
        std::lock_guard lock(pool_mutex_);
        if (state->waiters.empty() && !state->lifo_free.empty()) {
            size_t idx = state->lifo_free.back();
            state->lifo_free.pop_back();
            free_.pop();
            co_return idx;
        }
        before_park = state->before_park;
        state->waiters.push_back(waiter);
    }

    struct Registration {
        std::shared_ptr<PoolWaitState>  state;
        std::shared_ptr<PoolSlotWaiter> waiter;
        bool                            done = false;
        ~Registration() noexcept {
            if (done || state->opened.inherited()) return;
            try {
                PoolWakeAction                       wake;
                std::function<void(std::error_code)> stale_cb;
                {
                    std::lock_guard          lifecycle_lock(state->lifecycle_mutex);
                    PostgresCheckpointStore* live_store = state->store;
                    if (!live_store) return;
                    std::lock_guard lock(live_store->pool_mutex_);
                    stale_cb = std::exchange(waiter->wake_cb, nullptr);
                    if (waiter->slot && !waiter->claimed) {
                        const size_t orphan = *waiter->slot;
                        waiter->slot.reset();
                        wake = release_slot_locked(*state, live_store->free_, orphan);
                    } else {
                        auto it = std::find(state->waiters.begin(), state->waiters.end(), waiter);
                        if (it != state->waiters.end()) state->waiters.erase(it);
                    }
                }
                dispatch_pool_wake(std::move(wake));
            } catch (...) {
            }
        }
    } registration{state, waiter};

    if (before_park) before_park();
    check_opened_in_this_process();

    std::exception_ptr wait_error;
    const auto         pre_cancel = co_await asio::this_coro::cancellation_state;
    if (pre_cancel.cancelled() != asio::cancellation_type::none) {
        wait_error = std::make_exception_ptr(asio::system_error(asio::error::operation_aborted));
    } else {
        auto init = [state, waiter, ex](auto handler) mutable {
            auto h_ex     = asio::get_associated_executor(handler, ex);
            auto c_slot   = asio::get_associated_cancellation_slot(handler);
            auto shared_h = std::make_shared<std::decay_t<decltype(handler)>>(std::move(handler));
            std::function<void(std::error_code)> make_wake =
                [h_ex = std::move(h_ex), shared_h = std::move(shared_h)](std::error_code ec) mutable {
                    auto work = asio::make_work_guard(h_ex);
                    asio::post(h_ex, [shared_h = std::move(shared_h), ec]() mutable {
                        std::move(*shared_h)(ec);
                    });
                };

            std::function<void(std::error_code)> immediate_cb;
            std::error_code                      immediate_ec;
            {
                std::lock_guard          lifecycle_lock(state->lifecycle_mutex);
                PostgresCheckpointStore* live_store = state->store;
                if (!live_store) {
                    immediate_cb = std::move(make_wake);
                    immediate_ec = asio::error::operation_aborted;
                } else {
                    std::lock_guard lock(live_store->pool_mutex_);
                    if (waiter->slot.has_value()) {
                        immediate_cb = std::move(make_wake);
                        immediate_ec = std::error_code{};
                    } else {
                        if (c_slot.is_connected()) {
                            std::weak_ptr<PoolSlotWaiter> weak_waiter = waiter;
                            c_slot.assign([state, weak_waiter](asio::cancellation_type type) mutable {
                                if (type == asio::cancellation_type::none || state->opened.inherited()) return;
                                std::function<void(std::error_code)> cancel_cb;
                                {
                                    std::lock_guard          lifecycle_lock(state->lifecycle_mutex);
                                    PostgresCheckpointStore* live_store = state->store;
                                    if (!live_store) return;
                                    std::lock_guard lock(live_store->pool_mutex_);
                                    auto            w = weak_waiter.lock();
                                    if (!w || w->slot.has_value() || !w->wake_cb) return;
                                    auto it = std::find(state->waiters.begin(), state->waiters.end(), w);
                                    if (it != state->waiters.end()) state->waiters.erase(it);
                                    cancel_cb = std::exchange(w->wake_cb, nullptr);
                                }
                                if (cancel_cb) cancel_cb(asio::error::operation_aborted);
                            });
                        }
                        waiter->wake_cb = std::move(make_wake);
                    }
                }
            }
            if (immediate_cb) immediate_cb(immediate_ec);
        };
        try {
            co_await asio::async_initiate<decltype(asio::use_awaitable), void(std::error_code)>(
                std::move(init), asio::use_awaitable);
        } catch (...) {
            wait_error = std::current_exception();
        }
    }

    const auto            cancellation = co_await asio::this_coro::cancellation_state;
    const bool            cancelled    = cancellation.cancelled() != asio::cancellation_type::none;
    std::optional<size_t> granted;
    bool                  store_alive = false;
    {
        std::function<void(std::error_code)> stale_cb;
        {
            std::lock_guard lifecycle_lock(state->lifecycle_mutex);
            if (PostgresCheckpointStore* live_store = state->store) {
                store_alive = true;
                std::lock_guard lock(live_store->pool_mutex_);
                stale_cb = std::exchange(waiter->wake_cb, nullptr);
                granted  = waiter->slot;
                if (granted) {
                    waiter->claimed = true;
                } else {
                    auto it = std::find(state->waiters.begin(), state->waiters.end(), waiter);
                    if (it != state->waiters.end()) state->waiters.erase(it);
                }
            }
        }
    }
    registration.done = true;

    if (store_alive && granted) {
        if (cancelled) {
            release_slot(*granted);
            throw asio::system_error(asio::error::operation_aborted);
        }
        co_return *granted;
    }
    if (wait_error) std::rethrow_exception(wait_error);
    if (!store_alive) throw asio::system_error(asio::error::operation_aborted);
    throw std::logic_error("PostgresCheckpointStore: pool waiter resumed without slot or error");
}

void PostgresCheckpointStore::release_slot(size_t idx) {
    auto           state = pool_wait_state(this);
    PoolWakeAction wake;
    {
        std::lock_guard lock(pool_mutex_);
        wake = release_slot_locked(*state, free_, idx);
    }
    dispatch_pool_wake(std::move(wake));
}

std::uint64_t PostgresCheckpointStore::statements_sent_for_test() noexcept {
    return g_statements_sent.load(std::memory_order_relaxed);
}

size_t PostgresCheckpointStore::waiter_count_for_test() {
    auto            state = pool_wait_state(this);
    std::lock_guard lock(pool_mutex_);
    return state->waiters.size();
}

void PostgresCheckpointStore::set_pool_before_park_for_test(std::function<void()> hook) {
    auto            state = pool_wait_state(this);
    std::lock_guard lock(pool_mutex_);
    state->before_park = std::move(hook);
}

void PostgresCheckpointStore::rebuild_slot(size_t idx) {
    invalidate_conn_prepared(this, pool_[idx] ? pool_[idx]->raw : nullptr);
    pool_[idx].reset();
    auto fresh = open_conn(conn_str_);
    initialize_schema(fresh->raw);
    pool_[idx] = std::move(fresh);
    reconnect_count_.fetch_add(1, std::memory_order_relaxed);
}

asio::awaitable<void> PostgresCheckpointStore::rebuild_slot_async(size_t idx) {
    invalidate_conn_prepared(this, pool_[idx] ? pool_[idx]->raw : nullptr);
    pool_[idx].reset();
    auto fresh = co_await open_conn_async(conn_str_);
    co_await initialize_schema_async(fresh->raw);
    pool_[idx] = std::move(fresh);
    reconnect_count_.fetch_add(1, std::memory_order_relaxed);
}

// Borrow a slot, run fn(PGconn*) on it, release the slot. On a broken-
// connection error, replace the slot's connection with a fresh one
// (using the original URL), re-materialise the schema + prepared
// statements, and retry the operation a single time on the same slot.
// See postgres_checkpoint.h's failure-model docs for the rationale.
template <typename Fn>
auto PostgresCheckpointStore::with_conn(Fn&& fn) {
    size_t idx = acquire_slot();
    struct Releaser {
        PostgresCheckpointStore* self;
        size_t                   idx;
        ~Releaser() { self->release_slot(idx); }
    } guard{this, idx};

    if (!pool_[idx]) rebuild_slot(idx);

    try {
        return fn(pool_[idx]->raw);
    } catch (const JournalConnectionFailure&) {
        // Quarantine without replay; the next independent operation rebuilds.
        invalidate_conn_prepared(this, pool_[idx] ? pool_[idx]->raw : nullptr);
        pool_[idx].reset();
        throw;
    } catch (const BrokenConnection&) {
        // Reconnection: open the replacement into a local first, then
        // hand it to the pool only after both open_conn AND the schema
        // DDL succeeded. If either throws, the slot keeps its old
        // (broken) connection and the exception propagates — better
        // than handing the next acquirer an empty std::unique_ptr
        // that would crash on `pool_[idx]->raw` dereference. The
        // Releaser still runs and the slot is returned to free_; the
        // next acquirer hits the same broken conn and triggers
        // another reconnect attempt, naturally retrying the recovery.
        auto fresh = open_conn(conn_str_);  // throws → original slot intact
        initialize_schema(fresh->raw);    // throws → original slot intact
        invalidate_conn_prepared(this, pool_[idx] ? pool_[idx]->raw : nullptr);
        pool_[idx] = std::move(fresh);
        reconnect_count_.fetch_add(1, std::memory_order_relaxed);
        return fn(pool_[idx]->raw);
    }
}

// ── save() / raise_fence() / load_fence() ─────────────────────────────

std::uint64_t PostgresCheckpointStore::raise_fence(
    const std::string& owner_scope,
    const std::string& run_id,
    std::uint64_t min_fence) {
    check_opened_in_this_process();
    if (run_id.empty() || min_fence == 0) {
        throw std::invalid_argument(
            "PostgresCheckpointStore::raise_fence requires non-empty run_id and min_fence > 0");
    }
    return with_conn([&](pg_conn* c) -> std::uint64_t {
        (void)exec_sql(c, "BEGIN");
        try {
            const std::uint64_t stored = raise_fence_on_conn(c, owner_scope, run_id, min_fence);
            invoke_pg_raise_guard(this, owner_scope, run_id, min_fence);
            (void)exec_sql(c, "COMMIT");
            return stored;
        } catch (...) {
            PGresult* r = PQexec(c, "ROLLBACK");
            if (r) PQclear(r);
            throw;
        }
    });
}

std::uint64_t PostgresCheckpointStore::load_fence(
    const std::string& owner_scope, const std::string& run_id) {
    check_opened_in_this_process();
    if (run_id.empty()) return 0;
    return with_conn([&](pg_conn* c) -> std::uint64_t {
        auto res = exec_params(c, kSqlFenceSelect, {owner_scope, run_id});
        if (PQntuples(res) == 0) return 0;
        return std::stoull(col_text(res, 0, 0));
    });
}

void PostgresCheckpointStore::save(const Checkpoint& cp) {
    save(cp, CheckpointWriteFence{});
}

void PostgresCheckpointStore::save(const Checkpoint& cp,
                                   const CheckpointWriteFence& write_fence) {
    (void)detail::PgDeltaImpl::save_sync(*this, cp, write_fence, nullptr, /*publish=*/false);
}

// ── load_latest / load_by_id / list / delete_thread ───────────────────

std::optional<Checkpoint> PostgresCheckpointStore::load_latest(const std::string& thread_id) {
    check_opened_in_this_process();
    return with_conn([&](pg_conn* c) -> std::optional<Checkpoint> {
        auto res = exec_prepared_cached(this, c, sql_load_latest(), {thread_id});
        if (PQntuples(res) == 0) return std::nullopt;
        return finish_load(c, row_to_loaded(res, 0), this);
    });
}

std::optional<Checkpoint> PostgresCheckpointStore::load_by_id(const std::string& id) {
    check_opened_in_this_process();
    return with_conn([&](pg_conn* c) -> std::optional<Checkpoint> {
        auto res = exec_prepared_cached(this, c, sql_load_by_id(), {id});
        if (PQntuples(res) == 0) return std::nullopt;
        return finish_load(c, row_to_loaded(res, 0), this);
    });
}

std::vector<Checkpoint> PostgresCheckpointStore::list(const std::string& thread_id, int limit) {
    check_opened_in_this_process();
    return with_conn([&](pg_conn* c) {
        std::vector<std::string> params{thread_id, std::to_string(limit)};
        auto                     res = exec_prepared_cached(this, c, sql_list_checkpoints(), params);
        std::vector<Checkpoint>  out;
        int                      n = PQntuples(res);
        out.reserve(n);
        for (int i = 0; i < n; ++i) {
            out.push_back(finish_load(c, row_to_loaded(res, i), this));
        }
        return out;
    });
}

void PostgresCheckpointStore::delete_thread(const std::string& thread_id) {
    delete_thread(thread_id, CheckpointWriteFence{});
}

void PostgresCheckpointStore::delete_thread(const std::string& thread_id,
                                            const CheckpointWriteFence& write_fence) {
    check_opened_in_this_process();
    invoke_pg_before_write(this, thread_id, write_fence);
    with_conn([&](pg_conn* c) {
        journal_transaction(c, thread_id, [&] {
            check_fence_on_conn(c, write_fence);
            invoke_pg_write_guard(this, c, thread_id);
            (void)exec_params(c, "DELETE FROM neograph_checkpoint_writes WHERE thread_id = $1",
                              {thread_id});
            (void)exec_params(c, "DELETE FROM neograph_checkpoint_blobs WHERE thread_id = $1",
                              {thread_id});
            (void)exec_params(c, "DELETE FROM neograph_checkpoint_blob_variants WHERE thread_id = $1",
                              {thread_id});
            (void)exec_params(c, "DELETE FROM neograph_checkpoints WHERE thread_id = $1", {thread_id});
            return true;
        });
    });
    evict_pg_lineage_thread(this, thread_id);
}

bool PostgresCheckpointStore::requires_managed_budget(const std::string& thread_id) {
    check_opened_in_this_process();
    evict_pg_fresh_unmanaged_thread(this, thread_id);
    return with_conn([&](pg_conn* c) {
        auto res = exec_prepared_cached(this, c, kSqlRequiresManagedBudget, {thread_id});
        return PQntuples(res) != 0;
    });
}

std::shared_ptr<OwnedManagedBudgetLease> PostgresCheckpointStore::acquire_managed_budget_lease(
    const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
    const std::string& expected_checkpoint_commitment) {
    return acquire_managed_budget_lease(scope, expected_checkpoint_id,
                                        expected_checkpoint_commitment, CheckpointWriteFence{});
}

std::shared_ptr<OwnedManagedBudgetLease> PostgresCheckpointStore::acquire_managed_budget_lease(
    const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
    const std::string& expected_checkpoint_commitment,
    const CheckpointWriteFence& write_fence) {
    check_opened_in_this_process();
    const auto key = Journal::storage_key(scope);
    evict_pg_fresh_unmanaged_thread(this, key);
    if (scope.thread_id != key) {
        evict_pg_fresh_unmanaged_thread(this, scope.thread_id);
    }
    invoke_pg_before_write(this, key, write_fence);
    auto committed = with_conn([&](pg_conn* c) {
        return journal_transaction(c, key, [&] {
            check_fence_on_conn(c, write_fence);
            invoke_pg_write_guard(this, c, key);
            auto head = journal_row(exec_params(c, kSqlJournalHead, {key}));
            auto obligation = exec_prepared_cached(this, c, kSqlRequiresManagedBudget, {key});
            journal_check_source(c, key, expected_checkpoint_id, expected_checkpoint_commitment);
            auto lease = Journal::acquire(head, PQntuples(obligation) != 0, scope,
                                          expected_checkpoint_id, expected_checkpoint_commitment);
            journal_write_head(c, key, head);
            return std::make_pair(std::move(lease), std::move(head));
        });
    });
    Journal::refresh(committed.first, committed.second);
    return std::move(committed.first);
}

ManagedBudgetEffectReceipt PostgresCheckpointStore::begin_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
    std::uint64_t exact_claim_amount, const std::string& prepared_request_digest) {
    return begin_managed_budget_effect(lease, effect_id, exact_claim_amount,
                                       prepared_request_digest, CheckpointWriteFence{});
}

ManagedBudgetEffectReceipt PostgresCheckpointStore::begin_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
    std::uint64_t exact_claim_amount, const std::string& prepared_request_digest,
    const CheckpointWriteFence& write_fence) {
    check_opened_in_this_process();
    const auto key = journal_key(lease);
    invoke_pg_before_write(this, key, write_fence);
    auto committed = with_conn([&](pg_conn* c) {
        return journal_transaction(c, key, [&] {
            check_fence_on_conn(c, write_fence);
            invoke_pg_write_guard(this, c, key);
            auto head = journal_row(exec_params(c, kSqlJournalHead, {key}));
            auto effect = journal_row(exec_params(c, kSqlJournalEffect,
                {key, lease->bank_generation(), effect_id}));
            auto receipt = Journal::begin(head, effect, lease, effect_id,
                                          exact_claim_amount, prepared_request_digest);
            (void)exec_params(c, kSqlJournalWriteEffect,
                {key, lease->bank_generation(), effect_id, effect.dump()});
            journal_write_head(c, key, head);
            return std::make_pair(std::move(receipt), std::move(head));
        });
    });
    Journal::refresh(lease, committed.second);
    return std::move(committed.first);
}

void PostgresCheckpointStore::settle_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const ManagedBudgetEffectReceipt& effect,
    sp::runtime::Result genuine_outcome, const UsageAccumulator::AuthoritySnapshot& authority) {
    settle_managed_budget_effect(lease, effect, std::move(genuine_outcome), authority,
                                 CheckpointWriteFence{});
}

void PostgresCheckpointStore::settle_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const ManagedBudgetEffectReceipt& effect,
    sp::runtime::Result genuine_outcome, const UsageAccumulator::AuthoritySnapshot& authority,
    const CheckpointWriteFence& write_fence) {
    check_opened_in_this_process();
    const auto key = journal_key(lease);
    invoke_pg_before_write(this, key, write_fence);
    auto head = with_conn([&](pg_conn* c) {
        return journal_transaction(c, key, [&] {
            check_fence_on_conn(c, write_fence);
            invoke_pg_write_guard(this, c, key);
            auto candidate = journal_row(exec_params(c, kSqlJournalHead, {key}));
            auto stored = journal_row(exec_params(c, kSqlJournalEffect,
                {key, lease->bank_generation(), effect.effect_id()}));
            Journal::settle(candidate, stored, lease, effect, std::move(genuine_outcome), authority);
            (void)exec_params(c, kSqlJournalWriteEffect,
                {key, lease->bank_generation(), effect.effect_id(), stored.dump()});
            journal_write_head(c, key, candidate);
            return candidate;
        });
    });
    Journal::refresh(lease, head);
}

void PostgresCheckpointStore::publish_managed_budget_checkpoint(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint) {
    publish_managed_budget_checkpoint(lease, checkpoint, CheckpointWriteFence{});
}

void PostgresCheckpointStore::publish_managed_budget_checkpoint(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint,
    const CheckpointWriteFence& write_fence) {
    (void)detail::PgDeltaImpl::publish_managed_sync(
        *this, lease, checkpoint, write_fence, nullptr, /*publish=*/false);
}

void PostgresCheckpointStore::release_managed_budget_lease(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease) {
    release_managed_budget_lease(lease, CheckpointWriteFence{});
}

void PostgresCheckpointStore::release_managed_budget_lease(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const CheckpointWriteFence& write_fence) {
    check_opened_in_this_process();
    const auto key = journal_key(lease);
    invoke_pg_before_write(this, key, write_fence);
    auto head = with_conn([&](pg_conn* c) {
        return journal_transaction(c, key, [&] {
            check_fence_on_conn(c, write_fence);
            invoke_pg_write_guard(this, c, key);
            auto candidate = journal_row(exec_params(c, kSqlJournalHead, {key}));
            Journal::release(candidate, lease);
            journal_write_head(c, key, candidate);
            return candidate;
        });
    });
    Journal::refresh(lease, head);
}

// ── Pending writes ────────────────────────────────────────────────────

void PostgresCheckpointStore::put_writes(const std::string&  thread_id,
                                         const std::string&  parent_checkpoint_id,
                                         const PendingWrite& write) {
    put_writes(thread_id, parent_checkpoint_id, write, CheckpointWriteFence{});
}

void PostgresCheckpointStore::put_writes(const std::string&  thread_id,
                                         const std::string&  parent_checkpoint_id,
                                         const PendingWrite& write,
                                         const CheckpointWriteFence& write_fence) {
    check_opened_in_this_process();
    if (write.native_result) throw std::invalid_argument("Native pending writes require explicit archive serialization");
    invoke_pg_before_write(this, thread_id, write_fence);
    const std::string writes_str  = to_jsonb_text(write.writes);
    const std::string command_str = to_jsonb_text(write.command);
    const std::string sends_str   = to_jsonb_text(write.sends);
    const std::string step_str    = std::to_string(write.step);
    const std::string ts_str      = std::to_string(write.timestamp);
    with_conn([&](pg_conn* c) {
        if (!has_pg_write_guard(this)) {
            const std::vector<std::string> fast_params{
                thread_id,
                parent_checkpoint_id,
                write.task_id,
                write.task_path,
                write.node_name,
                writes_str,
                command_str,
                sends_str,
                step_str,
                ts_str,
                write_fence.active() ? "true" : "false",
                write_fence.owner_scope,
                write_fence.run_id,
                std::to_string(write_fence.fence),
            };
            auto res = exec_prepared_cached(this, c, kSqlPutWriteFast, fast_params);
            if (!PQgetisnull(res, 0, 0)) {
                return;
            }
            if (write_fence.active() && !PQgetisnull(res, 0, 1)) {
                const std::uint64_t stored = std::stoull(col_text(res, 0, 1));
                if (stored > write_fence.fence) {
                    throw CheckpointWriteFenceError(CheckpointWriteFenceRefusal{
                        write_fence.owner_scope, write_fence.run_id, write_fence.fence, stored});
                }
            }
        }
        // seq allocation + INSERT must be in one transaction so
        // concurrent puts on the same parent don't collide on seq.
        (void)exec_sql(c, "BEGIN");
        try {
            check_fence_on_conn(this, c, write_fence);
            invoke_pg_write_guard(this, c, thread_id);
            auto seq_res = exec_prepared_cached(this, c, kSqlPutWriteSeq,
                                                {thread_id, parent_checkpoint_id});
            int  next_seq = col_int(seq_res, 0, 0);

            (void)exec_prepared_cached(
                this, c, kSqlPutWriteInsert,
                {thread_id, parent_checkpoint_id, std::to_string(next_seq), write.task_id,
                 write.task_path, write.node_name, writes_str, command_str, sends_str, step_str,
                 ts_str});
            (void)exec_sql(c, "COMMIT");
        } catch (...) {
            // Best-effort rollback; ignore errors here since the
            // outer exception is the real one.
            PGresult* r = PQexec(c, "ROLLBACK");
            if (r) PQclear(r);
            throw;
        }
    });
}

std::vector<PendingWrite> PostgresCheckpointStore::get_writes(
    const std::string& thread_id, const std::string& parent_checkpoint_id) {
    check_opened_in_this_process();
    return with_conn([&](pg_conn* c) {
        auto res = exec_prepared_cached(this, c, kSqlGetWrites,
                                        {thread_id, parent_checkpoint_id});
        std::vector<PendingWrite> out;
        int                       n = PQntuples(res);
        out.reserve(n);
        int task_id_col   = col_idx(res, "task_id");
        int task_path_col = col_idx(res, "task_path");
        int node_name_col = col_idx(res, "node_name");
        int writes_col    = col_idx(res, "writes_json");
        int command_col   = col_idx(res, "command_json");
        int sends_col     = col_idx(res, "sends_json");
        int step_col      = col_idx(res, "step");
        int ts_col        = col_idx(res, "timestamp_ms");
        for (int i = 0; i < n; ++i) {
            PendingWrite pw;
            pw.task_id   = col_text(res, i, task_id_col);
            pw.task_path = col_text(res, i, task_path_col);
            pw.node_name = col_text(res, i, node_name_col);
            pw.writes    = parse_jsonb_text(col_text(res, i, writes_col));
            pw.command   = parse_jsonb_text(col_text(res, i, command_col));
            pw.sends     = parse_jsonb_text(col_text(res, i, sends_col));
            pw.step      = col_i64(res, i, step_col);
            pw.timestamp = col_i64(res, i, ts_col);
            out.push_back(std::move(pw));
        }
        return out;
    });
}

void PostgresCheckpointStore::clear_writes(const std::string& thread_id,
                                           const std::string& parent_checkpoint_id) {
    clear_writes(thread_id, parent_checkpoint_id, CheckpointWriteFence{});
}

void PostgresCheckpointStore::clear_writes(const std::string& thread_id,
                                           const std::string& parent_checkpoint_id,
                                           const CheckpointWriteFence& write_fence) {
    check_opened_in_this_process();
    invoke_pg_before_write(this, thread_id, write_fence);
    with_conn([&](pg_conn* c) {
        if (!has_pg_write_guard(this)) {
            auto res = exec_prepared_cached(
                this, c, kSqlClearWritesFast,
                {thread_id, parent_checkpoint_id, write_fence.active() ? "true" : "false",
                 write_fence.owner_scope, write_fence.run_id, std::to_string(write_fence.fence)});
            if (col_text(res, 0, 0) == "t") {
                return;
            }
            if (write_fence.active() && !PQgetisnull(res, 0, 1)) {
                const std::uint64_t stored = std::stoull(col_text(res, 0, 1));
                if (stored > write_fence.fence) {
                    throw CheckpointWriteFenceError(CheckpointWriteFenceRefusal{
                        write_fence.owner_scope, write_fence.run_id, write_fence.fence, stored});
                }
            }
        }
        (void)exec_sql(c, "BEGIN");
        try {
            check_fence_on_conn(this, c, write_fence);
            invoke_pg_write_guard(this, c, thread_id);
            (void)exec_prepared_cached(this, c, kSqlClearWritesSql,
                                       {thread_id, parent_checkpoint_id});
            (void)exec_sql(c, "COMMIT");
        } catch (...) {
            PGresult* r = PQexec(c, "ROLLBACK");
            if (r) PQclear(r);
            throw;
        }
    });
}

size_t PostgresCheckpointStore::blob_count() {
    check_opened_in_this_process();
    return with_conn([&](pg_conn* c) -> size_t {
        auto res = exec_params(c,
                               "SELECT (SELECT COUNT(*) FROM neograph_checkpoint_blobs) + "
                               "(SELECT COUNT(*) FROM neograph_checkpoint_blob_variants) AS n",
                               {});
        return col_sz(res, 0, 0);
    });
}

// ─────────────────────────────────────────────────────────────────────
// Async path — libpq nonblocking mode driven by asio::posix
// ─────────────────────────────────────────────────────────────────────
//
// Contract mirrors the sync helpers above, but every wait (flush,
// consume) yields via `co_await sock.async_wait(...)`. The connection
// is temporarily flipped to nonblocking for the exchange and flipped
// back on every exit path — so the pool slot remains usable by the
// sync path after the async call returns.
//
// One wire quirk worth noting: asio::posix::stream_descriptor tries to
// close its fd on destruction. We wrap PQsocket(conn) without wanting
// that — the fd belongs to the PGconn, PQfinish closes it. A RAII
// `release()` guard strips the ownership before the descriptor's
// destructor runs, so the fd survives.

namespace {

struct QueryNotDrained {
    std::exception_ptr cause;
    bool               retryable;
};

enum class SocketReady { Read, Write };

std::atomic<int> connection_poll_delay_ms_for_test{0};
std::atomic<int> connection_timeout_ms_for_test{-1};

asio::thread_pool& connection_start_pool() {
    // PQconnectStart/PQconnectPoll can perform blocking hostname lookup.
    // Keep that work off user executors on a bounded, process-lifetime pool.
    // The intentional process-lifetime allocation also avoids shutdown racing
    // a resolver call that the platform API does not let us cancel. The holder
    // is allocated and never freed for the same reason, so no destructor joins
    // the pool at exit. A child made by fork has none of the parent's threads:
    // it makes a pool of its own and leaves the parent's alone.
    static auto* const holder = new ::neograph::detail::ProcessOwned<asio::thread_pool>();
    return holder->get([] { return std::make_unique<asio::thread_pool>(2); });
}

struct ConnectionAttempt {
    std::unique_ptr<PgConn> conn;
};

[[noreturn]] void throw_connect_timeout(std::chrono::milliseconds timeout) {
    throw std::runtime_error("PostgresCheckpointStore: connection timed out after " +
                             std::to_string(timeout.count()) + " ms while polling libpq");
}

template <typename Result, typename Fn>
asio::awaitable<Result> run_connection_step_off_executor(
    Fn fn, std::chrono::steady_clock::time_point deadline, std::chrono::milliseconds timeout) {
    auto task   = std::make_shared<std::packaged_task<Result()>>(std::move(fn));
    auto result = task->get_future();
    // The task captures ConnectionAttempt. If timeout/cancellation releases
    // the caller, the worker still owns the PGconn until its blocking call
    // returns, preventing both a use-after-free and a leaked connection.
    asio::post(connection_start_pool(), [task] { (*task)(); });

    auto ex = co_await asio::this_coro::executor;
    while (result.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) throw_connect_timeout(timeout);
        asio::steady_timer poll_timer(ex, std::min(deadline, now + std::chrono::milliseconds(2)));
        co_await           poll_timer.async_wait(asio::use_awaitable);
    }
    co_return result.get();
}

bool is_operation_aborted(const std::exception_ptr& error) {
    try {
        std::rethrow_exception(error);
    } catch (const asio::system_error& e) {
        return e.code() == asio::error::operation_aborted;
    } catch (...) {
        return false;
    }
}

void discard_cancelled_connection_off_executor(std::unique_ptr<PgConn> conn) {
    if (!conn) return;
    auto owned = std::shared_ptr<PgConn>(conn.release());
    asio::post(connection_start_pool(), [owned] {
        auto cancel = std::unique_ptr<PGcancel, decltype(&PQfreeCancel)>(PQgetCancel(owned->raw),
                                                                         PQfreeCancel);
        if (cancel) {
            char error[256]{};
            (void)PQcancel(cancel.get(), error, sizeof(error));
        }
        // `owned` closes the original connection only after PQcancel returns.
    });
}

template <typename Socket>
asio::awaitable<SocketReady> wait_socket_either(Socket& sock) {
    auto [order, read_error, write_error] =
        co_await asio::experimental::make_parallel_group(
            [&](auto token) { return sock.async_wait(Socket::wait_read, std::move(token)); },
            [&](auto token) { return sock.async_wait(Socket::wait_write, std::move(token)); })
            .async_wait(asio::experimental::wait_for_one(), asio::use_awaitable);

    // If both readiness notifications completed before cancellation reached
    // the loser, prefer read so server NOTICE traffic cannot be starved.
    if (!read_error) co_return SocketReady::Read;
    if (order[0] == 1 && !write_error) co_return SocketReady::Write;
    throw asio::system_error(order[0] == 0 ? read_error : write_error);
}

template <typename Socket>
asio::awaitable<void> wait_socket_until(Socket&                               sock,
                                        bool                                  reading,
                                        std::chrono::steady_clock::time_point deadline,
                                        std::chrono::milliseconds             timeout) {
    auto ex = co_await asio::this_coro::executor;
    asio::steady_timer timer(ex, deadline);
    auto               wait_type = reading ? Socket::wait_read : Socket::wait_write;
    auto [order, socket_error, timer_error] =
        co_await asio::experimental::make_parallel_group(
            [&](auto token) { return sock.async_wait(wait_type, std::move(token)); },
            [&](auto token) { return timer.async_wait(std::move(token)); })
            .async_wait(asio::experimental::wait_for_one(), asio::use_awaitable);

    if (order[0] == 1 && !timer_error) {
        throw_connect_timeout(timeout);
    }
    if (socket_error) throw asio::system_error(socket_error);
}

asio::awaitable<SocketReady> wait_pg_socket_either(pg_conn* c) {
    auto ex               = co_await asio::this_coro::executor;
    int                fd = PQsocket(c);
    if (fd < 0) {
        throw BrokenConnection(std::string("PQsocket: ") + PQerrorMessage(c));
    }

#ifdef _WIN32
    asio::ip::tcp::socket sock(ex);
    using NativeSock = asio::ip::tcp::socket::native_handle_type;
    sock.assign(asio::ip::tcp::v4(), static_cast<NativeSock>(fd));
    struct SockRelease {
        asio::ip::tcp::socket& s;
        ~SockRelease() {
            try {
                (void)s.release();
            } catch (...) {}
        }
    } rel{sock};
    co_return co_await wait_socket_either(sock);
#else
    asio::posix::stream_descriptor sock(ex, fd);
    struct SockRelease {
        asio::posix::stream_descriptor& s;
        ~SockRelease() {
            try {
                s.release();
            } catch (...) {}
        }
    } rel{sock};
    co_return co_await wait_socket_either(sock);
#endif
}

asio::awaitable<void> wait_pg_socket(pg_conn* c, bool reading) {
    auto ex                         = co_await asio::this_coro::executor;
    auto cancellation               = co_await asio::this_coro::cancellation_state;
    int                          fd = PQsocket(c);
    if (fd < 0) {
        throw BrokenConnection(std::string("PQsocket: ") + PQerrorMessage(c));
    }

#ifdef _WIN32
    asio::ip::tcp::socket sock(ex);
    using NativeSock = asio::ip::tcp::socket::native_handle_type;
    sock.assign(asio::ip::tcp::v4(), static_cast<NativeSock>(fd));
    struct SockRelease {
        asio::ip::tcp::socket& s;
        ~SockRelease() {
            try {
                (void)s.release();
            } catch (...) {}
        }
    } rel{sock};
    co_await sock.async_wait(
        reading ? asio::ip::tcp::socket::wait_read : asio::ip::tcp::socket::wait_write,
        asio::bind_cancellation_slot(cancellation.slot(), asio::use_awaitable));
#else
    asio::posix::stream_descriptor sock(ex, fd);
    struct SockRelease {
        asio::posix::stream_descriptor& s;
        ~SockRelease() {
            try {
                s.release();
            } catch (...) {}
        }
    } rel{sock};
    co_await sock.async_wait(
        reading ? asio::posix::stream_descriptor::wait_read
                : asio::posix::stream_descriptor::wait_write,
        asio::bind_cancellation_slot(cancellation.slot(), asio::use_awaitable));
#endif
}

asio::awaitable<void> wait_pg_socket_until(pg_conn*                              c,
                                           bool                                  reading,
                                           std::chrono::steady_clock::time_point deadline,
                                           std::chrono::milliseconds             timeout) {
    auto ex               = co_await asio::this_coro::executor;
    int                fd = PQsocket(c);
    if (fd < 0) {
        throw BrokenConnection(std::string("PQsocket: ") + PQerrorMessage(c));
    }

#ifdef _WIN32
    asio::ip::tcp::socket sock(ex);
    using NativeSock = asio::ip::tcp::socket::native_handle_type;
    sock.assign(asio::ip::tcp::v4(), static_cast<NativeSock>(fd));
    struct SockRelease {
        asio::ip::tcp::socket& s;
        ~SockRelease() {
            try {
                (void)s.release();
            } catch (...) {}
        }
    } rel{sock};
    co_await wait_socket_until(sock, reading, deadline, timeout);
#else
    asio::posix::stream_descriptor sock(ex, fd);
    struct SockRelease {
        asio::posix::stream_descriptor& s;
        ~SockRelease() {
            try {
                s.release();
            } catch (...) {}
        }
    } rel{sock};
    co_await wait_socket_until(sock, reading, deadline, timeout);
#endif
}

std::chrono::milliseconds connect_timeout_from_options(PQconninfoOption* options) {
    constexpr auto kProjectDefault = ::neograph::kPostgresDefaultWaitBound;
    if (!options) return kProjectDefault;

    for (auto* option = options; option->keyword; ++option) {
        if (std::strcmp(option->keyword, "connect_timeout") != 0 || !option->val || !*option->val) {
            continue;
        }
        char* end     = nullptr;
        long  seconds = std::strtol(option->val, &end, 10);
        if (end && *end == '\0' && seconds > 0) {
            // libpq documents a two-second minimum for connect_timeout.
            return std::chrono::seconds(std::max(2L, seconds));
        }
        break;
    }
    return kProjectDefault;
}

std::chrono::milliseconds connect_timeout_from_conninfo(const std::string& conn_str) {
    char*             error   = nullptr;
    PQconninfoOption* options = PQconninfoParse(conn_str.c_str(), &error);
    struct ParseFree {
        PQconninfoOption* options;
        char*             error;
        ~ParseFree() {
            if (options) PQconninfoFree(options);
            if (error) PQfreemem(error);
        }
    } free_parse{options, error};
    return connect_timeout_from_options(options);
}

std::chrono::milliseconds async_connect_timeout(pg_conn* c) {
    int test_timeout = connection_timeout_ms_for_test.load(std::memory_order_relaxed);
    if (test_timeout >= 0) return std::chrono::milliseconds(test_timeout);

    PQconninfoOption* options = PQconninfo(c);
    struct OptionsFree {
        PQconninfoOption* options;
        ~OptionsFree() {
            if (options) PQconninfoFree(options);
        }
    } free_options{options};
    return connect_timeout_from_options(options);
}

asio::awaitable<void> start_connection_off_executor(
    const std::shared_ptr<ConnectionAttempt>& attempt,
    const std::string&                        url,
    std::chrono::steady_clock::time_point     deadline,
    std::chrono::milliseconds                 timeout) {
    (void)co_await run_connection_step_off_executor<int>(
        [attempt, url] {
            attempt->conn = std::make_unique<PgConn>(PQconnectStart(url.c_str()));
            return 0;
        },
        deadline, timeout);
}

asio::awaitable<PostgresPollingStatusType> poll_connection_off_executor(
    const std::shared_ptr<ConnectionAttempt>& attempt,
    std::chrono::steady_clock::time_point     deadline,
    std::chrono::milliseconds                 timeout) {
    co_return co_await run_connection_step_off_executor<PostgresPollingStatusType>(
        [attempt] {
            // Test seam models the potentially blocking hostname lookup that
            // PostgreSQL documents inside the first PQconnectPoll call.
            int delay = connection_poll_delay_ms_for_test.load(std::memory_order_relaxed);
            if (delay > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            }
            return PQconnectPoll(attempt->conn->raw);
        },
        deadline, timeout);
}

asio::awaitable<void> apply_checkpoint_session_tuning_async(pg_conn* raw);

asio::awaitable<std::unique_ptr<PgConn>> open_conn_async(const std::string& url) {
    // PostgreSQL 16 libpq contract, consulted 2026-07-19:
    // PQconnectStart/PQconnectPoll can block on DNS without hostaddr, and
    // connect_timeout is ignored by PQconnectPoll. Both calls therefore run
    // on the bounded sidecar above; worker steps and socket waits both race
    // our deadline.
    // https://www.postgresql.org/docs/16/libpq-connect.html
    auto     started         = std::chrono::steady_clock::now();
    auto     start_timeout   = connection_timeout_ms_for_test.load(std::memory_order_relaxed);
    auto     initial_timeout = start_timeout >= 0 ? std::chrono::milliseconds(start_timeout)
                                                  : connect_timeout_from_conninfo(url);
    auto     attempt         = std::make_shared<ConnectionAttempt>();
    co_await start_connection_off_executor(attempt, url, started + initial_timeout,
                                           initial_timeout);
    pg_conn* raw = attempt->conn->raw;
    if (!raw) {
        throw std::runtime_error("PostgresCheckpointStore: connection failed: null PGconn");
    }
    if (PQstatus(raw) == CONNECTION_BAD) {
        throw std::runtime_error(std::string("PostgresCheckpointStore: connection failed: ") +
                                 PQerrorMessage(raw));
    }

    auto timeout  = async_connect_timeout(raw);
    auto deadline = started + timeout;
    auto status   = PGRES_POLLING_WRITING;
    for (;;) {
        if (status == PGRES_POLLING_READING) {
            co_await wait_pg_socket_until(raw, true, deadline, timeout);
        } else if (status == PGRES_POLLING_WRITING) {
            co_await wait_pg_socket_until(raw, false, deadline, timeout);
        }

        status = co_await poll_connection_off_executor(attempt, deadline, timeout);
        if (std::chrono::steady_clock::now() >= deadline && status != PGRES_POLLING_OK) {
            throw_connect_timeout(timeout);
        }
        if (status == PGRES_POLLING_OK) {
            co_await apply_checkpoint_session_tuning_async(raw);
            co_return std::move(attempt->conn);
        }
        if (status == PGRES_POLLING_FAILED) {
            throw std::runtime_error(std::string("PostgresCheckpointStore: connection failed: ") +
                                     PQerrorMessage(raw));
        }
    }
}

template <typename Send>
asio::awaitable<std::vector<PgResult>> exec_async_results(pg_conn*    c,
                                                          const char* context,
                                                          Send        send) {
    if (PQsetnonblocking(c, 1) != 0) {
        throw std::runtime_error(std::string("PQsetnonblocking(1): ") + PQerrorMessage(c));
    }
    struct ModeRestore {
        pg_conn* c;
        ~ModeRestore() { PQsetnonblocking(c, 0); }
    } restore{c};

    if (send() != 1) {
        std::string msg = std::string(context) + ": " + PQerrorMessage(c);
        if (PQstatus(c) != CONNECTION_OK) throw BrokenConnection(msg);
        throw std::runtime_error(msg);
    }

    bool drained = false;
    try {
        // PostgreSQL 16 libpq contract, consulted 2026-07-19: PQflush(1)
        // requires waiting for read OR write readiness. Read-ready must call
        // PQconsumeInput so server NOTICE backpressure cannot deadlock writes.
        // https://www.postgresql.org/docs/16/libpq-async.html
        while (true) {
            int f = PQflush(c);
            if (f == 0) break;
            if (f < 0) {
                std::string msg = std::string("PQflush: ") + PQerrorMessage(c);
                if (PQstatus(c) != CONNECTION_OK) throw BrokenConnection(msg);
                throw std::runtime_error(msg);
            }
            if (co_await wait_pg_socket_either(c) == SocketReady::Read && PQconsumeInput(c) != 1) {
                std::string msg = std::string("PQconsumeInput during flush: ") + PQerrorMessage(c);
                if (PQstatus(c) != CONNECTION_OK) throw BrokenConnection(msg);
                throw std::runtime_error(msg);
            }
        }

        // PQgetResult is nonblocking only after PQisBusy says the next
        // result is ready. Repeat that readiness cycle for every result;
        // multi-statement schema setup can produce more than one.
        std::vector<PgResult> results;
        for (;;) {
            while (PQisBusy(c)) {
                co_await wait_pg_socket(c, true);
                if (PQconsumeInput(c) != 1) {
                    std::string msg = std::string("PQconsumeInput: ") + PQerrorMessage(c);
                    if (PQstatus(c) != CONNECTION_OK) throw BrokenConnection(msg);
                    throw std::runtime_error(msg);
                }
            }
            auto* next = PQgetResult(c);
            if (!next) break;
            results.emplace_back(next);
        }
        drained = true;
        if (results.empty()) {
            throw std::runtime_error("PQgetResult: no result");
        }
        for (auto& result : results)
            check_ok(result, c, context);
        co_return results;
    } catch (...) {
        if (!drained) {
            auto cause     = std::current_exception();
            bool retryable = false;
            try {
                std::rethrow_exception(cause);
            } catch (const BrokenConnection&) {
                retryable = true;
            } catch (...) {}
            throw QueryNotDrained{cause, retryable};
        }
        throw;
    }
}

asio::awaitable<void> apply_checkpoint_session_tuning_async(pg_conn* raw) {
    if (!raw || PQserverVersion(raw) < 120000) co_return;
    (void)co_await exec_async_results(raw, "SET plan_cache_mode", [&] {
        return PQsendQuery(raw, "SET plan_cache_mode = force_generic_plan");
    });
}

asio::awaitable<PgResult> exec_params_async(pg_conn*                        c,
                                            const char*                     sql,
                                            const std::vector<std::string>& params,
                                            const std::vector<bool>&        nulls = {}) {
    std::vector<const char*> vals(params.size(), nullptr);
    for (size_t i = 0; i < params.size(); ++i) {
        bool is_null = (i < nulls.size() && nulls[i]);
        vals[i]      = is_null ? nullptr : params[i].c_str();
    }

    note_statement_sent();
    auto results = co_await exec_async_results(c, "exec_params_async", [&] {
        return PQsendQueryParams(c, sql, static_cast<int>(params.size()),
                                 /*paramTypes=*/nullptr, vals.data(),
                                 /*lengths=*/nullptr,
                                 /*formats=*/nullptr,
                                 /*resultFormat=*/0);
    });
    co_return               std::move(results.front());
}

asio::awaitable<void> exec_sql_async(pg_conn* c, const char* sql) {
    note_statement_sent();
    (void)co_await exec_async_results(c, "exec_sql_async", [&] { return PQsendQuery(c, sql); });
}

asio::awaitable<PgResult> exec_prepared_async(pg_conn*                        c,
                                              const std::string&              stmt_name,
                                              const std::vector<std::string>& params,
                                              const std::vector<bool>&        nulls = {}) {
    std::vector<const char*> vals(params.size(), nullptr);
    for (size_t i = 0; i < params.size(); ++i) {
        bool is_null = (i < nulls.size() && nulls[i]);
        vals[i]      = is_null ? nullptr : params[i].c_str();
    }
    note_statement_sent();
    auto results = co_await exec_async_results(c, "exec_prepared_async", [&] {
        return PQsendQueryPrepared(c, stmt_name.c_str(), static_cast<int>(params.size()),
                                   vals.data(),
                                   /*lengths=*/nullptr,
                                   /*formats=*/nullptr,
                                   /*resultFormat=*/0);
    });
    co_return std::move(results.front());
}

#ifdef LIBPQ_HAS_PIPELINING
asio::awaitable<PgResult> exec_prepare_and_query_pipelined_async(
    const PostgresCheckpointStore*  store,
    pg_conn*                        c,
    const char*                     sql,
    const std::string&              stmt_name,
    std::uint64_t                   stmt_epoch,
    const std::vector<std::string>& params,
    const std::vector<bool>&        nulls) {
    if (PQsetnonblocking(c, 1) != 0) {
        throw std::runtime_error(std::string("PQsetnonblocking(1): ") + PQerrorMessage(c));
    }
    struct ModeRestore {
        pg_conn* c;
        ~ModeRestore() { PQsetnonblocking(c, 0); }
    } restore{c};

    std::vector<const char*> vals(params.size(), nullptr);
    for (size_t i = 0; i < params.size(); ++i) {
        const bool is_null = (i < nulls.size() && nulls[i]);
        vals[i]            = is_null ? nullptr : params[i].c_str();
    }

    if (PQenterPipelineMode(c) != 1) {
        std::string msg = std::string("PQenterPipelineMode: ") + PQerrorMessage(c);
        if (PQstatus(c) != CONNECTION_OK) throw BrokenConnection(msg);
        throw std::runtime_error(msg);
    }

    if (PQsendPrepare(c, stmt_name.c_str(), sql, static_cast<int>(params.size()), nullptr) != 1) {
        std::string msg = std::string("PQsendPrepare: ") + PQerrorMessage(c);
        (void)PQexitPipelineMode(c);
        if (PQstatus(c) != CONNECTION_OK) throw BrokenConnection(msg);
        throw std::runtime_error(msg);
    }

    bool got_sync = false;
    try {
        note_statement_sent();
        if (PQsendQueryPrepared(c, stmt_name.c_str(), static_cast<int>(params.size()),
                                vals.data(),
                                /*lengths=*/nullptr,
                                /*formats=*/nullptr,
                                /*resultFormat=*/0) != 1) {
            std::string msg = std::string("PQsendQueryPrepared: ") + PQerrorMessage(c);
            if (PQstatus(c) != CONNECTION_OK) throw BrokenConnection(msg);
            throw std::runtime_error(msg);
        }
        if (PQpipelineSync(c) != 1) {
            std::string msg = std::string("PQpipelineSync: ") + PQerrorMessage(c);
            if (PQstatus(c) != CONNECTION_OK) throw BrokenConnection(msg);
            throw std::runtime_error(msg);
        }

        while (true) {
            const int f = PQflush(c);
            if (f == 0) break;
            if (f < 0) {
                std::string msg = std::string("PQflush: ") + PQerrorMessage(c);
                if (PQstatus(c) != CONNECTION_OK) throw BrokenConnection(msg);
                throw std::runtime_error(msg);
            }
            if (co_await wait_pg_socket_either(c) == SocketReady::Read && PQconsumeInput(c) != 1) {
                std::string msg = std::string("PQconsumeInput during flush: ") + PQerrorMessage(c);
                if (PQstatus(c) != CONNECTION_OK) throw BrokenConnection(msg);
                throw std::runtime_error(msg);
            }
        }

        std::vector<PgResult> cmd_results;
        cmd_results.reserve(2);
        int nulls_in_a_row = 0;
        while (!got_sync) {
            while (PQisBusy(c)) {
                co_await wait_pg_socket(c, true);
                if (PQconsumeInput(c) != 1) {
                    std::string msg = std::string("PQconsumeInput: ") + PQerrorMessage(c);
                    if (PQstatus(c) != CONNECTION_OK) throw BrokenConnection(msg);
                    throw std::runtime_error(msg);
                }
            }
            auto* next = PQgetResult(c);
            if (!next) {
                if (++nulls_in_a_row >= 2) {
                    break;
                }
                continue;
            }
            nulls_in_a_row = 0;
            if (PQresultStatus(next) == PGRES_PIPELINE_SYNC) {
                PQclear(next);
                got_sync = true;
                break;
            }
            cmd_results.emplace_back(next);
        }
        if (!got_sync) {
            throw std::runtime_error("exec_prepare_and_query_pipelined_async: missing pipeline sync");
        }
        while (!PQisBusy(c)) {
            auto* tail = PQgetResult(c);
            if (!tail) break;
            PQclear(tail);
        }
        (void)PQexitPipelineMode(c);

        if (cmd_results.empty()) {
            throw std::runtime_error("exec_prepare_and_query_pipelined_async: missing prepare result");
        }
        if (PQresultStatus(cmd_results[0]) == PGRES_COMMAND_OK && store) {
            auto            state     = pool_wait_state(store);
            std::lock_guard lock(state->prep_mutex);
            const auto      now_epoch = state->schema_epoch.load(std::memory_order_acquire);
            if (now_epoch == stmt_epoch) {
                auto& entry = state->prepared_by_conn[c];
                if (entry.epoch == stmt_epoch) {
                    entry.names.emplace(sql, stmt_name);
                }
            }
        }
        check_ok(cmd_results[0], c, "PQsendPrepare");
        if (cmd_results.size() < 2) {
            throw std::runtime_error("exec_prepare_and_query_pipelined_async: missing query result");
        }
        check_ok(cmd_results[1], c, "exec_prepared_async");
        co_return std::move(cmd_results[1]);
    } catch (...) {
        if (!got_sync) {
            auto cause     = std::current_exception();
            bool retryable = false;
            try {
                std::rethrow_exception(cause);
            } catch (const BrokenConnection&) {
                retryable = true;
            } catch (...) {}
            throw QueryNotDrained{cause, retryable};
        }
        throw;
    }
}
#endif

asio::awaitable<PgResult> exec_prepared_cached_async(const PostgresCheckpointStore* store,
                                                     pg_conn*                        c,
                                                     const char*                     sql,
                                                     const std::vector<std::string>& params,
                                                     const std::vector<bool>&        nulls = {}) {
    if (!store) {
        co_return co_await exec_params_async(c, sql, params, nulls);
    }
    auto state = pool_wait_state(store);
    const std::uint64_t cur_epoch = state->schema_epoch.load(std::memory_order_acquire);
    std::uint64_t stmt_epoch = cur_epoch;
    std::uint64_t next_id    = 0;
    bool          need_dealloc = false;
    std::string   cached_name;
    {
        std::lock_guard lock(state->prep_mutex);
        auto& entry = state->prepared_by_conn[c];
        if (entry.epoch != cur_epoch) {
            need_dealloc = !entry.names.empty();
            entry.names.clear();
            entry.epoch = cur_epoch;
        }
        if (const auto it = entry.names.find(sql); it != entry.names.end()) {
            cached_name = it->second;
        } else {
            stmt_epoch = cur_epoch;
            next_id    = ++entry.next_id;
        }
    }
    if (!cached_name.empty()) {
        co_return co_await exec_prepared_async(c, cached_name, params, nulls);
    }
    if (need_dealloc && PQtransactionStatus(c) == PQTRANS_IDLE) {
        (void)co_await exec_async_results(c, "DEALLOCATE ALL",
                                          [&] { return PQsendQuery(c, "DEALLOCATE ALL"); });
    }
    std::string stmt_name =
        "ng_cp_" + std::to_string(stmt_epoch) + "_" + std::to_string(next_id);
#ifdef LIBPQ_HAS_PIPELINING
    if (PQlibVersion() >= 140000 &&
        PQpipelineStatus(c) == PQ_PIPELINE_OFF &&
        PQtransactionStatus(c) != PQTRANS_INERROR) {
        co_return co_await exec_prepare_and_query_pipelined_async(
            store, c, sql, stmt_name, stmt_epoch, params, nulls);
    }
#endif
    const int n_params = static_cast<int>(params.size());
    (void)co_await exec_async_results(c, "PQsendPrepare", [&] {
        return PQsendPrepare(c, stmt_name.c_str(), sql, n_params, nullptr);
    });
    {
        std::lock_guard lock(state->prep_mutex);
        const auto now_epoch = state->schema_epoch.load(std::memory_order_acquire);
        if (now_epoch == stmt_epoch) {
            auto& entry = state->prepared_by_conn[c];
            if (entry.epoch == stmt_epoch) {
                entry.names.emplace(sql, stmt_name);
            }
        }
    }
    co_return co_await exec_prepared_async(c, stmt_name, params, nulls);
}

asio::awaitable<Checkpoint> finish_load_async(pg_conn* c, LoadedShell ls,
                                              const PostgresCheckpointStore* store = nullptr) {
    std::map<std::string, json> blobs;
    const auto                  variants = shape_variants(ls.checkpoint_shape);
    const auto                  batches  = partition_blob_requests(ls.channel_versions, variants);
    if (!batches.at_base.empty()) {
        std::vector<std::string> params{ls.cp.thread_id, batches.at_base.dump()};
        PgResult                 result;
        if (store) {
            result = co_await exec_prepared_cached_async(store, c, kSqlFetchBaseBlobs, params);
        } else {
            result = co_await exec_params_async(c, kSqlFetchBaseBlobs, params);
        }
        for (int row = 0; row < PQntuples(result); ++row) {
            blobs.emplace(col_text(result, row, 0), stored_json(result, row, "blob_text", "blob_data"));
        }
    }
    if (!batches.variant_reqs.empty()) {
        std::vector<std::string> params{ls.cp.thread_id, batches.variant_reqs.dump()};
        PgResult                 result;
        if (store) {
            result = co_await exec_prepared_cached_async(store, c, kSqlFetchVariantBlobs, params);
        } else {
            result = co_await exec_params_async(c, kSqlFetchVariantBlobs, params);
        }
        for (int row = 0; row < PQntuples(result); ++row) {
            blobs.emplace(col_text(result, row, 0), stored_json(result, row, "blob_text", "blob_data"));
        }
    }
    ls.cp.channel_values = materialize_channel_values(ls.channel_versions, blobs,
                                                      static_cast<uint64_t>(ls.global_version));
    if (!ls.checkpoint_shape.is_null())
        restore_checkpoint_storage_shape(ls.cp, ls.checkpoint_shape, blobs);
    restore_checkpoint_storage_envelope(ls.cp);
    co_return std::move(ls.cp);
}

template <typename Fn>
auto journal_transaction_async(pg_conn* c, const std::string& key, Fn& operation,
                               const PostgresCheckpointStore* store = nullptr)
    -> decltype(operation()) {
    const std::vector<std::string> params{key};
    std::exception_ptr error;
    try {
        co_await exec_sql_async(c, "BEGIN");
        if (store) {
            (void)co_await exec_prepared_cached_async(store, c, kSqlJournalLock, params);
        } else {
            (void)co_await exec_params_async(c, kSqlJournalLock, params);
        }
        auto result = co_await operation();
        co_await exec_sql_async(c, "COMMIT");
        co_return std::move(result);
    } catch (const QueryNotDrained& uncertain) {
        throw QueryNotDrained{uncertain.cause, false};
    } catch (const BrokenConnection&) {
        // Never replay an operation whose COMMIT acknowledgement may be lost.
        throw QueryNotDrained{std::current_exception(), false};
    } catch (...) {
        error = std::current_exception();
    }
    // The exchange drained, so rollback can itself use native async I/O.
    try {
        co_await exec_sql_async(c, "ROLLBACK");
    } catch (...) {
        throw QueryNotDrained{error, false};
    }
    std::rethrow_exception(error);
}

asio::awaitable<void> initialize_schema_async(pg_conn* connection) {
    const std::string migration_key = "neograph:retained-provider-finite-scope/v2";
    auto migration = [&]() -> asio::awaitable<bool> {
        co_await exec_sql_async(connection, kSchemaDDL);
        const std::vector<std::string> no_params;
        auto marker = co_await exec_params_async(connection, kSqlRetainedMigration, no_params);
        if (PQntuples(marker) != 0) {
            auto retained = co_await exec_params_async(connection, kSqlRetainedMetadata, no_params);
            for (int row = 0; row < PQntuples(retained); ++row) {
                if (!retained_row_requires_obligation(retained, row)) continue;
                const std::vector<std::string> thread{
                    col_text(retained, row, col_idx(retained, "thread_id"))};
                (void)co_await exec_params_async(connection, kSqlJournalObligation, thread);
            }
        }
        co_return true;
    };
    (void)co_await journal_transaction_async(connection, migration_key, migration);
}

asio::awaitable<json> journal_read_head_async(pg_conn* c, const std::string& key) {
    const std::vector<std::string> params{key};
    auto result = co_await exec_params_async(c, kSqlJournalHead, params);
    co_return journal_row(result);
}

asio::awaitable<json> journal_read_effect_async(pg_conn* c, const std::string& key,
    const std::string& generation, const std::string& id) {
    const std::vector<std::string> params{key, generation, id};
    auto result = co_await exec_params_async(c, kSqlJournalEffect, params);
    co_return journal_row(result);
}

asio::awaitable<void> journal_write_head_async(pg_conn* c, const std::string& key,
                                              const json& head) {
    const std::vector<std::string> head_params{key, head.dump()};
    const std::vector<std::string> obligation_params{key};
    (void)co_await exec_params_async(c, kSqlJournalWriteHead, head_params);
    (void)co_await exec_params_async(c, kSqlJournalObligation, obligation_params);
}

asio::awaitable<void> journal_write_effect_async(pg_conn* c, const std::string& key,
    const std::string& generation, const std::string& id, const json& effect) {
    const std::vector<std::string> params{key, generation, id, effect.dump()};
    (void)co_await exec_params_async(c, kSqlJournalWriteEffect, params);
}

// The asynchronous twin of save_checkpoint_row.
asio::awaitable<std::uint64_t> save_checkpoint_row_async(
    const PostgresCheckpointStore* store,
    pg_conn* c,
    const Checkpoint& cp,
    const std::vector<std::string>& params,
    std::map<std::string, PgLineageChannel>* io_channels = nullptr) {
    auto res = co_await exec_prepared_cached_async(store, c, kSqlSaveAll, params);
    if (PQntuples(res) == 1 && PQgetisnull(res, 0, col_idx(res, "channel"))) {
        co_return extract_pg_save_seq(res, 0);
    }
    const auto second = save_with_variants_params(cp, params, res, nullptr, io_channels);
    auto       stored = co_await exec_prepared_cached_async(store, c, kSqlSaveWithVariants, second);
    if (PQntuples(stored) != 1) throw_lost_checkpoint(cp);
    co_return extract_pg_save_seq(stored, 0);
}

asio::awaitable<std::uint64_t> save_checkpoint_row_delta_async(
    const PostgresCheckpointStore* store,
    pg_conn* c,
    const Checkpoint& cp,
    PreparedPgSave& prepared) {
    if (!prepared.is_delta) {
        co_return co_await save_checkpoint_row_async(store, c, cp, prepared.params, &prepared.channels);
    }
    auto res = co_await exec_prepared_cached_async(store, c, kSqlSaveDelta, prepared.params);
    if (PQntuples(res) == 0) throw_lost_checkpoint(cp);
    const std::string status = col_text(res, 0, col_idx(res, "status"));
    if (status == "stale") {
        evict_pg_lineage_id(store, prepared.params.at(16));
        auto full         = build_pg_save_params_impl(cp, nullptr, nullptr);
        prepared.is_delta = false;
        prepared.params   = std::move(full.params);
        prepared.channels = std::move(full.channels);
        co_return co_await save_checkpoint_row_async(store, c, cp, prepared.params, &prepared.channels);
    }
    if (status == "ok") {
        co_return extract_pg_save_seq(res, 0);
    }
    const auto second = save_with_variants_params(
        cp, prepared.params, res, &prepared.inherited_variants, &prepared.channels);
    auto stored = co_await exec_prepared_cached_async(store, c, kSqlSaveWithVariants, second);
    if (PQntuples(stored) != 1) throw_lost_checkpoint(cp);
    co_return extract_pg_save_seq(stored, 0);
}

asio::awaitable<void> journal_check_source_async(pg_conn* c, const std::string& key,
    const std::string& id, const std::string& commitment) {
    if (id.empty()) co_return;
    const auto sql = std::string("SELECT ") + kSelectCols +
        " FROM neograph_checkpoints WHERE thread_id = $1 AND checkpoint_id = $2 FOR UPDATE";
    const std::vector<std::string> params{key, id};
    auto result = co_await exec_params_async(c, sql.c_str(), params);
    if (PQntuples(result) != 1)
        throw std::runtime_error("Managed budget source checkpoint is missing or changed");
    const auto checkpoint = co_await finish_load_async(c, row_to_loaded(result, 0));
    if (managed_budget_checkpoint_commitment(checkpoint) != commitment)
        throw std::runtime_error("Managed budget source checkpoint is missing or changed");
}

std::vector<std::string> make_fence_upsert_params(const CheckpointWriteFence& f) {
    std::vector<std::string> p;
    p.reserve(3);
    p.push_back(f.owner_scope);
    p.push_back(f.run_id);
    p.push_back(std::to_string(f.fence));
    return p;
}

std::vector<std::string> make_fence_select_params(const std::string& owner_scope,
                                                  const std::string& run_id) {
    std::vector<std::string> p;
    p.reserve(2);
    p.push_back(owner_scope);
    p.push_back(run_id);
    return p;
}

[[noreturn]] void throw_fence_error_from_result(const CheckpointWriteFence& wf,
                                                const PgResult& cur) {
    std::uint64_t stored = 0;
    if (PQntuples(cur) > 0) {
        stored = std::stoull(col_text(cur, 0, 0));
    }
    CheckpointWriteFenceRefusal refusal;
    refusal.owner_scope = wf.owner_scope;
    refusal.run_id = wf.run_id;
    refusal.writer_fence = wf.fence;
    refusal.stored_fence = stored;
    throw CheckpointWriteFenceError(std::move(refusal));
}

asio::awaitable<void> check_fence_on_conn_async(
    const PostgresCheckpointStore* store, pg_conn* c, CheckpointWriteFence write_fence) {
    write_fence.validate();
    if (!write_fence.active()) co_return;
    // The same compare as check_fence_on_conn: a share lock in the common case.
    const auto select_params = make_fence_select_params(write_fence.owner_scope, write_fence.run_id);
    const auto write_params  = make_fence_upsert_params(write_fence);
    auto shared = co_await exec_prepared_cached_async(store, c, kSqlFenceShare, select_params);
    if (PQntuples(shared) == 0) {
        auto created = co_await exec_prepared_cached_async(store, c, kSqlFenceCreate, write_params);
        if (PQntuples(created) != 1) {
            throw std::runtime_error("PostgresCheckpointStore: fence row was not created");
        }
        if (std::stoull(col_text(created, 0, 0)) > write_fence.fence)
            throw_fence_error_from_result(write_fence, created);
        co_return;
    }
    const std::uint64_t stored = std::stoull(col_text(shared, 0, 0));
    if (stored > write_fence.fence) throw_fence_error_from_result(write_fence, shared);
    if (stored == write_fence.fence) co_return;
    auto advanced = co_await exec_prepared_cached_async(store, c, kSqlFenceAdvance, write_params);
    if (PQntuples(advanced) != 1) {
        throw std::runtime_error("PostgresCheckpointStore: fence row did not advance");
    }
}

asio::awaitable<void> check_fence_on_conn_async(
    pg_conn* c, const CheckpointWriteFence& write_fence) {
    co_await check_fence_on_conn_async(nullptr, c, write_fence);
}

asio::awaitable<void> exec_put_write_fallback_on_conn_async(
    const PostgresCheckpointStore*              store,
    pg_conn*                                    c,
    PutWriteBatchKey                            key,
    CheckpointWriteFence                        write_fence,
    std::vector<std::shared_ptr<PutWriteEntry>> batch) {
    // Fallback when fast CTE declined insertion because an existing
    // fence row satisfied stored <= write_fence.fence.
    const std::vector<std::string> seq_params{key.thread_id, key.parent_checkpoint_id};
    std::exception_ptr             error;
    try {
        (void)co_await exec_sql_async(c, "BEGIN");
        co_await check_fence_on_conn_async(store, c, write_fence);
        for (const auto& entry_ptr : batch) {
            const auto& e       = *entry_ptr;
            auto        seq_res = co_await exec_prepared_cached_async(
                store, c, kSqlPutWriteSeq, seq_params);
            const int                next_seq = col_int(seq_res, 0, 0);
            std::vector<std::string> insert_params{
                key.thread_id,
                key.parent_checkpoint_id,
                std::to_string(next_seq),
                e.task_id,
                e.task_path,
                e.node_name,
                e.writes_str,
                e.command_str,
                e.sends_str,
                std::to_string(e.step),
                std::to_string(e.timestamp),
            };
            (void)co_await exec_prepared_cached_async(
                store, c, kSqlPutWriteInsert, insert_params);
        }
        (void)co_await exec_sql_async(c, "COMMIT");
        co_return;
    } catch (const QueryNotDrained&) {
        throw;
    } catch (const BrokenConnection&) {
        throw;
    } catch (...) {
        error = std::current_exception();
    }
    try {
        (void)co_await exec_sql_async(c, "ROLLBACK");
    } catch (...) {
        throw QueryNotDrained{error, false};
    }
    std::rethrow_exception(error);
}

asio::awaitable<void> exec_put_write_batch_on_conn_async(
    const PostgresCheckpointStore*              store,
    pg_conn*                                    c,
    PutWriteBatchKey                            key,
    CheckpointWriteFence                        write_fence,
    std::vector<std::shared_ptr<PutWriteEntry>> batch) {
    const std::string fence_active_str = key.fence_active ? "true" : "false";
    const std::string fence_str        = std::to_string(key.fence);

    json arr = json::array();
    for (std::size_t i = 0; i < batch.size(); ++i) {
        const auto& e = *batch[i];
        arr.push_back(json{
            {"ord", static_cast<int>(i + 1)},
            {"task_id", e.task_id},
            {"task_path", e.task_path},
            {"node_name", e.node_name},
            {"writes_json", e.writes_str},
            {"command_json", e.command_str},
            {"sends_json", e.sends_str},
            {"step", e.step},
            {"timestamp_ms", e.timestamp},
        });
    }
    std::string              batch_json = arr.dump();
    std::vector<std::string> batch_params{
        key.thread_id,
        key.parent_checkpoint_id,
        std::move(batch_json),
        fence_active_str,
        key.owner_scope,
        key.run_id,
        fence_str,
    };
    auto batch_res = co_await exec_prepared_cached_async(
        store, c, kSqlPutWriteBatchFast, batch_params);
    const std::size_t inserted_count =
        !PQgetisnull(batch_res, 0, 0)
            ? static_cast<std::size_t>(std::stoull(col_text(batch_res, 0, 0)))
            : 0U;
    if (inserted_count == batch.size()) {
        co_return;
    }
    if (write_fence.active() && !PQgetisnull(batch_res, 0, 1)) {
        const std::uint64_t stored = std::stoull(col_text(batch_res, 0, 1));
        if (stored > write_fence.fence) {
            throw CheckpointWriteFenceError(CheckpointWriteFenceRefusal{
                write_fence.owner_scope, write_fence.run_id, write_fence.fence, stored});
        }
    }
    co_await exec_put_write_fallback_on_conn_async(
        store, c, std::move(key), std::move(write_fence), std::move(batch));
}

asio::awaitable<void> exec_shared_put_write_batch_on_conn_async(
    const PostgresCheckpointStore*              store,
    pg_conn*                                    c,
    PutWriteBatchKey                            key,
    CheckpointWriteFence                        write_fence,
    std::vector<std::shared_ptr<PutWriteEntry>> batch,
    std::shared_ptr<bool>                       shared_sql_in_doubt) {
    *shared_sql_in_doubt = true;
    try {
        co_await exec_put_write_batch_on_conn_async(
            store, c, std::move(key), std::move(write_fence), std::move(batch));
    } catch (const BrokenConnection&) {
        *shared_sql_in_doubt = false;
        throw;
    }
}

}  // namespace

asio::awaitable<bool> PostgresCheckpointStore::wait_socket_either_for_test(int fd) {
    auto ex = co_await asio::this_coro::executor;
#ifdef _WIN32
    asio::ip::tcp::socket sock(ex);
    using NativeSock = asio::ip::tcp::socket::native_handle_type;
    sock.assign(asio::ip::tcp::v4(), static_cast<NativeSock>(fd));
    struct SockRelease {
        asio::ip::tcp::socket& s;
        ~SockRelease() {
            try {
                (void)s.release();
            } catch (...) {}
        }
    } rel{sock};
    co_return co_await wait_socket_either(sock) == SocketReady::Read;
#else
    asio::posix::stream_descriptor sock(ex, fd);
    struct SockRelease {
        asio::posix::stream_descriptor& s;
        ~SockRelease() {
            try {
                s.release();
            } catch (...) {}
        }
    } rel{sock};
    co_return co_await wait_socket_either(sock) == SocketReady::Read;
#endif
}

void PostgresCheckpointStore::set_async_connection_test_seams(int poll_delay_ms, int timeout_ms) {
    connection_poll_delay_ms_for_test.store(poll_delay_ms, std::memory_order_relaxed);
    connection_timeout_ms_for_test.store(timeout_ms, std::memory_order_relaxed);
}

int PostgresCheckpointStore::async_connection_timeout_ms_for_test(const std::string& conn_str) {
    return static_cast<int>(connect_timeout_from_conninfo(conn_str).count());
}

// Async peer of with_conn. `fn` is a named lvalue owned by the caller's
// coroutine frame; callers co_await this helper immediately so the closure
// remains valid across every suspension and retry.
//
// Definition stays in this TU because all instantiations originate here.
// The retry-on-broken-connection path avoids co_await inside a catch block
// (GCC 13 ICE): the catch marks `need_retry = true`, then the retry
// co_await happens outside the try.
template <typename Fn>
auto PostgresCheckpointStore::with_conn_async(Fn& fn) -> decltype(fn(std::declval<pg_conn*>())) {
    size_t idx = co_await acquire_slot_async();
    struct Releaser {
        PostgresCheckpointStore* self;
        size_t                   idx;
        ~Releaser() { self->release_slot(idx); }
    } guard{this, idx};

    if (!pool_[idx]) co_await rebuild_slot_async(idx);

    std::exception_ptr first_error;
    bool               need_retry          = false;
    bool               cancel_before_close = false;
    // First attempt under try — any co_await happens here, not in catch.
    try {
        co_return co_await fn(pool_[idx]->raw);
    } catch (const QueryNotDrained& error) {
        first_error         = error.cause;
        need_retry          = error.retryable;
        cancel_before_close = !need_retry && is_operation_aborted(error.cause);
    } catch (const BrokenConnection&) {
        first_error = std::current_exception();
        need_retry  = true;
    }

    // Once PQsendQueryParams succeeded, an interrupted exchange leaves
    // unread protocol data on the connection. A cancelled write may already
    // have reached PostgreSQL, so transfer that dirty connection to the
    // bounded worker that sends PQcancel before closing it. Reconnection is
    // deferred to the next operation and the write is never retried.
    if (!need_retry) {
        invalidate_conn_prepared(this, pool_[idx] ? pool_[idx]->raw : nullptr);
        if (cancel_before_close) {
            discard_cancelled_connection_off_executor(std::move(pool_[idx]));
        } else {
            pool_[idx].reset();
        }
        std::rethrow_exception(first_error);
    }
    invalidate_conn_prepared(this, pool_[idx] ? pool_[idx]->raw : nullptr);
    pool_[idx].reset();
    try {
        co_await rebuild_slot_async(idx);
    } catch (...) {
        throw;
    }

    // One retry is retained for a genuine broken connection. The second
    // attempt is never retried, but it still quarantines an undrained slot.
    std::exception_ptr second_error;
    bool               must_discard               = false;
    bool               cancel_second_before_close = false;
    try {
        co_return co_await fn(pool_[idx]->raw);
    } catch (const QueryNotDrained& error) {
        second_error               = error.cause;
        must_discard               = true;
        cancel_second_before_close = is_operation_aborted(error.cause);
    } catch (const BrokenConnection&) {
        second_error = std::current_exception();
    }

    invalidate_conn_prepared(this, pool_[idx] ? pool_[idx]->raw : nullptr);
    if (must_discard) {
        if (cancel_second_before_close) {
            discard_cancelled_connection_off_executor(std::move(pool_[idx]));
        } else {
            pool_[idx].reset();
        }
        std::rethrow_exception(second_error);
    }
    pool_[idx].reset();
    try {
        co_await rebuild_slot_async(idx);
    } catch (...) {
        throw;
    }
    std::rethrow_exception(second_error);
}

// ── Async method overrides ────────────────────────────────────────────

asio::awaitable<std::uint64_t> PostgresCheckpointStore::raise_fence_async(
    std::string owner_scope, std::string run_id, std::uint64_t min_fence) {
    check_opened_in_this_process();
    if (run_id.empty() || min_fence == 0) {
        throw std::invalid_argument(
            "PostgresCheckpointStore::raise_fence_async requires non-empty run_id and min_fence > 0");
    }
    const CheckpointWriteFence fence{owner_scope, run_id, min_fence};
    const auto params = make_fence_upsert_params(fence);
    const std::vector<std::string> empty_params{};
    auto operation = [&](pg_conn* c) -> asio::awaitable<std::uint64_t> {
        std::exception_ptr error;
        try {
            (void)co_await exec_params_async(c, "BEGIN", empty_params);
            auto res = co_await exec_params_async(c, kSqlFenceRaise, params);
            if (PQntuples(res) != 1) {
                throw std::runtime_error("PostgresCheckpointStore: raise_fence_async returned no row");
            }
            const std::uint64_t stored = std::stoull(col_text(res, 0, 0));
            invoke_pg_raise_guard(this, owner_scope, run_id, min_fence);
            (void)co_await exec_params_async(c, "COMMIT", empty_params);
            co_return stored;
        } catch (const QueryNotDrained&) {
            throw;
        } catch (const BrokenConnection&) {
            throw;
        } catch (...) {
            error = std::current_exception();
        }
        try {
            (void)co_await exec_params_async(c, "ROLLBACK", empty_params);
        } catch (...) {
            throw QueryNotDrained{error, false};
        }
        std::rethrow_exception(error);
    };
    co_return co_await with_conn_async(operation);
}

asio::awaitable<std::uint64_t> PostgresCheckpointStore::load_fence_async(
    std::string owner_scope, std::string run_id) {
    check_opened_in_this_process();
    if (run_id.empty()) co_return 0;
    const auto params = make_fence_select_params(owner_scope, run_id);
    auto operation = [&](pg_conn* c) -> asio::awaitable<std::uint64_t> {
        auto res = co_await exec_params_async(c, kSqlFenceSelect, params);
        if (PQntuples(res) == 0) co_return 0;
        co_return std::stoull(col_text(res, 0, 0));
    };
    co_return co_await with_conn_async(operation);
}

asio::awaitable<void> PostgresCheckpointStore::save_async(const Checkpoint& cp) {
    return save_async(cp, CheckpointWriteFence{});
}

asio::awaitable<void> PostgresCheckpointStore::save_async(
    const Checkpoint& cp, CheckpointWriteFence write_fence) {
    struct Impl {
        static asio::awaitable<void> run(PostgresCheckpointStore* store, Checkpoint cp,
                                         CheckpointWriteFence write_fence) {
            co_await detail::PgDeltaImpl::save_async_on(
                *store, std::move(cp), std::move(write_fence), nullptr, /*publish=*/false);
        }
    };
    return Impl::run(this, cp, std::move(write_fence));
}

asio::awaitable<std::optional<Checkpoint>> PostgresCheckpointStore::load_latest_async(
    const std::string& thread_id) {
    struct Impl {
        static asio::awaitable<std::optional<Checkpoint>> run(PostgresCheckpointStore* store,
                                                              std::string thread_id) {
            store->check_opened_in_this_process();
            // GCC 13 ICE workaround: build the param vector outside the
            // coroutine lambda; brace-init inside a coroutine body hits
            // build_special_member_call.
            std::vector<std::string> params{std::move(thread_id)};

            auto operation = [&, params](pg_conn* c) -> asio::awaitable<std::optional<Checkpoint>> {
                auto res =
                    co_await exec_prepared_cached_async(store, c, sql_load_latest(), params);
                if (PQntuples(res) == 0) co_return std::nullopt;
                co_return co_await finish_load_async(c, row_to_loaded(res, 0), store);
            };
            co_return co_await store->with_conn_async(operation);
        }
    };
    return Impl::run(this, thread_id);
}

asio::awaitable<std::optional<Checkpoint>> PostgresCheckpointStore::load_by_id_async(
    const std::string& id) {
    struct Impl {
        static asio::awaitable<std::optional<Checkpoint>> run(PostgresCheckpointStore* store,
                                                              std::string id) {
            store->check_opened_in_this_process();
            std::vector<std::string> params{std::move(id)};

            auto operation = [&, params](pg_conn* c) -> asio::awaitable<std::optional<Checkpoint>> {
                auto res =
                    co_await exec_prepared_cached_async(store, c, sql_load_by_id(), params);
                if (PQntuples(res) == 0) co_return std::nullopt;
                co_return co_await finish_load_async(c, row_to_loaded(res, 0), store);
            };
            co_return co_await store->with_conn_async(operation);
        }
    };
    return Impl::run(this, id);
}

asio::awaitable<std::vector<Checkpoint>> PostgresCheckpointStore::list_async(
    const std::string& thread_id, int limit) {
    struct Impl {
        static asio::awaitable<std::vector<Checkpoint>> run(PostgresCheckpointStore* store,
                                                            std::string thread_id, int limit) {
            store->check_opened_in_this_process();
            std::vector<std::string> params{std::move(thread_id), std::to_string(limit)};

            auto operation = [&, params](pg_conn* c) -> asio::awaitable<std::vector<Checkpoint>> {
                auto res =
                    co_await exec_prepared_cached_async(store, c, sql_list_checkpoints(), params);
                std::vector<Checkpoint> out;
                int                     n = PQntuples(res);
                out.reserve(n);
                for (int i = 0; i < n; ++i) {
                    out.push_back(co_await finish_load_async(c, row_to_loaded(res, i), store));
                }
                co_return out;
            };
            co_return co_await store->with_conn_async(operation);
        }
    };
    return Impl::run(this, thread_id, limit);
}

asio::awaitable<void> PostgresCheckpointStore::delete_thread_async(const std::string& thread_id) {
    return delete_thread_async(thread_id, CheckpointWriteFence{});
}

asio::awaitable<void> PostgresCheckpointStore::delete_thread_async(
    const std::string& thread_id, CheckpointWriteFence write_fence) {
    struct Impl {
        static asio::awaitable<void> run(PostgresCheckpointStore* store, std::string thread_id,
                                         CheckpointWriteFence write_fence) {
            store->check_opened_in_this_process();
            invoke_pg_before_write(store, thread_id, write_fence);
            std::vector<std::string> params{std::move(thread_id)};
            auto                     operation = [&, params](pg_conn* c) -> asio::awaitable<void> {
                auto mutation = [&]() -> asio::awaitable<bool> {
                    co_await check_fence_on_conn_async(c, write_fence);
                    invoke_pg_write_guard(store, c, params.front());
                    (void)co_await exec_params_async(
                        c, "DELETE FROM neograph_checkpoint_writes WHERE thread_id = $1", params);
                    (void)co_await exec_params_async(
                        c, "DELETE FROM neograph_checkpoint_blobs WHERE thread_id = $1", params);
                    (void)co_await exec_params_async(
                        c, "DELETE FROM neograph_checkpoint_blob_variants WHERE thread_id = $1",
                        params);
                    (void)co_await exec_params_async(
                        c, "DELETE FROM neograph_checkpoints WHERE thread_id = $1", params);
                    co_return true;
                };
                (void)co_await journal_transaction_async(c, params.front(), mutation);
            };
            co_await store->with_conn_async(operation);
            evict_pg_lineage_thread(store, params.front());
        }
    };
    return Impl::run(this, thread_id, std::move(write_fence));
}

asio::awaitable<bool> PostgresCheckpointStore::requires_managed_budget_async(std::string thread_id) {
    check_opened_in_this_process();
    if (consume_pg_fresh_unmanaged_thread(this, thread_id)) {
        co_return false;
    }
    std::vector<std::string> params{std::move(thread_id)};
    auto operation = [&](pg_conn* c) -> asio::awaitable<bool> {
        auto res = co_await exec_prepared_cached_async(this, c, kSqlRequiresManagedBudget, params);
        co_return PQntuples(res) != 0;
    };
    co_return co_await with_conn_async(operation);
}

asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>>
PostgresCheckpointStore::acquire_managed_budget_lease_async(
    ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
    std::string expected_checkpoint_commitment) {
    co_return co_await acquire_managed_budget_lease_async(
        std::move(scope), std::move(expected_checkpoint_id),
        std::move(expected_checkpoint_commitment), CheckpointWriteFence{});
}

asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>>
PostgresCheckpointStore::acquire_managed_budget_lease_async(
    ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
    std::string expected_checkpoint_commitment, CheckpointWriteFence write_fence) {
    check_opened_in_this_process();
    using Acquired = std::pair<std::shared_ptr<OwnedManagedBudgetLease>, json>;
    const auto key = Journal::storage_key(scope);
    evict_pg_fresh_unmanaged_thread(this, key);
    if (scope.thread_id != key) {
        evict_pg_fresh_unmanaged_thread(this, scope.thread_id);
    }
    invoke_pg_before_write(this, key, write_fence);
    const std::vector<std::string> params{key};
    auto operation = [&](pg_conn* c) -> asio::awaitable<Acquired> {
        auto mutation = [&]() -> asio::awaitable<Acquired> {
            co_await check_fence_on_conn_async(c, write_fence);
            invoke_pg_write_guard(this, c, key);
            auto head = co_await journal_read_head_async(c, key);
            auto obligation = co_await exec_prepared_cached_async(this, c, kSqlRequiresManagedBudget, params);
            co_await journal_check_source_async(c, key, expected_checkpoint_id,
                                                expected_checkpoint_commitment);
            auto lease = Journal::acquire(head, PQntuples(obligation) != 0, scope,
                                          expected_checkpoint_id, expected_checkpoint_commitment);
            co_await journal_write_head_async(c, key, head);
            co_return std::make_pair(std::move(lease), std::move(head));
        };
        co_return co_await journal_transaction_async(c, key, mutation);
    };
    auto committed = co_await with_conn_async(operation);
    Journal::refresh(committed.first, committed.second);
    co_return std::move(committed.first);
}

asio::awaitable<ManagedBudgetEffectReceipt> PostgresCheckpointStore::begin_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
    std::uint64_t exact_claim_amount, std::string prepared_request_digest) {
    co_return co_await begin_managed_budget_effect_async(
        std::move(lease), std::move(effect_id), exact_claim_amount,
        std::move(prepared_request_digest), CheckpointWriteFence{});
}

asio::awaitable<ManagedBudgetEffectReceipt> PostgresCheckpointStore::begin_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
    std::uint64_t exact_claim_amount, std::string prepared_request_digest,
    CheckpointWriteFence write_fence) {
    check_opened_in_this_process();
    using Begun = std::pair<ManagedBudgetEffectReceipt, json>;
    const auto key = journal_key(lease);
    invoke_pg_before_write(this, key, write_fence);
    auto operation = [&](pg_conn* c) -> asio::awaitable<Begun> {
        auto mutation = [&]() -> asio::awaitable<Begun> {
            co_await check_fence_on_conn_async(c, write_fence);
            invoke_pg_write_guard(this, c, key);
            auto head = co_await journal_read_head_async(c, key);
            auto effect = co_await journal_read_effect_async(c, key, lease->bank_generation(), effect_id);
            auto receipt = Journal::begin(head, effect, lease, effect_id,
                                          exact_claim_amount, prepared_request_digest);
            co_await journal_write_effect_async(c, key, lease->bank_generation(), effect_id, effect);
            co_await journal_write_head_async(c, key, head);
            co_return std::make_pair(std::move(receipt), std::move(head));
        };
        co_return co_await journal_transaction_async(c, key, mutation);
    };
    auto committed = co_await with_conn_async(operation);
    Journal::refresh(lease, committed.second);
    co_return std::move(committed.first);
}

asio::awaitable<void> PostgresCheckpointStore::settle_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
    sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority) {
    co_await settle_managed_budget_effect_async(
        std::move(lease), std::move(effect), std::move(genuine_outcome), std::move(authority),
        CheckpointWriteFence{});
}

asio::awaitable<void> PostgresCheckpointStore::settle_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
    sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority,
    CheckpointWriteFence write_fence) {
    check_opened_in_this_process();
    const auto key = journal_key(lease);
    invoke_pg_before_write(this, key, write_fence);
    auto operation = [&](pg_conn* c) -> asio::awaitable<json> {
        auto mutation = [&]() -> asio::awaitable<json> {
            co_await check_fence_on_conn_async(c, write_fence);
            invoke_pg_write_guard(this, c, key);
            auto head = co_await journal_read_head_async(c, key);
            auto stored = co_await journal_read_effect_async(c, key, lease->bank_generation(),
                                                           effect.effect_id());
            Journal::settle(head, stored, lease, effect, std::move(genuine_outcome), authority);
            co_await journal_write_effect_async(c, key, lease->bank_generation(), effect.effect_id(), stored);
            co_await journal_write_head_async(c, key, head);
            co_return head;
        };
        co_return co_await journal_transaction_async(c, key, mutation);
    };
    const auto head = co_await with_conn_async(operation);
    Journal::refresh(lease, head);
}

asio::awaitable<void> PostgresCheckpointStore::publish_managed_budget_checkpoint_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint) {
    co_await publish_managed_budget_checkpoint_async(
        std::move(lease), std::move(checkpoint), CheckpointWriteFence{});
}

asio::awaitable<void> PostgresCheckpointStore::publish_managed_budget_checkpoint_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint,
    CheckpointWriteFence write_fence) {
    (void)co_await detail::PgDeltaImpl::publish_managed_async_on(
        *this, std::move(lease), std::move(checkpoint), std::move(write_fence),
        nullptr, /*publish=*/false);
}

asio::awaitable<void> PostgresCheckpointStore::release_managed_budget_lease_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease) {
    co_await release_managed_budget_lease_async(std::move(lease), CheckpointWriteFence{});
}

asio::awaitable<void> PostgresCheckpointStore::release_managed_budget_lease_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease,
    CheckpointWriteFence write_fence) {
    check_opened_in_this_process();
    const auto key = journal_key(lease);
    invoke_pg_before_write(this, key, write_fence);
    auto operation = [&](pg_conn* c) -> asio::awaitable<json> {
        auto mutation = [&]() -> asio::awaitable<json> {
            co_await check_fence_on_conn_async(c, write_fence);
            invoke_pg_write_guard(this, c, key);
            auto head = co_await journal_read_head_async(c, key);
            Journal::release(head, lease);
            co_await journal_write_head_async(c, key, head);
            co_return head;
        };
        co_return co_await journal_transaction_async(c, key, mutation);
    };
    const auto head = co_await with_conn_async(operation);
    Journal::refresh(lease, head);
}

asio::awaitable<void> PostgresCheckpointStore::put_writes_async(
    const std::string&  thread_id,
    const std::string&  parent_checkpoint_id,
    const PendingWrite& write) {
    return put_writes_async(thread_id, parent_checkpoint_id, write, CheckpointWriteFence{});
}

asio::awaitable<void> wait_put_write_entry_async(
    std::shared_ptr<PoolWaitState> state,
    PutWriteBatchKey               key,
    std::shared_ptr<PutWriteEntry> entry) {
    co_await asio::async_initiate<decltype(asio::use_awaitable), void(std::error_code)>(
        [state = std::move(state), key = std::move(key), entry = std::move(entry)](
            auto handler) mutable {
            auto ex       = asio::get_associated_executor(handler);
            auto slot     = asio::get_associated_cancellation_slot(handler);
            auto shared_h = std::make_shared<decltype(handler)>(std::move(handler));
            std::function<void(std::error_code)> immediate_cb;
            {
                std::lock_guard lk(state->put_coalescer.mutex);
                if (entry->done || entry->promoted) {
                    immediate_cb = [ex, shared_h](std::error_code ec) mutable {
                        asio::post(ex, [shared_h = std::move(shared_h), ec]() mutable {
                            std::move(*shared_h)(ec);
                        });
                    };
                } else {
                    entry->wake_cb = [ex, shared_h](std::error_code ec) mutable {
                        asio::post(ex, [shared_h = std::move(shared_h), ec]() mutable {
                            std::move(*shared_h)(ec);
                        });
                    };
                    if (slot.is_connected()) {
                        std::weak_ptr<PutWriteEntry> weak = entry;
                        slot.assign([state, key, weak](asio::cancellation_type type) mutable {
                            if (type == asio::cancellation_type::none) return;
                            std::function<void(std::error_code)> cancel_cb;
                            {
                                std::lock_guard lk(state->put_coalescer.mutex);
                                auto            e = weak.lock();
                                if (!e || e->done || e->promoted || e->in_batch || !e->wake_cb) return;
                                e->cancelled = true;
                                auto it      = state->put_coalescer.lanes.find(key);
                                if (it != state->put_coalescer.lanes.end()) {
                                    auto& pending = it->second.pending;
                                    for (auto pit = pending.begin(); pit != pending.end(); ++pit) {
                                        if (pit->get() == e.get()) {
                                            pending.erase(pit);
                                            break;
                                        }
                                    }
                                    if (!it->second.in_flight && pending.empty()) {
                                        state->put_coalescer.lanes.erase(it);
                                    }
                                }
                                cancel_cb = std::exchange(e->wake_cb, nullptr);
                            }
                            if (cancel_cb) cancel_cb(asio::error::operation_aborted);
                        });
                    }
                }
            }
            if (immediate_cb) immediate_cb(std::error_code{});
        },
        asio::use_awaitable);
}

asio::awaitable<void> PostgresCheckpointStore::put_writes_async(
    const std::string&  thread_id,
    const std::string&  parent_checkpoint_id,
    const PendingWrite& write,
    CheckpointWriteFence write_fence) {
    struct Impl {
        static asio::awaitable<void> run(PostgresCheckpointStore* store,
                                         std::string              thread_id,
                                         std::string              parent_checkpoint_id,
                                         PendingWrite             write,
                                         CheckpointWriteFence     write_fence) {
            store->check_opened_in_this_process();
            if (write.native_result) {
                throw std::invalid_argument(
                    "Native pending writes require explicit archive serialization");
            }
            invoke_pg_before_write(store, thread_id, write_fence);
            // Build params outside the coroutine lambda (GCC 13 ICE avoidance).
            std::string       writes_str  = to_jsonb_text(write.writes);
            std::string       command_str = to_jsonb_text(write.command);
            std::string       sends_str   = to_jsonb_text(write.sends);
            const std::string step_str    = std::to_string(write.step);
            const std::string ts_str      = std::to_string(write.timestamp);

            if (has_pg_write_guard(store)) {
                std::vector<std::string> insert_params{
                    thread_id,
                    parent_checkpoint_id,
                    "",  // $3 = seq — filled per-attempt
                    write.task_id,
                    write.task_path,
                    write.node_name,
                    writes_str,
                    command_str,
                    sends_str,
                    step_str,
                    ts_str,
                };
                std::vector<std::string> seq_params{thread_id, parent_checkpoint_id};
                auto                     operation = [&, insert_params, seq_params](
                                     pg_conn* c) mutable -> asio::awaitable<void> {
                    // Async BEGIN/COMMIT — matches sync put_writes's seq+INSERT
                    // transactionality so concurrent puts on the same parent
                    // don't collide.
                    std::exception_ptr error;
                    try {
                        (void)co_await exec_sql_async(c, "BEGIN");
                        co_await check_fence_on_conn_async(store, c, write_fence);
                        invoke_pg_write_guard(store, c, thread_id);
                        auto seq_res = co_await exec_prepared_cached_async(
                            store, c, kSqlPutWriteSeq, seq_params);
                        int next_seq     = col_int(seq_res, 0, 0);
                        insert_params[2] = std::to_string(next_seq);

                        (void)co_await exec_prepared_cached_async(
                            store, c, kSqlPutWriteInsert, insert_params);

                        (void)co_await exec_sql_async(c, "COMMIT");
                        co_return;
                    } catch (const QueryNotDrained&) {
                        throw;
                    } catch (const BrokenConnection&) {
                        throw;
                    } catch (...) {
                        error = std::current_exception();
                    }
                    try {
                        (void)co_await exec_sql_async(c, "ROLLBACK");
                    } catch (...) {
                        throw QueryNotDrained{error, false};
                    }
                    std::rethrow_exception(error);
                };
                co_await store->with_conn_async(operation);
                co_return;
            }

            auto             state = pool_wait_state(store);
            PutWriteBatchKey key{
                std::move(thread_id),
                std::move(parent_checkpoint_id),
                write_fence.active(),
                write_fence.owner_scope,
                write_fence.run_id,
                write_fence.fence,
            };
            auto self_entry         = std::make_shared<PutWriteEntry>();
            self_entry->task_id     = std::move(write.task_id);
            self_entry->task_path   = std::move(write.task_path);
            self_entry->node_name   = std::move(write.node_name);
            self_entry->writes_str  = std::move(writes_str);
            self_entry->command_str = std::move(command_str);
            self_entry->sends_str   = std::move(sends_str);
            self_entry->step        = write.step;
            self_entry->timestamp   = write.timestamp;

            bool become_leader = false;
            {
                std::lock_guard lock(state->put_coalescer.mutex);
                auto&           lane = state->put_coalescer.lanes[key];
                if (!lane.in_flight) {
                    lane.in_flight = true;
                    become_leader  = true;
                } else {
                    lane.pending.push_back(self_entry);
                }
            }

            if (!become_leader) {
                co_await wait_put_write_entry_async(state, key, self_entry);
                std::exception_ptr done_err;
                bool               is_done = false;
                {
                    std::lock_guard lock(state->put_coalescer.mutex);
                    if (self_entry->done) {
                        is_done  = true;
                        done_err = self_entry->error;
                    }
                }
                if (is_done) {
                    if (done_err) std::rethrow_exception(done_err);
                    co_return;
                }
            }

            struct LeaderHandoffGuard {
                std::shared_ptr<PoolWaitState>              state;
                PutWriteBatchKey                            key;
                std::vector<std::shared_ptr<PutWriteEntry>> batch;
                bool                                        finished = false;

                LeaderHandoffGuard(std::shared_ptr<PoolWaitState> s,
                                   PutWriteBatchKey               k,
                                   std::shared_ptr<PutWriteEntry> self)
                    : state(std::move(s)), key(std::move(k)) {
                    batch.push_back(std::move(self));
                }

                void drain_pending(std::size_t max_batch = 64) {
                    std::lock_guard lk(state->put_coalescer.mutex);
                    auto            it = state->put_coalescer.lanes.find(key);
                    if (it == state->put_coalescer.lanes.end()) return;
                    auto& pending = it->second.pending;
                    while (!pending.empty() && batch.size() < max_batch) {
                        auto next = std::move(pending.front());
                        pending.pop_front();
                        if (!next->cancelled) {
                            next->in_batch = true;
                            batch.push_back(std::move(next));
                        }
                    }
                }

                void complete(std::exception_ptr err) {
                    std::vector<std::function<void(std::error_code)>> wakes;
                    {
                        std::lock_guard lk(state->put_coalescer.mutex);
                        wakes.reserve(batch.size() + 1);
                        for (const auto& e : batch) {
                            e->done  = true;
                            e->error = err;
                            if (auto cb = std::exchange(e->wake_cb, nullptr)) {
                                wakes.push_back(std::move(cb));
                            }
                        }
                        handoff_locked(wakes);
                        finished = true;
                    }
                    for (auto& cb : wakes) {
                        cb(std::error_code{});
                    }
                }

                void requeue_followers_and_abort_leader(std::exception_ptr leader_err) {
                    std::vector<std::function<void(std::error_code)>> wakes;
                    {
                        std::lock_guard lk(state->put_coalescer.mutex);
                        if (!batch.empty()) {
                            batch[0]->done  = true;
                            batch[0]->error = leader_err;
                            if (auto cb = std::exchange(batch[0]->wake_cb, nullptr)) {
                                wakes.push_back(std::move(cb));
                            }
                            auto& pending = state->put_coalescer.lanes[key].pending;
                            for (std::size_t i = batch.size(); i-- > 1;) {
                                batch[i]->in_batch = false;
                                if (!batch[i]->cancelled) {
                                    pending.push_front(std::move(batch[i]));
                                }
                            }
                            batch.resize(1);
                        }
                        handoff_locked(wakes);
                        finished = true;
                    }
                    for (auto& cb : wakes) {
                        cb(std::error_code{});
                    }
                }

                ~LeaderHandoffGuard() {
                    if (finished) return;
                    std::exception_ptr fallback_err;
                    try {
                        throw std::runtime_error("put_writes_async: leader aborted");
                    } catch (...) {
                        fallback_err = std::current_exception();
                    }
                    std::vector<std::function<void(std::error_code)>> wakes;
                    {
                        std::lock_guard lk(state->put_coalescer.mutex);
                        for (const auto& e : batch) {
                            if (!e->done) {
                                e->done  = true;
                                e->error = fallback_err;
                                if (auto cb = std::exchange(e->wake_cb, nullptr)) {
                                    wakes.push_back(std::move(cb));
                                }
                            }
                        }
                        handoff_locked(wakes);
                    }
                    for (auto& cb : wakes) {
                        cb(std::error_code{});
                    }
                }

            private:
                void handoff_locked(std::vector<std::function<void(std::error_code)>>& wakes) {
                    auto it = state->put_coalescer.lanes.find(key);
                    if (it == state->put_coalescer.lanes.end()) return;
                    auto& pending = it->second.pending;
                    while (!pending.empty() && pending.front()->cancelled) {
                        pending.pop_front();
                    }
                    if (!pending.empty()) {
                        auto next = std::move(pending.front());
                        pending.pop_front();
                        next->promoted = true;
                        if (auto cb = std::exchange(next->wake_cb, nullptr)) {
                            wakes.push_back(std::move(cb));
                        }
                        return;
                    }
                    it->second.in_flight = false;
                    state->put_coalescer.lanes.erase(it);
                }
            };

            LeaderHandoffGuard guard(state, key, std::move(self_entry));
            if ((co_await asio::this_coro::cancellation_state).cancelled() !=
                asio::cancellation_type::none) {
                const auto aborted =
                    std::make_exception_ptr(asio::system_error(asio::error::operation_aborted));
                guard.complete(aborted);
                std::rethrow_exception(aborted);
            }
            bool               batch_frozen = false;
            auto               shared_sql_in_doubt = std::make_shared<bool>(false);
            std::exception_ptr batch_err;
            try {
                auto operation = [store, key, write_fence, &guard, &batch_frozen,
                                  shared_sql_in_doubt](pg_conn* c) mutable -> asio::awaitable<void> {
                    if (!batch_frozen) {
                        if ((co_await asio::this_coro::cancellation_state).cancelled() !=
                            asio::cancellation_type::none) {
                            throw asio::system_error(asio::error::operation_aborted);
                        }
                        guard.drain_pending(64);
                        batch_frozen = true;
                    }
                    const std::string fence_active_str = key.fence_active ? "true" : "false";
                    const std::string fence_str        = std::to_string(key.fence);

                    if (guard.batch.size() == 1) {
                        const auto&              e = *guard.batch[0];
                        std::vector<std::string> fast_params{
                            key.thread_id,
                            key.parent_checkpoint_id,
                            e.task_id,
                            e.task_path,
                            e.node_name,
                            e.writes_str,
                            e.command_str,
                            e.sends_str,
                            std::to_string(e.step),
                            std::to_string(e.timestamp),
                            fence_active_str,
                            key.owner_scope,
                            key.run_id,
                            fence_str,
                        };
                        auto fast_res = co_await exec_prepared_cached_async(
                            store, c, kSqlPutWriteFast, fast_params);
                        if (!PQgetisnull(fast_res, 0, 0)) {
                            co_return;
                        }
                        if (write_fence.active() && !PQgetisnull(fast_res, 0, 1)) {
                            const std::uint64_t stored = std::stoull(col_text(fast_res, 0, 1));
                            if (stored > write_fence.fence) {
                                throw CheckpointWriteFenceError(CheckpointWriteFenceRefusal{
                                    write_fence.owner_scope, write_fence.run_id, write_fence.fence,
                                    stored});
                            }
                        }
                        co_await exec_put_write_fallback_on_conn_async(
                            store, c, key, write_fence, guard.batch);
                        co_return;
                    }

                    // Shared coalesced batches must not abort other callers if only the
                    // leader's cancellation slot fires; execute batch SQL uncancelled.
                    auto ex = co_await asio::this_coro::executor;
                    co_await asio::co_spawn(
                        ex,
                        exec_shared_put_write_batch_on_conn_async(
                            store, c, key, write_fence, guard.batch, shared_sql_in_doubt),
                        asio::bind_cancellation_slot(asio::cancellation_slot{}, asio::use_awaitable));
                    co_return;
                };
                co_await store->with_conn_async(operation);
            } catch (...) {
                batch_err = std::current_exception();
            }
            if (batch_err && guard.batch.size() > 1 && !*shared_sql_in_doubt &&
                is_operation_aborted(batch_err)) {
                guard.requeue_followers_and_abort_leader(batch_err);
            } else {
                guard.complete(batch_err);
            }
            if (batch_err) {
                std::rethrow_exception(batch_err);
            }
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id, write, std::move(write_fence));
}

asio::awaitable<std::vector<PendingWrite>> PostgresCheckpointStore::get_writes_async(
    const std::string& thread_id, const std::string& parent_checkpoint_id) {
    struct Impl {
        static asio::awaitable<std::vector<PendingWrite>> run(PostgresCheckpointStore* store,
                                                              std::string              thread_id,
                                                              std::string parent_checkpoint_id) {
            store->check_opened_in_this_process();
            std::vector<std::string> params{std::move(thread_id), std::move(parent_checkpoint_id)};
            auto operation = [&, params](pg_conn* c) -> asio::awaitable<std::vector<PendingWrite>> {
                auto res = co_await exec_prepared_cached_async(store, c, kSqlGetWrites, params);
                std::vector<PendingWrite> out;
                int                       n = PQntuples(res);
                out.reserve(n);
                int task_id_col   = col_idx(res, "task_id");
                int task_path_col = col_idx(res, "task_path");
                int node_name_col = col_idx(res, "node_name");
                int writes_col    = col_idx(res, "writes_json");
                int command_col   = col_idx(res, "command_json");
                int sends_col     = col_idx(res, "sends_json");
                int step_col      = col_idx(res, "step");
                int ts_col        = col_idx(res, "timestamp_ms");
                for (int i = 0; i < n; ++i) {
                    PendingWrite pw;
                    pw.task_id   = col_text(res, i, task_id_col);
                    pw.task_path = col_text(res, i, task_path_col);
                    pw.node_name = col_text(res, i, node_name_col);
                    pw.writes    = parse_jsonb_text(col_text(res, i, writes_col));
                    pw.command   = parse_jsonb_text(col_text(res, i, command_col));
                    pw.sends     = parse_jsonb_text(col_text(res, i, sends_col));
                    pw.step      = col_i64(res, i, step_col);
                    pw.timestamp = col_i64(res, i, ts_col);
                    out.push_back(std::move(pw));
                }
                co_return out;
            };
            co_return co_await store->with_conn_async(operation);
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id);
}

asio::awaitable<void> PostgresCheckpointStore::clear_writes_async(
    const std::string& thread_id, const std::string& parent_checkpoint_id) {
    return clear_writes_async(thread_id, parent_checkpoint_id, CheckpointWriteFence{});
}

asio::awaitable<void> PostgresCheckpointStore::clear_writes_async(
    const std::string& thread_id, const std::string& parent_checkpoint_id,
    CheckpointWriteFence write_fence) {
    struct Impl {
        static asio::awaitable<void> run(PostgresCheckpointStore* store,
                                         std::string              thread_id,
                                         std::string              parent_checkpoint_id,
                                         CheckpointWriteFence     write_fence) {
            store->check_opened_in_this_process();
            invoke_pg_before_write(store, thread_id, write_fence);
            std::vector<std::string> fast_params{
                thread_id,
                parent_checkpoint_id,
                write_fence.active() ? "true" : "false",
                write_fence.owner_scope,
                write_fence.run_id,
                std::to_string(write_fence.fence),
            };
            std::vector<std::string> params{thread_id, parent_checkpoint_id};
            auto operation = [&, fast_params, params](pg_conn* c) -> asio::awaitable<void> {
                if (!has_pg_write_guard(store)) {
                    auto fast_res = co_await exec_prepared_cached_async(
                        store, c, kSqlClearWritesFast, fast_params);
                    if (col_text(fast_res, 0, 0) == "t") {
                        co_return;
                    }
                    if (write_fence.active() && !PQgetisnull(fast_res, 0, 1)) {
                        const std::uint64_t stored = std::stoull(col_text(fast_res, 0, 1));
                        if (stored > write_fence.fence) {
                            throw CheckpointWriteFenceError(CheckpointWriteFenceRefusal{
                                write_fence.owner_scope, write_fence.run_id, write_fence.fence,
                                stored});
                        }
                    }
                }
                std::exception_ptr error;
                try {
                    (void)co_await exec_sql_async(c, "BEGIN");
                    co_await check_fence_on_conn_async(store, c, write_fence);
                    invoke_pg_write_guard(store, c, thread_id);
                    (void)co_await exec_prepared_cached_async(
                        store, c, kSqlClearWritesSql, params);
                    (void)co_await exec_sql_async(c, "COMMIT");
                    co_return;
                } catch (const QueryNotDrained&) {
                    throw;
                } catch (const BrokenConnection&) {
                    throw;
                } catch (...) {
                    error = std::current_exception();
                }
                try {
                    (void)co_await exec_sql_async(c, "ROLLBACK");
                } catch (...) {
                    throw QueryNotDrained{error, false};
                }
                std::rethrow_exception(error);
            };
            co_await store->with_conn_async(operation);
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id, std::move(write_fence));
}

// The store does not publish shared-bank forks: the base class's operations, after the check of a child's copy.
asio::awaitable<void> PostgresCheckpointStore::publish_managed_budget_fork_async(Checkpoint authenticated_source,
                                                                                 Checkpoint genuine_shared_bank_fork) {
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<void>();
    return CheckpointStore::publish_managed_budget_fork_async(std::move(authenticated_source),
                                                              std::move(genuine_shared_bank_fork));
}

asio::awaitable<void> PostgresCheckpointStore::publish_managed_budget_fork_async(Checkpoint authenticated_source,
                                                                                 Checkpoint genuine_shared_bank_fork,
                                                                                 CheckpointWriteFence fence) {
    if (opened_in_another_process()) [[unlikely]] return refused_in_another_process<void>();
    return CheckpointStore::publish_managed_budget_fork_async(std::move(authenticated_source),
                                                              std::move(genuine_shared_bank_fork), std::move(fence));
}

namespace detail {

std::pair<std::optional<Checkpoint>, std::uint64_t> PgDeltaImpl::load_latest(
    CheckpointStore& base, const std::string& thread_id) {
    auto& store = static_cast<PostgresCheckpointStore&>(base);
    store.check_opened_in_this_process();
    auto loaded = store.with_conn(
        [&](pg_conn* c) -> std::pair<std::optional<PgLineageEntry>, std::optional<Checkpoint>> {
            auto res = exec_prepared_cached(&store, c, sql_load_latest(), {thread_id});
            if (PQntuples(res) == 0) return {std::nullopt, std::nullopt};
            LoadedShell    ls    = row_to_loaded(res, 0);
            PgLineageEntry entry = lineage_entry_from_loaded_shell(ls);
            Checkpoint     cp    = finish_load(c, std::move(ls), &store);
            return {std::move(entry), std::move(cp)};
        });
    if (!loaded.second) return {std::nullopt, 0};
    std::uint64_t token = 0;
    if (loaded.first && loaded.first->save_seq != 0) {
        token = loaded.first->save_seq;
        publish_pg_lineage(&store, loaded.second->id, std::move(*loaded.first));
    }
    return {std::move(loaded.second), token};
}

std::pair<std::optional<Checkpoint>, std::uint64_t> PgDeltaImpl::load_by_id(
    CheckpointStore& base, const std::string& id) {
    auto& store = static_cast<PostgresCheckpointStore&>(base);
    store.check_opened_in_this_process();
    auto loaded = store.with_conn(
        [&](pg_conn* c) -> std::pair<std::optional<PgLineageEntry>, std::optional<Checkpoint>> {
            auto res = exec_prepared_cached(&store, c, sql_load_by_id(), {id});
            if (PQntuples(res) == 0) return {std::nullopt, std::nullopt};
            LoadedShell    ls    = row_to_loaded(res, 0);
            PgLineageEntry entry = lineage_entry_from_loaded_shell(ls);
            Checkpoint     cp    = finish_load(c, std::move(ls), &store);
            return {std::move(entry), std::move(cp)};
        });
    if (!loaded.second) return {std::nullopt, 0};
    std::uint64_t token = 0;
    if (loaded.first && loaded.first->save_seq != 0) {
        token = loaded.first->save_seq;
        publish_pg_lineage(&store, loaded.second->id, std::move(*loaded.first));
    }
    return {std::move(loaded.second), token};
}

asio::awaitable<std::pair<std::optional<Checkpoint>, std::uint64_t>> PgDeltaImpl::load_latest_async(
    std::shared_ptr<CheckpointStore> base, std::string thread_id) {
    auto  keep      = std::move(base);
    auto& store     = static_cast<PostgresCheckpointStore&>(*keep);
    auto* store_ptr = &store;
    store.check_opened_in_this_process();
    std::vector<std::string> params{std::move(thread_id)};
    using LoadedPair = std::pair<std::optional<PgLineageEntry>, std::optional<Checkpoint>>;
    auto operation   = [store_ptr, params](pg_conn* c) -> asio::awaitable<LoadedPair> {
        auto res = co_await exec_prepared_cached_async(store_ptr, c, sql_load_latest(), params);
        if (PQntuples(res) == 0) co_return LoadedPair{std::nullopt, std::nullopt};
        LoadedShell    ls    = row_to_loaded(res, 0);
        PgLineageEntry entry = lineage_entry_from_loaded_shell(ls);
        Checkpoint     cp    = co_await finish_load_async(c, std::move(ls), store_ptr);
        co_return LoadedPair{std::move(entry), std::move(cp)};
    };
    auto loaded = co_await store.with_conn_async(operation);
    if (!loaded.second) co_return std::pair<std::optional<Checkpoint>, std::uint64_t>{std::nullopt, 0};
    std::uint64_t token = 0;
    if (loaded.first && loaded.first->save_seq != 0) {
        token = loaded.first->save_seq;
        publish_pg_lineage(&store, loaded.second->id, std::move(*loaded.first));
    }
    co_return std::pair<std::optional<Checkpoint>, std::uint64_t>{std::move(loaded.second), token};
}

asio::awaitable<std::pair<std::optional<Checkpoint>, std::uint64_t>> PgDeltaImpl::load_by_id_async(
    std::shared_ptr<CheckpointStore> base, std::string id) {
    auto  keep      = std::move(base);
    auto& store     = static_cast<PostgresCheckpointStore&>(*keep);
    auto* store_ptr = &store;
    store.check_opened_in_this_process();
    std::vector<std::string> params{std::move(id)};
    using LoadedPair = std::pair<std::optional<PgLineageEntry>, std::optional<Checkpoint>>;
    auto operation   = [store_ptr, params](pg_conn* c) -> asio::awaitable<LoadedPair> {
        auto res = co_await exec_prepared_cached_async(store_ptr, c, sql_load_by_id(), params);
        if (PQntuples(res) == 0) co_return LoadedPair{std::nullopt, std::nullopt};
        LoadedShell    ls    = row_to_loaded(res, 0);
        PgLineageEntry entry = lineage_entry_from_loaded_shell(ls);
        Checkpoint     cp    = co_await finish_load_async(c, std::move(ls), store_ptr);
        co_return LoadedPair{std::move(entry), std::move(cp)};
    };
    auto loaded = co_await store.with_conn_async(operation);
    if (!loaded.second) co_return std::pair<std::optional<Checkpoint>, std::uint64_t>{std::nullopt, 0};
    std::uint64_t token = 0;
    if (loaded.first && loaded.first->save_seq != 0) {
        token = loaded.first->save_seq;
        publish_pg_lineage(&store, loaded.second->id, std::move(*loaded.first));
    }
    co_return std::pair<std::optional<Checkpoint>, std::uint64_t>{std::move(loaded.second), token};
}

asio::awaitable<std::optional<CheckpointIdentityMetadata>> PgDeltaImpl::load_metadata_by_id_async(
    std::shared_ptr<CheckpointStore> base, std::string id) {
    auto  keep      = std::move(base);
    auto& store     = static_cast<PostgresCheckpointStore&>(*keep);
    auto* store_ptr = &store;
    store.check_opened_in_this_process();
    std::vector<std::string> params{std::move(id)};
    auto operation = [store_ptr, params](pg_conn* c)
        -> asio::awaitable<std::optional<CheckpointIdentityMetadata>> {
        auto res = co_await exec_prepared_cached_async(store_ptr, c, kSqlLoadMetadataById, params);
        if (PQntuples(res) == 0) co_return std::nullopt;
        co_return CheckpointIdentityMetadata{
            col_text(res, 0, 0),
            col_text(res, 0, 1),
            static_cast<std::uint32_t>(col_int(res, 0, 2)),
        };
    };
    co_return co_await store.with_conn_async(operation);
}

std::optional<CheckpointIdentityMetadata> PgDeltaImpl::peek_saved_metadata(
    CheckpointStore& base, const std::string& id, const std::string& expected_thread_id) {
    auto& store = static_cast<PostgresCheckpointStore&>(base);
    store.check_opened_in_this_process();
    auto            state = pool_wait_state(&store);
    std::lock_guard lock(state->delta_mutex);
    const auto      it = state->delta_by_id.find(id);
    if (it == state->delta_by_id.end() || !it->second.saved_in_process ||
        it->second.thread_id != expected_thread_id || it->second.schema_version == 0) {
        return std::nullopt;
    }
    return CheckpointIdentityMetadata{it->second.thread_id, id, it->second.schema_version};
}

void PgDeltaImpl::note_fresh_unmanaged_thread(
    CheckpointStore& base, const std::string& thread_id) {
    auto& store = static_cast<PostgresCheckpointStore&>(base);
    store.check_opened_in_this_process();
    note_pg_fresh_unmanaged_thread(&store, thread_id);
}

std::uint64_t PgDeltaImpl::save_sync(
    PostgresCheckpointStore& store,
    const Checkpoint& cp,
    const CheckpointWriteFence& write_fence,
    const CheckpointSaveDelta* delta,
    bool publish) {
    store.check_opened_in_this_process();
    invoke_pg_before_write(&store, cp.thread_id, write_fence);
    std::optional<PgLineageEntry> parent_entry;
    if (delta != nullptr && delta->parent_token != 0 && !delta->inherited_channels.empty() &&
        cp.parent_id == delta->parent_id) {
        parent_entry = lookup_pg_lineage(&store, delta->parent_id, cp.thread_id, delta->parent_token);
    }
    auto prepared = build_pg_save_params_impl(
        cp, delta, parent_entry ? &*parent_entry : nullptr);
    const std::uint64_t save_seq = store.with_conn([&](pg_conn* c) {
        if (write_fence.active() && !has_pg_write_guard(&store)) {
            std::vector<std::string> fenced_params = prepared.params;
            fenced_params.push_back(write_fence.owner_scope);
            fenced_params.push_back(write_fence.run_id);
            fenced_params.push_back(std::to_string(write_fence.fence));
            auto res = exec_prepared_cached(
                &store, c, prepared.is_delta ? kSqlSaveDeltaFenced : kSqlSaveAllFenced,
                fenced_params);
            if (PQntuples(res) == 0) throw_lost_checkpoint(cp);
            std::string status = col_text(res, 0, col_idx(res, "status"));
            if (status == "stale") {
                evict_pg_lineage_id(&store, prepared.params.at(16));
                auto full         = build_pg_save_params_impl(cp, nullptr, nullptr);
                prepared.is_delta = false;
                prepared.params   = std::move(full.params);
                prepared.channels = std::move(full.channels);
                std::vector<std::string> full_fenced = prepared.params;
                full_fenced.push_back(write_fence.owner_scope);
                full_fenced.push_back(write_fence.run_id);
                full_fenced.push_back(std::to_string(write_fence.fence));
                res = exec_prepared_cached(&store, c, kSqlSaveAllFenced, full_fenced);
                if (PQntuples(res) == 0) throw_lost_checkpoint(cp);
                status = col_text(res, 0, col_idx(res, "status"));
            }
            if (status == "ok") {
                return extract_pg_save_seq(res, 0);
            }
            if (status == "fence") {
                const int sf_col = col_idx(res, "stored_fence");
                if (!PQgetisnull(res, 0, sf_col)) {
                    const std::uint64_t stored = std::stoull(col_text(res, 0, sf_col));
                    if (stored > write_fence.fence) {
                        throw CheckpointWriteFenceError(CheckpointWriteFenceRefusal{
                            write_fence.owner_scope, write_fence.run_id, write_fence.fence, stored});
                    }
                }
                return journal_transaction(
                    c, cp.thread_id,
                    [&] {
                        check_fence_on_conn(&store, c, write_fence);
                        invoke_pg_write_guard(&store, c, cp.thread_id);
                        return save_checkpoint_row_delta(&store, c, cp, prepared);
                    },
                    &store);
            }
            auto variant_params = save_with_variants_params(
                cp, prepared.params, res, &prepared.inherited_variants, &prepared.channels);
            return journal_transaction(
                c, cp.thread_id,
                [&] {
                    check_fence_on_conn(&store, c, write_fence);
                    invoke_pg_write_guard(&store, c, cp.thread_id);
                    auto stored =
                        exec_prepared_cached(&store, c, kSqlSaveWithVariants, variant_params);
                    if (PQntuples(stored) != 1) throw_lost_checkpoint(cp);
                    return extract_pg_save_seq(stored, 0);
                },
                &store);
        }
        return journal_transaction(
            c, cp.thread_id,
            [&] {
                check_fence_on_conn(&store, c, write_fence);
                invoke_pg_write_guard(&store, c, cp.thread_id);
                return save_checkpoint_row_delta(&store, c, cp, prepared);
            },
            &store);
    });
    if (publish) {
        PgLineageEntry entry;
        entry.thread_id        = cp.thread_id;
        entry.save_seq         = save_seq;
        entry.channels         = std::move(prepared.channels);
        entry.schema_version   = cp.schema_version;
        entry.saved_in_process = true;
        publish_pg_lineage(&store, cp.id, std::move(entry));
        return save_seq;
    }
    evict_pg_lineage_id(&store, cp.id);
    return 0;
}

asio::awaitable<std::uint64_t> PgDeltaImpl::save_async_on(
    PostgresCheckpointStore& store,
    Checkpoint cp,
    CheckpointWriteFence write_fence,
    std::shared_ptr<const CheckpointSaveDelta> delta,
    bool publish) {
    store.check_opened_in_this_process();
    invoke_pg_before_write(&store, cp.thread_id, write_fence);
    std::optional<PgLineageEntry> parent_entry;
    if (delta && delta->parent_token != 0 && !delta->inherited_channels.empty() &&
        cp.parent_id == delta->parent_id) {
        parent_entry = lookup_pg_lineage(&store, delta->parent_id, cp.thread_id, delta->parent_token);
    }
    auto prepared = build_pg_save_params_impl(
        cp, delta.get(), parent_entry ? &*parent_entry : nullptr);
    auto operation = [&](pg_conn* c) -> asio::awaitable<std::uint64_t> {
        if (write_fence.active() && !has_pg_write_guard(&store)) {
            std::vector<std::string> fenced_params = prepared.params;
            fenced_params.push_back(write_fence.owner_scope);
            fenced_params.push_back(write_fence.run_id);
            fenced_params.push_back(std::to_string(write_fence.fence));
            auto res = co_await exec_prepared_cached_async(
                &store, c, prepared.is_delta ? kSqlSaveDeltaFenced : kSqlSaveAllFenced,
                fenced_params);
            if (PQntuples(res) == 0) throw_lost_checkpoint(cp);
            std::string status = col_text(res, 0, col_idx(res, "status"));
            if (status == "stale") {
                evict_pg_lineage_id(&store, prepared.params.at(16));
                auto full         = build_pg_save_params_impl(cp, nullptr, nullptr);
                prepared.is_delta = false;
                prepared.params   = std::move(full.params);
                prepared.channels = std::move(full.channels);
                std::vector<std::string> full_fenced = prepared.params;
                full_fenced.push_back(write_fence.owner_scope);
                full_fenced.push_back(write_fence.run_id);
                full_fenced.push_back(std::to_string(write_fence.fence));
                res = co_await exec_prepared_cached_async(&store, c, kSqlSaveAllFenced, full_fenced);
                if (PQntuples(res) == 0) throw_lost_checkpoint(cp);
                status = col_text(res, 0, col_idx(res, "status"));
            }
            if (status == "ok") {
                co_return extract_pg_save_seq(res, 0);
            }
            if (status == "fence") {
                const int sf_col = col_idx(res, "stored_fence");
                if (!PQgetisnull(res, 0, sf_col)) {
                    const std::uint64_t stored = std::stoull(col_text(res, 0, sf_col));
                    if (stored > write_fence.fence) {
                        throw CheckpointWriteFenceError(CheckpointWriteFenceRefusal{
                            write_fence.owner_scope, write_fence.run_id, write_fence.fence, stored});
                    }
                }
                auto fallback = [&]() -> asio::awaitable<std::uint64_t> {
                    co_await check_fence_on_conn_async(&store, c, write_fence);
                    invoke_pg_write_guard(&store, c, cp.thread_id);
                    co_return co_await save_checkpoint_row_delta_async(&store, c, cp, prepared);
                };
                co_return co_await journal_transaction_async(c, cp.thread_id, fallback, &store);
            }
            auto variant_params = save_with_variants_params(
                cp, prepared.params, res, &prepared.inherited_variants, &prepared.channels);
            auto diff_mutation = [&]() -> asio::awaitable<std::uint64_t> {
                co_await check_fence_on_conn_async(&store, c, write_fence);
                invoke_pg_write_guard(&store, c, cp.thread_id);
                auto stored = co_await exec_prepared_cached_async(
                    &store, c, kSqlSaveWithVariants, variant_params);
                if (PQntuples(stored) != 1) throw_lost_checkpoint(cp);
                co_return extract_pg_save_seq(stored, 0);
            };
            co_return co_await journal_transaction_async(c, cp.thread_id, diff_mutation, &store);
        }
        auto mutation = [&]() -> asio::awaitable<std::uint64_t> {
            co_await check_fence_on_conn_async(&store, c, write_fence);
            invoke_pg_write_guard(&store, c, cp.thread_id);
            co_return co_await save_checkpoint_row_delta_async(&store, c, cp, prepared);
        };
        co_return co_await journal_transaction_async(c, cp.thread_id, mutation, &store);
    };
    const std::uint64_t save_seq = co_await store.with_conn_async(operation);
    if (publish) {
        PgLineageEntry entry;
        entry.thread_id        = cp.thread_id;
        entry.save_seq         = save_seq;
        entry.channels         = std::move(prepared.channels);
        entry.schema_version   = cp.schema_version;
        entry.saved_in_process = true;
        publish_pg_lineage(&store, cp.id, std::move(entry));
        co_return save_seq;
    }
    evict_pg_lineage_id(&store, cp.id);
    co_return 0;
}

std::uint64_t PgDeltaImpl::publish_managed_sync(
    PostgresCheckpointStore& store,
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const Checkpoint& checkpoint,
    const CheckpointWriteFence& write_fence,
    const CheckpointSaveDelta* delta,
    bool publish) {
    store.check_opened_in_this_process();
    const auto key = journal_key(lease);
    invoke_pg_before_write(&store, key, write_fence);
    std::optional<PgLineageEntry> parent_entry;
    if (delta != nullptr && delta->parent_token != 0 && !delta->inherited_channels.empty() &&
        checkpoint.parent_id == delta->parent_id) {
        parent_entry = lookup_pg_lineage(
            &store, delta->parent_id, checkpoint.thread_id, delta->parent_token);
    }
    auto prepared = build_pg_save_params_impl(
        checkpoint, delta, parent_entry ? &*parent_entry : nullptr);
    const auto commitment = managed_budget_checkpoint_commitment(checkpoint);
    auto committed        = store.with_conn([&](pg_conn* c) {
        return journal_transaction(c, key, [&] {
            check_fence_on_conn(c, write_fence);
            invoke_pg_write_guard(&store, c, checkpoint.thread_id);
            auto candidate = journal_row(exec_params(c, kSqlJournalHead, {key}));
            journal_check_source(c, key, lease->head_checkpoint_id(), lease->head_commitment());
            Journal::publish(candidate, lease, checkpoint);
            const std::uint64_t save_seq = save_checkpoint_row_delta(&store, c, checkpoint, prepared);
            journal_check_source(c, key, checkpoint.id, commitment);
            journal_write_head(c, key, candidate);
            return std::pair<json, std::uint64_t>{std::move(candidate), save_seq};
        });
    });
    if (publish) {
        PgLineageEntry entry;
        entry.thread_id        = checkpoint.thread_id;
        entry.save_seq         = committed.second;
        entry.channels         = std::move(prepared.channels);
        entry.schema_version   = checkpoint.schema_version;
        entry.saved_in_process = true;
        publish_pg_lineage(&store, checkpoint.id, std::move(entry));
    } else {
        evict_pg_lineage_id(&store, checkpoint.id);
    }
    Journal::refresh(lease, committed.first);
    return publish ? committed.second : 0;
}

asio::awaitable<std::uint64_t> PgDeltaImpl::publish_managed_async_on(
    PostgresCheckpointStore& store,
    std::shared_ptr<OwnedManagedBudgetLease> lease,
    Checkpoint checkpoint,
    CheckpointWriteFence write_fence,
    std::shared_ptr<const CheckpointSaveDelta> delta,
    bool publish) {
    store.check_opened_in_this_process();
    const auto key = journal_key(lease);
    invoke_pg_before_write(&store, key, write_fence);
    std::optional<PgLineageEntry> parent_entry;
    if (delta && delta->parent_token != 0 && !delta->inherited_channels.empty() &&
        checkpoint.parent_id == delta->parent_id) {
        parent_entry = lookup_pg_lineage(
            &store, delta->parent_id, checkpoint.thread_id, delta->parent_token);
    }
    auto prepared = build_pg_save_params_impl(
        checkpoint, delta.get(), parent_entry ? &*parent_entry : nullptr);
    const auto commitment = managed_budget_checkpoint_commitment(checkpoint);
    auto operation        = [&](pg_conn* c) -> asio::awaitable<std::pair<json, std::uint64_t>> {
        auto mutation = [&]() -> asio::awaitable<std::pair<json, std::uint64_t>> {
            co_await check_fence_on_conn_async(c, write_fence);
            invoke_pg_write_guard(&store, c, checkpoint.thread_id);
            auto head                      = co_await journal_read_head_async(c, key);
            const auto source_id           = lease->head_checkpoint_id();
            const auto source_commitment   = lease->head_commitment();
            co_await journal_check_source_async(c, key, source_id, source_commitment);
            Journal::publish(head, lease, checkpoint);
            const std::uint64_t save_seq =
                co_await save_checkpoint_row_delta_async(&store, c, checkpoint, prepared);
            co_await journal_check_source_async(c, key, checkpoint.id, commitment);
            co_await journal_write_head_async(c, key, head);
            co_return std::pair<json, std::uint64_t>{std::move(head), save_seq};
        };
        co_return co_await journal_transaction_async(c, key, mutation);
    };
    const auto committed = co_await store.with_conn_async(operation);
    if (publish) {
        PgLineageEntry entry;
        entry.thread_id        = checkpoint.thread_id;
        entry.save_seq         = committed.second;
        entry.channels         = std::move(prepared.channels);
        entry.schema_version   = checkpoint.schema_version;
        entry.saved_in_process = true;
        publish_pg_lineage(&store, checkpoint.id, std::move(entry));
    } else {
        evict_pg_lineage_id(&store, checkpoint.id);
    }
    Journal::refresh(lease, committed.first);
    co_return publish ? committed.second : 0;
}

std::uint64_t PgDeltaImpl::save_op(
    CheckpointStore& store,
    const Checkpoint& cp,
    const CheckpointWriteFence& fence,
    const CheckpointSaveDelta* delta) {
    return save_sync(static_cast<PostgresCheckpointStore&>(store), cp, fence, delta, /*publish=*/true);
}

asio::awaitable<std::uint64_t> PgDeltaImpl::save_op_async(
    std::shared_ptr<CheckpointStore> store,
    Checkpoint cp,
    CheckpointWriteFence fence,
    std::shared_ptr<const CheckpointSaveDelta> delta) {
    auto keep = std::move(store);
    co_return co_await save_async_on(
        static_cast<PostgresCheckpointStore&>(*keep),
        std::move(cp), std::move(fence), std::move(delta), /*publish=*/true);
}

std::uint64_t PgDeltaImpl::publish_managed_op(
    CheckpointStore& store,
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const Checkpoint& cp,
    const CheckpointWriteFence& fence,
    const CheckpointSaveDelta* delta) {
    return publish_managed_sync(
        static_cast<PostgresCheckpointStore&>(store), lease, cp, fence, delta, /*publish=*/true);
}

asio::awaitable<std::uint64_t> PgDeltaImpl::publish_managed_op_async(
    std::shared_ptr<CheckpointStore> store,
    std::shared_ptr<OwnedManagedBudgetLease> lease,
    Checkpoint cp,
    CheckpointWriteFence fence,
    std::shared_ptr<const CheckpointSaveDelta> delta) {
    auto keep = std::move(store);
    co_return co_await publish_managed_async_on(
        static_cast<PostgresCheckpointStore&>(*keep),
        std::move(lease), std::move(cp), std::move(fence), std::move(delta), /*publish=*/true);
}

namespace {

const CheckpointDeltaOps kPgDeltaOps{
    &PgDeltaImpl::load_latest,
    &PgDeltaImpl::load_by_id,
    &PgDeltaImpl::load_latest_async,
    &PgDeltaImpl::load_by_id_async,
    &PgDeltaImpl::save_op,
    &PgDeltaImpl::save_op_async,
    nullptr,
    nullptr,
    &PgDeltaImpl::publish_managed_op,
    &PgDeltaImpl::publish_managed_op_async,
    &PgDeltaImpl::load_metadata_by_id_async,
    &PgDeltaImpl::peek_saved_metadata,
    &PgDeltaImpl::note_fresh_unmanaged_thread,
};

}  // namespace

void ensure_pg_delta_ops_registered() noexcept {
    CheckpointDeltaAccess::register_store_ops(typeid(PostgresCheckpointStore), &kPgDeltaOps);
}

}  // namespace detail

}  // namespace neograph::graph

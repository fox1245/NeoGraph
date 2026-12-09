// Track 7 [7.O-R6] scaling benchmark: 10,000+ concurrent heterogeneous subagent runs,
// growing step history, dynamic self-reprogramming (compile + admit + live replace),
// deep multi-level trees, parked cold wakes, and low-RAM retention measurement.
//
// Emits one JSON record on stdout:
//   R6_RESULT {...}
//
// Exit codes: 0 all checks passed, 1 verification failure, 2 invalid arguments/environment.

#include <neograph/graph/checkpoint.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/node.h>
#include <neograph/neograph.h>
#include <neograph/program/program.h>
#include <neograph/program/replacement.h>
#include <neograph/program/store.h>
#include <neograph/program/transition_store.h>

#ifdef NEOGRAPH_R6_SQLITE
#include <neograph/graph/sqlite_checkpoint.h>
#include <neograph/program/sqlite_store.h>
#include <neograph/program/sqlite_transition_store.h>
#include <sqlite3.h>
#endif

#ifdef NEOGRAPH_R6_POSTGRES
#include <libpq-fe.h>
#include <neograph/graph/postgres_checkpoint.h>
#include <neograph/program/postgres_store.h>
#include <neograph/program/postgres_transition_store.h>
#endif

#include <asio/any_io_executor.hpp>
#include <asio/async_result.hpp>
#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/dispatch.hpp>
#include <asio/post.hpp>
#include <asio/this_coro.hpp>
#include <asio/thread_pool.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace {

using neograph::json;
using namespace neograph::graph;
using namespace neograph::program;
using Clock = std::chrono::steady_clock;

constexpr const char* kOwner         = "r6-scale-bench";
constexpr const char* kCompilerBuild = "r6-scale-bench/v1";
constexpr std::chrono::milliseconds kCoreStoreBusyTimeout{5000};

struct Options {
    std::string   mode              = "pool";    // pool | tree | parked
    std::string   store             = "memory";  // memory | sqlite | postgres
    std::string   program_store     = "memory";  // memory | sqlite | postgres
    bool          program_store_set = false;
    std::int64_t  write_format      = 0;  // 0 = store default (3 on integ), or 2 / 3
    std::size_t   runs              = 100;
    std::uint32_t depth             = 2;
    std::uint32_t width             = 4;
    std::size_t   max_in_flight     = 64;
    std::uint32_t threads           = 4;
    std::uint32_t distinct_programs = 16;
    std::uint32_t history_steps     = 4;
    std::uint64_t context_bytes     = 0;
    std::uint32_t reprogram_pct     = 0;
    std::size_t   wake_sample       = 50;
    std::string   data_dir;
    std::string   postgres_url_env  = "NEOGRAPH_R6_POSTGRES_URL";
    bool          cleanup           = true;
};

[[noreturn]] void refuse(const std::string& message) {
    throw std::invalid_argument(message);
}

std::uint64_t parse_u64(const std::string& flag, const std::string& value) {
    if (value.empty()) refuse("option " + flag + " needs a non-negative integer");
    std::uint64_t out = 0;
    const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), out);
    if (ec != std::errc{} || end != value.data() + value.size())
        refuse("option " + flag + " needs a non-negative integer, got '" + value + "'");
    return out;
}

std::uint32_t parse_u32(const std::string& flag, const std::string& value) {
    const auto v = parse_u64(flag, value);
    if (v > 0xffffffffULL) refuse("option " + flag + " exceeds 32-bit range");
    return static_cast<std::uint32_t>(v);
}

std::uint64_t checked_add_u64(std::uint64_t a, std::uint64_t b, const char* what) {
    if (a > std::numeric_limits<std::uint64_t>::max() - b)
        refuse(std::string(what) + " exceeds uint64_t range");
    return a + b;
}

std::uint64_t checked_mul_u64(std::uint64_t a, std::uint64_t b, const char* what) {
    if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a)
        refuse(std::string(what) + " exceeds uint64_t range");
    return a * b;
}

void print_usage(std::ostream& out) {
    out << "usage: bench_refcas_r6_scale [options]\n"
           "  --mode M              pool|tree|parked (default pool)\n"
           "  --store S             memory|sqlite|postgres (default memory)\n"
           "  --program-store S     memory|sqlite|postgres (default memory; matches --store in parked)\n"
           "  --write-format N      0|2|3 (default 0, store default)\n"
           "  --runs N              runs for pool/parked modes (default 100)\n"
           "  --depth D             tree depth >= 1 (default 2)\n"
           "  --width W             tree branching factor >= 1 (default 4)\n"
           "  --max-in-flight K     0 = uncapped, or max concurrent runs/children (default 64)\n"
           "  --threads T           scheduler and worker threads >= 1 (default 4)\n"
           "  --distinct-programs M heterogeneous compiled topologies >= 1 (default 16)\n"
           "  --history-steps S     durable steps per run >= 1 (default 4)\n"
           "  --context-bytes B     shared context bytes attached to runs (default 0)\n"
           "  --reprogram-pct P     percentage (0..100) dynamically compiled + replaced (default 0)\n"
           "  --wake-sample W       sampled parked runs woken after cold reopen (default 50)\n"
           "  --data-dir DIR        SQLite directory (required when SQLite store is selected)\n"
           "  --postgres-url-env E  env var with PG URL (default NEOGRAPH_R6_POSTGRES_URL)\n"
           "  --cleanup 0|1         delete temporary SQLite data dir on exit (default 1)\n";
}

Options parse_options(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        if (flag == "--help" || flag == "-h") {
            print_usage(std::cout);
            std::exit(0);
        }
        if (++i >= argc) refuse("option requires a value: " + flag);
        const std::string val = argv[i];
        if (flag == "--mode") o.mode = val;
        else if (flag == "--store") o.store = val;
        else if (flag == "--program-store") {
            o.program_store     = val;
            o.program_store_set = true;
        } else if (flag == "--write-format") o.write_format = static_cast<std::int64_t>(parse_u64(flag, val));
        else if (flag == "--runs") o.runs = static_cast<std::size_t>(parse_u64(flag, val));
        else if (flag == "--depth") o.depth = parse_u32(flag, val);
        else if (flag == "--width") o.width = parse_u32(flag, val);
        else if (flag == "--max-in-flight") o.max_in_flight = static_cast<std::size_t>(parse_u64(flag, val));
        else if (flag == "--threads") o.threads = parse_u32(flag, val);
        else if (flag == "--distinct-programs") o.distinct_programs = parse_u32(flag, val);
        else if (flag == "--history-steps") o.history_steps = parse_u32(flag, val);
        else if (flag == "--context-bytes") o.context_bytes = parse_u64(flag, val);
        else if (flag == "--reprogram-pct") o.reprogram_pct = parse_u32(flag, val);
        else if (flag == "--wake-sample") o.wake_sample = static_cast<std::size_t>(parse_u64(flag, val));
        else if (flag == "--data-dir") o.data_dir = val;
        else if (flag == "--postgres-url-env") o.postgres_url_env = val;
        else if (flag == "--cleanup") o.cleanup = parse_u64(flag, val) != 0;
        else refuse("unknown option: " + flag);
    }

    if (o.mode != "pool" && o.mode != "tree" && o.mode != "parked")
        refuse("--mode must be pool, tree or parked");
    if (o.store != "memory" && o.store != "sqlite" && o.store != "postgres")
        refuse("--store must be memory, sqlite or postgres");
    if (!o.program_store_set && o.mode == "parked" && o.store != "memory") {
        o.program_store = o.store;
    }
    if (o.program_store != "memory" && o.program_store != "sqlite" && o.program_store != "postgres")
        refuse("--program-store must be memory, sqlite or postgres");
    if (o.write_format != 0 && o.write_format != 2 && o.write_format != 3)
        refuse("--write-format must be 0, 2 or 3");
    if (o.threads == 0) refuse("--threads must be >= 1");
    if (o.distinct_programs == 0) refuse("--distinct-programs must be >= 1");
    if (o.history_steps == 0) refuse("--history-steps must be >= 1");
    if (o.reprogram_pct > 100) refuse("--reprogram-pct must be 0..100");
    if (o.mode == "pool" || o.mode == "parked") {
        if (o.runs == 0) refuse("--runs must be >= 1");
    } else {
        if (o.depth == 0 || o.width == 0) refuse("--depth and --width must be >= 1 for --mode tree");
        if (o.depth > MAX_SUPPORTED_CHILD_DEPTH)
            refuse("--depth exceeds MAX_SUPPORTED_CHILD_DEPTH");
    }
    if ((o.store == "sqlite" || o.program_store == "sqlite") && o.data_dir.empty())
        refuse("SQLite stores require --data-dir");
    if (o.mode == "parked" && o.store != "memory" && o.program_store == "memory")
        refuse("--mode parked with durable --store requires durable --program-store");
    if (o.reprogram_pct > 0 && o.mode != "pool")
        refuse("--reprogram-pct is only supported in --mode pool");
#ifndef NEOGRAPH_R6_SQLITE
    if (o.store == "sqlite" || o.program_store == "sqlite")
        refuse("this binary was built without SQLite support");
#endif
#ifndef NEOGRAPH_R6_POSTGRES
    if (o.store == "postgres" || o.program_store == "postgres")
        refuse("this binary was built without PostgreSQL support");
#endif
    return o;
}

std::int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

struct MemoryStats {
    std::uint64_t rss_kb      = 0;
    std::uint64_t peak_rss_kb = 0;
    std::uint64_t heap_in_use_kb = 0;
};

MemoryStats read_memory_stats() {
    MemoryStats s;
#if defined(__linux__)
    std::ifstream in("/proc/self/status");
    std::string   key;
    while (in >> key) {
        if (key == "VmRSS:") {
            in >> s.rss_kb;
        } else if (key == "VmHWM:") {
            in >> s.peak_rss_kb;
        }
        in.ignore(4096, '\n');
    }
#endif
#if defined(__GLIBC__)
    const auto mi  = ::mallinfo2();
    s.heap_in_use_kb = static_cast<std::uint64_t>(mi.uordblks + mi.hblkhd) / 1024ULL;
#endif
    return s;
}

void trim_allocator() {
#if defined(__GLIBC__)
    ::malloc_trim(0);
#endif
}

double percentile_ms(std::vector<double> samples, double p) {
    if (samples.empty()) return 0.0;
    std::sort(samples.begin(), samples.end());
    const double idx = p * static_cast<double>(samples.size() - 1);
    const auto   lo  = static_cast<std::size_t>(std::floor(idx));
    const auto   hi  = static_cast<std::size_t>(std::ceil(idx));
    const double frac = idx - static_cast<double>(lo);
    return samples[lo] * (1.0 - frac) + samples[hi] * frac;
}

std::string digest_char(char c) {
    return "sha256:" + std::string(64, c);
}

// Deterministic shared context history (~`bytes` bytes). Built once so identical
// subtrees share immutable JSON structure in memory and RefCAS stores.
json make_context_payload(std::uint64_t bytes) {
    if (bytes == 0) return json::array();
    static const std::vector<std::string> words{
        "plan",   "tool",  "result", "file",   "search", "answer", "step",   "context",
        "model",  "token", "budget", "child",  "branch", "merge",  "review", "patch",
        "test",   "cache", "index",  "query",  "node",   "graph",  "state",  "write",
        "read",   "check", "retry",  "commit", "digest", "object", "ref",    "thread"};
    json          out   = json::array();
    std::uint64_t x     = 88172645463325252ULL;
    std::uint64_t total = 0;
    for (unsigned i = 0; total < bytes; ++i) {
        std::string text;
        while (text.size() < 512) {
            x = x * 6364136223846793005ULL + 1442695040888963407ULL;
            text += words[(x >> 33) % words.size()];
            text += ' ';
        }
        out.push_back(json{{"role", (i % 2) ? "assistant" : "user"}, {"content", std::move(text)}});
        total += 540;
    }
    return out;
}

class R6WorkNode final : public GraphNode {
public:
    explicit R6WorkNode(std::string name) : name_(std::move(name)) {}
    asio::awaitable<NodeOutput> run(NodeInput input) override {
        const std::string   path = input.state.get("path").get<std::string>();
        const std::uint64_t step = input.state.get("step").get<std::uint64_t>();
        NodeOutput          out;
        out.writes.push_back(ChannelWrite{"value", "ok:" + path});
        out.writes.push_back(ChannelWrite{"history", path + "#" + name_ + ":" + std::to_string(step)});
        co_return out;
    }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

ExecutableManifest make_manifest(ExecutableKind kind, std::string name, char id) {
    ExecutableManifest m{{kind, std::move(name), "1.0.0", digest_char(id)},
                         EffectMode::Brokered,
                         "attestation:r6-scale-bench",
                         {},
                         {},
                         {}};
    m.execution_guarantee = ExecutionGuarantee::Unmanaged;
    return m;
}

RegistrySnapshot make_registry() {
    RegistrySnapshotBuilder b;
    b.add_node(
        make_manifest(ExecutableKind::Node, "r6-work", 'a'),
        [](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<R6WorkNode>(name);
        },
        json{{"type", "object"}},
        json{{"reads", json::array({"path", "step", "ctx"})},
             {"writes", json::array({"value", "history"})}});
    b.add_reducer(make_manifest(ExecutableKind::Reducer, "r6-overwrite", 'b'),
                  [](const json&, const json& incoming) { return json(incoming); });
    b.add_reducer(make_manifest(ExecutableKind::Reducer, "r6-append", 'c'),
                  [](const json& current, const json& incoming) {
                      json merged = current.is_array() ? current : json::array();
                      if (incoming.is_array()) {
                          for (const auto& item : incoming) merged.push_back(item);
                      } else {
                          merged.push_back(incoming);
                      }
                      return merged;
                  });
    return std::move(b).build();
}

AdmissionProfile make_profile(const RegistrySnapshot& reg) {
    AdmissionProfileBuilder b;
    b.id("r6-scale-profile")
        .semantic_version("1.0.0")
        .registry(reg)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(PROGRAM_SCHEMA_VERSION_V4)
        .minimum_execution_guarantee(ExecutionGuarantee::Unmanaged)
        .allow_source_kind(SourceKind::JavaScript)
        .allow_effect_mode(EffectMode::Brokered);
    for (const auto& id : reg.identities()) b.allow_executable(id);
    return std::move(b).build();
}

BudgetLimits limits_of(const RunBudget& b) {
    BudgetLimits l;
    l.wall_time_ms           = b.wall_time_ms;
    l.model_tokens           = b.model_tokens;
    l.monetary_microunits    = b.monetary_microunits;
    l.max_concurrency        = b.max_concurrency;
    l.max_program_operations = b.max_program_operations;
    l.max_core_steps         = b.max_core_steps;
    l.max_dynamic_compiles   = static_cast<std::uint32_t>(b.max_dynamic_compiles);
    l.max_child_depth        = b.max_child_depth;
    l.max_total_children     = b.max_total_children;
    return l;
}

PolicySnapshot make_policy(const AdmissionProfile& profile, const BudgetLimits& ceiling) {
    PolicySnapshotBuilder b;
    b.id("r6-scale-policy")
        .semantic_version("1.0.0")
        .owner_scope(kOwner)
        .admission_profile(profile)
        .budget_ceiling(ceiling)
        .minimum_execution_guarantee(ExecutionGuarantee::Unmanaged);
    return std::move(b).build();
}

ProgramCompilerConfig make_compiler_config() {
    ProgramCompilerConfig cfg;
    cfg.compiler_build_id                      = kCompilerBuild;
    cfg.javascript.max_interrupt_polls         = 200'000'000u;
    cfg.javascript.max_wall_time_ms            = 600'000u;
    cfg.javascript.max_generated_document_bytes = 64u * 1024u * 1024u;
    cfg.javascript.memory_limit_bytes          = 64u * 1024u * 1024u;
    return cfg;
}

// ---------------------------------------------------------------------------------------------------------------------
// Persistent Store Ownership & Storage Telemetry
// ---------------------------------------------------------------------------------------------------------------------

struct Stores {
    std::shared_ptr<ProgramStore>           programs;
    std::shared_ptr<CheckpointStore>        checkpoints;
    std::shared_ptr<ProgramTransitionStore> transitions;
#ifdef NEOGRAPH_R6_SQLITE
    std::shared_ptr<SQLiteProgramTransitionStore> sqlite;
    std::shared_ptr<SqliteCheckpointStore>        sqlite_core;
#endif
    std::filesystem::path directory;
    std::filesystem::path database;
    std::filesystem::path core_database;
    std::filesystem::path catalog_database;
};

#ifdef NEOGRAPH_R6_POSTGRES
std::string resolve_postgres_url(const Options& o) {
    const char* raw = std::getenv(o.postgres_url_env.c_str());
    if (raw == nullptr || *raw == '\0')
        refuse("environment variable " + o.postgres_url_env + " is not set");
    return raw;
}
#endif

std::filesystem::path prepare_sqlite_run_dir(const Options& o) {
    std::filesystem::create_directories(o.data_dir);
    const std::string leaf = o.mode + "-" + o.store + "-ps-" + o.program_store + "-wf" +
                             std::to_string(o.write_format) + "-n" + std::to_string(o.runs) +
                             "-d" + std::to_string(o.depth) + "-w" + std::to_string(o.width) +
                             "-k" + std::to_string(o.max_in_flight) + "-t" + std::to_string(o.threads) +
                             "-m" + std::to_string(o.distinct_programs) + "-s" +
                             std::to_string(o.history_steps) + "-ctx" + std::to_string(o.context_bytes) +
                             "-rp" + std::to_string(o.reprogram_pct);
    const auto dir = std::filesystem::path(o.data_dir) / leaf;
    if (!std::filesystem::create_directory(dir))
        refuse("SQLite data directory already exists: " + dir.string());
    return dir;
}

std::unique_ptr<Stores> open_stores(const Options& o, const std::filesystem::path& sqlite_dir) {
    auto s = std::make_unique<Stores>();
    s->directory = sqlite_dir;

    try {
        if (o.program_store == "memory") {
            s->programs = std::make_shared<InMemoryProgramStore>();
        } else if (o.program_store == "sqlite") {
#ifdef NEOGRAPH_R6_SQLITE
            s->catalog_database = sqlite_dir / "program_catalog.db";
            s->programs         = std::make_shared<SQLiteProgramStore>(s->catalog_database.string());
#endif
        } else {
#ifdef NEOGRAPH_R6_POSTGRES
            s->programs = std::make_shared<PostgreSQLProgramStore>(resolve_postgres_url(o));
#endif
        }

        if (o.store == "memory") {
            s->checkpoints = std::make_shared<InMemoryCheckpointStore>();
            s->transitions = std::make_shared<InMemoryProgramTransitionStore>();
        } else if (o.store == "sqlite") {
#ifdef NEOGRAPH_R6_SQLITE
            s->database      = sqlite_dir / "transitions.db";
            s->core_database = sqlite_dir / "core_checkpoints.db";
            SQLiteProgramTransitionStore::Options opts;
            const std::int64_t eff_wf =
                (o.write_format != 0) ? o.write_format : SQLiteProgramTransitionStore::default_write_format();
            if (o.write_format != 0) opts.write_format = o.write_format;
            if (eff_wf == 3) {
                opts.commit_queue = SQLiteProgramTransitionStore::Options::CommitQueueOptions{
                    SqliteCheckpointStore::CommitQueueOptions::kDefaultMaxBatchMembers,
                    SqliteCheckpointStore::CommitQueueOptions::kDefaultMaxBatchBytes};
            }
            s->sqlite      = std::make_shared<SQLiteProgramTransitionStore>(s->database.string(), opts);
            s->sqlite_core = std::make_shared<SqliteCheckpointStore>(s->core_database.string(), kCoreStoreBusyTimeout);
            s->transitions = s->sqlite;
            s->checkpoints = s->sqlite_core;
#endif
        } else {
#ifdef NEOGRAPH_R6_POSTGRES
            const auto url = resolve_postgres_url(o);
            PostgreSQLProgramTransitionStore::Options opts;
            if (o.write_format != 0) opts.write_format = o.write_format;
            s->transitions = std::make_shared<PostgreSQLProgramTransitionStore>(url, opts);
            s->checkpoints = std::make_shared<PostgresCheckpointStore>(url);
#endif
        }
    } catch (...) {
        s.reset();
        throw;
    }
    return s;
}

struct StorageStats {
    std::uint64_t sqlite_total_bytes   = 0;
    std::uint64_t sqlite_db_bytes      = 0;
    std::uint64_t sqlite_wal_bytes     = 0;
    std::uint64_t sqlite_v3_rows       = 0;
    std::uint64_t sqlite_total_rows    = 0;
    std::uint64_t postgres_total_bytes = 0;
    std::uint64_t postgres_v3_rows     = 0;
    std::uint64_t postgres_total_rows  = 0;
};

std::uint64_t file_size_or_zero(const std::filesystem::path& p) {
    if (p.empty()) return 0;
    std::error_code ec;
    const auto      sz = std::filesystem::file_size(p, ec);
    return ec ? 0 : static_cast<std::uint64_t>(sz);
}

#ifdef NEOGRAPH_R6_SQLITE
std::string quote_sqlite_ident(const std::string& ident) {
    std::string out;
    out.reserve(ident.size() + 4);
    out.push_back('"');
    for (char c : ident) {
        if (c == '"') out += "\"\"";
        else out.push_back(c);
    }
    out.push_back('"');
    return out;
}

std::uint64_t count_sqlite_rows(const std::filesystem::path& db_path) {
    if (db_path.empty() || !std::filesystem::exists(db_path)) return 0;
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        const std::string msg = db ? sqlite3_errmsg(db) : "sqlite open failed";
        if (db) sqlite3_close(db);
        throw std::runtime_error("sqlite accounting open error: " + msg);
    }
    struct DbGuard {
        sqlite3* h;
        ~DbGuard() {
            if (h) sqlite3_close(h);
        }
    } db_guard{db};

    std::vector<std::string> tables;
    sqlite3_stmt*            stmt = nullptr;
    if (sqlite3_prepare_v2(
            db, "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%';", -1,
            &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(std::string("sqlite accounting prepare error: ") + sqlite3_errmsg(db));
    }
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const auto* txt = sqlite3_column_text(stmt, 0);
        if (txt) tables.emplace_back(reinterpret_cast<const char*>(txt));
    }
    const int finalize_rc = sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE || finalize_rc != SQLITE_OK) {
        throw std::runtime_error(std::string("sqlite accounting list error: ") + sqlite3_errmsg(db));
    }

    std::uint64_t total_rows = 0;
    for (const auto& tbl : tables) {
        const std::string q     = "SELECT COUNT(*) FROM " + quote_sqlite_ident(tbl) + ";";
        sqlite3_stmt*     cstmt = nullptr;
        if (sqlite3_prepare_v2(db, q.c_str(), -1, &cstmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error(std::string("sqlite count prepare error: ") + sqlite3_errmsg(db));
        }
        const int step_rc = sqlite3_step(cstmt);
        if (step_rc == SQLITE_ROW) {
            total_rows += static_cast<std::uint64_t>(sqlite3_column_int64(cstmt, 0));
        }
        const int cfin_rc = sqlite3_finalize(cstmt);
        if (step_rc != SQLITE_ROW || cfin_rc != SQLITE_OK) {
            throw std::runtime_error(std::string("sqlite count step error: ") + sqlite3_errmsg(db));
        }
    }
    return total_rows;
}
#endif

#ifdef NEOGRAPH_R6_POSTGRES
struct PgConnGuard {
    PGconn* conn = nullptr;
    ~PgConnGuard() {
        if (conn) PQfinish(conn);
    }
};

struct PgResultGuard {
    PGresult* res = nullptr;
    ~PgResultGuard() {
        if (res) PQclear(res);
    }
};

void verify_postgres_schema_empty(const std::string& url) {
    PgConnGuard cg{PQconnectdb(url.c_str())};
    if (cg.conn == nullptr || PQstatus(cg.conn) != CONNECTION_OK) {
        const std::string msg = cg.conn ? PQerrorMessage(cg.conn) : "null PGconn";
        refuse("PostgreSQL connection failed: " + msg);
    }
    PgResultGuard res{PQexec(
        cg.conn, "SELECT COUNT(*)::bigint FROM pg_tables WHERE schemaname = 'public';")};
    if (!res.res || PQresultStatus(res.res) != PGRES_TUPLES_OK || PQntuples(res.res) != 1) {
        throw std::runtime_error(std::string("postgres schema check failed: ") + PQerrorMessage(cg.conn));
    }
    const auto existing = std::stoull(PQgetvalue(res.res, 0, 0));
    if (existing > 0) {
        refuse("PostgreSQL public schema is not empty before run (" + std::to_string(existing) + " tables exist)");
    }
}

void query_postgres_storage(const std::string& url, StorageStats& stats) {
    PgConnGuard cg{PQconnectdb(url.c_str())};
    if (cg.conn == nullptr || PQstatus(cg.conn) != CONNECTION_OK) {
        const std::string msg = cg.conn ? PQerrorMessage(cg.conn) : "null PGconn";
        throw std::runtime_error("postgres storage connect failed: " + msg);
    }
    {
        PgResultGuard res{PQexec(
            cg.conn,
            "SELECT coalesce(SUM(pg_total_relation_size(c.oid)), 0)::bigint "
            "FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace "
            "WHERE n.nspname = 'public' AND c.relkind IN ('r', 'p');")};
        if (!res.res || PQresultStatus(res.res) != PGRES_TUPLES_OK || PQntuples(res.res) != 1) {
            throw std::runtime_error(std::string("postgres total bytes query failed: ") + PQerrorMessage(cg.conn));
        }
        stats.postgres_total_bytes = std::stoull(PQgetvalue(res.res, 0, 0));
    }

    PgResultGuard tbls{PQexec(
        cg.conn,
        "SELECT tablename FROM pg_tables WHERE schemaname = 'public';")};
    if (!tbls.res || PQresultStatus(tbls.res) != PGRES_TUPLES_OK) {
        throw std::runtime_error(std::string("postgres tables query failed: ") + PQerrorMessage(cg.conn));
    }
    const int n = PQntuples(tbls.res);
    for (int i = 0; i < n; ++i) {
        const std::string tname = PQgetvalue(tbls.res, i, 0);
        char*             esc   = PQescapeIdentifier(cg.conn, tname.c_str(), tname.size());
        if (!esc) {
            throw std::runtime_error(std::string("PQescapeIdentifier failed: ") + PQerrorMessage(cg.conn));
        }
        const std::string q = "SELECT COUNT(*)::bigint FROM \"public\"." + std::string(esc) + ";";
        PQfreemem(esc);
        PgResultGuard cres{PQexec(cg.conn, q.c_str())};
        if (!cres.res || PQresultStatus(cres.res) != PGRES_TUPLES_OK || PQntuples(cres.res) != 1) {
            throw std::runtime_error(std::string("postgres count query failed on ") + tname + ": " +
                                     PQerrorMessage(cg.conn));
        }
        const auto count = std::stoull(PQgetvalue(cres.res, 0, 0));
        stats.postgres_total_rows += count;
        if (tname.rfind("neograph_program_v3_", 0) == 0) {
            stats.postgres_v3_rows += count;
        }
    }
}
#endif

StorageStats collect_storage_stats_live(const Stores& stores) {
    StorageStats stats;
    for (const auto& db : {stores.database, stores.core_database, stores.catalog_database}) {
        if (db.empty()) continue;
        const auto db_sz  = file_size_or_zero(db);
        const auto wal_sz = file_size_or_zero(db.string() + "-wal");
        const auto shm_sz = file_size_or_zero(db.string() + "-shm");
        stats.sqlite_db_bytes    += db_sz;
        stats.sqlite_wal_bytes   += wal_sz;
        stats.sqlite_total_bytes += db_sz + wal_sz + shm_sz;
#ifdef NEOGRAPH_R6_SQLITE
        const auto rows = count_sqlite_rows(db);
        stats.sqlite_total_rows += rows;
        if (db == stores.database) stats.sqlite_v3_rows = rows;
#endif
    }
    return stats;
}

// ---------------------------------------------------------------------------------------------------------------------
// Asynchronous Deadlock-Free Handoff Waiter (non-blocking ASIO bridge for checkpoint_handler)
// ---------------------------------------------------------------------------------------------------------------------

class HandoffTable {
public:
    void deliver(const std::string& run_id, ProgramHandoff lease) {
        std::optional<Waiter> waiter;
        {
            std::lock_guard lock(mu_);
            auto            it = waiters_.find(run_id);
            if (it != waiters_.end()) {
                waiter.emplace(std::move(it->second));
                waiters_.erase(it);
            } else {
                ready_.emplace(run_id, std::move(lease));
                return;
            }
        }
        auto payload = std::make_shared<std::optional<ProgramHandoff>>(std::move(lease));
        auto fn      = std::move(waiter->fn);
        asio::post(waiter->executor, [fn = std::move(fn), payload]() mutable {
            fn(std::move(*payload));
        });
    }

    void notify_terminal(const std::string& run_id, const std::string& detail) {
        std::optional<Waiter> waiter;
        {
            std::lock_guard lock(mu_);
            if (ready_.find(run_id) != ready_.end()) return;
            auto it = waiters_.find(run_id);
            if (it != waiters_.end()) {
                waiter.emplace(std::move(it->second));
                waiters_.erase(it);
            } else {
                terminated_.emplace(run_id, detail);
                return;
            }
        }
        auto fn = std::move(waiter->fn);
        asio::post(waiter->executor, [fn = std::move(fn)]() mutable {
            fn(std::nullopt);
        });
    }

    asio::awaitable<std::optional<ProgramHandoff>> await_handoff(const std::string& run_id) {
        auto ex = co_await asio::this_coro::executor;
        co_return co_await asio::async_initiate<decltype(asio::use_awaitable), void(std::optional<ProgramHandoff>)>(
            [this, run_id, ex](auto handler) mutable {
                std::optional<std::optional<ProgramHandoff>> immediate;
                {
                    std::lock_guard lock(mu_);
                    if (auto it = ready_.find(run_id); it != ready_.end()) {
                        immediate.emplace(std::move(it->second));
                        ready_.erase(it);
                    } else if (auto tid = terminated_.find(run_id); tid != terminated_.end()) {
                        immediate.emplace(std::nullopt);
                        terminated_.erase(tid);
                    } else {
                        auto shared_h = std::make_shared<decltype(handler)>(std::move(handler));
                        waiters_.emplace(
                            run_id,
                            Waiter{ex, [shared_h](std::optional<ProgramHandoff> l) mutable {
                                (*shared_h)(std::move(l));
                            }});
                        return;
                    }
                }
                auto h       = std::make_shared<decltype(handler)>(std::move(handler));
                auto payload = std::make_shared<std::optional<ProgramHandoff>>(std::move(*immediate));
                asio::post(ex, [h, payload]() mutable { (*h)(std::move(*payload)); });
            },
            asio::use_awaitable);
    }

    void cancel_pending(const std::string& run_id) {
        std::lock_guard lock(mu_);
        ready_.erase(run_id);
        waiters_.erase(run_id);
        terminated_.erase(run_id);
    }

private:
    struct Waiter {
        asio::any_io_executor                               executor;
        std::function<void(std::optional<ProgramHandoff>)> fn;
    };
    std::mutex                                      mu_;
    std::unordered_map<std::string, ProgramHandoff> ready_;
    std::unordered_map<std::string, std::string>    terminated_;
    std::unordered_map<std::string, Waiter>         waiters_;
};

// ---------------------------------------------------------------------------------------------------------------------
// Heterogeneous Program Source Generators
// ---------------------------------------------------------------------------------------------------------------------

std::string heterogeneous_pool_source(std::uint32_t tpl_idx, bool parked_mode, const std::string& tag) {
    const std::uint32_t chain_len = parked_mode ? 2u : (2u + (tpl_idx % 3u));
    std::ostringstream  s;
    s << "export function define() {\n"
      << "  const g = ng.graph('main');\n"
      << "  g.channel('path', {reducer: 'r6-overwrite', initial: ''});\n"
      << "  g.channel('step', {reducer: 'r6-overwrite', initial: 0});\n"
      << "  g.channel('ctx', {reducer: 'r6-overwrite', initial: []});\n"
      << "  g.channel('value', {reducer: 'r6-overwrite', initial: ''});\n"
      << "  g.channel('history', {reducer: 'r6-append', initial: []});\n"
      << "  g.channel('tpl_" << tpl_idx << "_" << tag << "', {reducer: 'r6-overwrite', initial: " << tpl_idx << "});\n";
    if (parked_mode) {
        s << "  g.node('draft', {type: 'r6-work'});\n"
          << "  g.node('deploy', {type: 'r6-work'});\n"
          << "  g.entry('draft');\n"
          << "  g.edge('draft', 'deploy');\n"
          << "  g.interruptBefore('deploy');\n"
          << "  g.exit('deploy');\n";
    } else {
        for (std::uint32_t n = 0; n < chain_len; ++n) {
            s << "  g.node('n" << n << "_t" << tpl_idx << "_" << tag << "', {type: 'r6-work'});\n";
        }
        s << "  g.entry('n0_t" << tpl_idx << "_" << tag << "');\n";
        for (std::uint32_t n = 0; n + 1 < chain_len; ++n) {
            s << "  g.edge('n" << n << "_t" << tpl_idx << "_" << tag << "', 'n" << (n + 1) << "_t" << tpl_idx
              << "_" << tag << "');\n";
        }
        s << "  g.exit('n" << (chain_len - 1) << "_t" << tpl_idx << "_" << tag << "');\n";
    }
    s << "  return g;\n}\n"
      << "export function* main(input) {\n"
      << "  const ctx = input.ctx || [];\n"
      << "  const steps = input.steps || 1;\n";
    if (parked_mode) {
        s << "  const core = yield ng.callCore('main', {path: input.path, step: 0, ctx: ctx}, 'c:0');\n"
          << "  for (let i = 0; i < steps; ++i) {\n"
          << "    yield ng.emit({tpl: " << tpl_idx << ", step: i, n: ctx.length}, 'e:' + i);\n"
          << "  }\n"
          << "  return {tpl: " << tpl_idx << ", gen: 1, steps: steps, value: core.value};\n";
    } else {
        s << "  let lastVal = '';\n"
          << "  const half = Math.floor(steps / 2);\n"
          << "  for (let i = 0; i < steps; ++i) {\n"
          << "    const c = yield ng.callCore('main', {path: input.path, step: i, ctx: ctx}, 'c:' + i);\n"
          << "    lastVal = c.value;\n"
          << "    yield ng.emit({tpl: " << tpl_idx << ", step: i, v: lastVal}, 'e:' + i);\n"
          << "    if (input.reprogram && i === half) {\n"
          << "      yield ng.checkpoint({cursor: i + 1, tpl: " << tpl_idx << ", path: input.path}, 'reprogram:boundary');\n"
          << "    }\n"
          << "  }\n"
          << "  return {tpl: " << tpl_idx << ", gen: 1, steps: steps, value: lastVal};\n";
    }
    s << "}\n";
    return s.str();
}

std::string dynamic_successor_source(std::size_t run_idx, std::uint32_t tpl_idx) {
    const std::uint32_t chain_len = 2u + ((tpl_idx + 1u) % 3u);
    std::ostringstream  s;
    s << "export function define() {\n"
      << "  const g = ng.graph('main');\n"
      << "  g.channel('path', {reducer: 'r6-overwrite', initial: ''});\n"
      << "  g.channel('step', {reducer: 'r6-overwrite', initial: 0});\n"
      << "  g.channel('ctx', {reducer: 'r6-overwrite', initial: []});\n"
      << "  g.channel('value', {reducer: 'r6-overwrite', initial: ''});\n"
      << "  g.channel('history', {reducer: 'r6-append', initial: []});\n"
      << "  g.channel('gen2_r" << run_idx << "', {reducer: 'r6-overwrite', initial: 2});\n";
    for (std::uint32_t n = 0; n < chain_len; ++n) {
        s << "  g.node('g2_n" << n << "_r" << run_idx << "', {type: 'r6-work'});\n";
    }
    s << "  g.entry('g2_n0_r" << run_idx << "');\n";
    for (std::uint32_t n = 0; n + 1 < chain_len; ++n) {
        s << "  g.edge('g2_n" << n << "_r" << run_idx << "', 'g2_n" << (n + 1) << "_r" << run_idx << "');\n";
    }
    s << "  g.exit('g2_n" << (chain_len - 1) << "_r" << run_idx << "');\n"
      << "  return g;\n}\n"
      << "export function* main(input) {\n"
      << "  const ctx = input.ctx || [];\n"
      << "  const steps = input.steps || 1;\n"
      << "  let lastVal = '';\n"
      << "  for (let i = input.handoff.cursor; i < steps; ++i) {\n"
      << "    const c = yield ng.callCore('main', {path: input.handoff.path, step: i, ctx: ctx}, 'g2c:' + i);\n"
      << "    lastVal = c.value;\n"
      << "    yield ng.emit({tpl: " << tpl_idx << ", step: i, gen: 2}, 'g2e:' + i);\n"
      << "  }\n"
      << "  if (!lastVal) {\n"
      << "    const c = yield ng.callCore('main', {path: input.handoff.path, step: steps, ctx: ctx}, 'g2c:end');\n"
      << "    lastVal = c.value;\n"
      << "  }\n"
      << "  return {tpl: " << tpl_idx << ", gen: 2, steps: steps, value: lastVal};\n"
      << "}\n";
    return s.str();
}

std::string tree_node_source(std::uint32_t level,
                             std::uint32_t max_depth,
                             std::uint32_t width,
                             std::uint32_t tpl_idx,
                             std::size_t   max_in_flight) {
    const bool          is_leaf   = (level == max_depth);
    const std::uint32_t chain_len = 2u + (tpl_idx % 2u);
    std::ostringstream  s;
    s << "export function define() {\n"
      << "  const g = ng.graph('main');\n"
      << "  g.channel('path', {reducer: 'r6-overwrite', initial: ''});\n"
      << "  g.channel('step', {reducer: 'r6-overwrite', initial: 0});\n"
      << "  g.channel('ctx', {reducer: 'r6-overwrite', initial: []});\n"
      << "  g.channel('value', {reducer: 'r6-overwrite', initial: ''});\n"
      << "  g.channel('history', {reducer: 'r6-append', initial: []});\n"
      << "  g.channel('lvl_" << level << "_t" << tpl_idx << "', {reducer: 'r6-overwrite', initial: " << tpl_idx << "});\n";
    for (std::uint32_t n = 0; n < chain_len; ++n) {
        s << "  g.node('t_d" << level << "_t" << tpl_idx << "_n" << n << "', {type: 'r6-work'});\n";
    }
    s << "  g.entry('t_d" << level << "_t" << tpl_idx << "_n0');\n";
    for (std::uint32_t n = 0; n + 1 < chain_len; ++n) {
        s << "  g.edge('t_d" << level << "_t" << tpl_idx << "_n" << n << "', 't_d" << level << "_t" << tpl_idx
          << "_n" << (n + 1) << "');\n";
    }
    s << "  g.exit('t_d" << level << "_t" << tpl_idx << "_n" << (chain_len - 1) << "');\n"
      << "  return g;\n}\n"
      << "export function* main(input) {\n"
      << "  const ctx = input.ctx || [];\n"
      << "  const steps = input.steps || 1;\n"
      << "  for (let i = 0; i < steps; ++i) {\n"
      << "    yield ng.callCore('main', {path: input.path, step: i, ctx: ctx}, 'tc:' + i);\n"
      << "    yield ng.emit({level: " << level << ", step: i}, 'te:' + i);\n"
      << "  }\n";
    if (is_leaf) {
        s << "  return {runs: 1, leaves: 1};\n";
    } else {
        const std::size_t conc = (max_in_flight > 0) ? std::min<std::size_t>(width, max_in_flight) : width;
        s << "  const rs = yield ng.all([\n";
        for (std::uint32_t j = 0; j < width; ++j) {
            s << "    ng.await(ng.spawn('child_" << j << "', {path: input.path + '." << j
              << "', steps: steps, ctx: ctx}, 's' + " << j << "), 600000, 'a' + " << j << ")"
              << (j + 1 < width ? "," : "") << "\n";
        }
        s << "  ], {max_in_flight: " << conc << "}, 'all');\n"
          << "  let totalRuns = 1, totalLeaves = 0;\n"
          << "  for (const r of rs) { totalRuns += r.runs; totalLeaves += r.leaves; }\n"
          << "  return {runs: totalRuns, leaves: totalLeaves};\n";
    }
    s << "}\n";
    return s.str();
}

struct ChildBindings {
    using Key = std::pair<std::string, std::string>;
    std::map<Key, ProgramRuntimeChildBinding> bindings;

    std::optional<ProgramRuntimeChildBinding> resolve(std::string_view owner_scope,
                                                      std::string_view parent_version_id,
                                                      std::string_view binding_name) const {
        if (owner_scope != kOwner) return std::nullopt;
        const auto it = bindings.find(Key{std::string(parent_version_id), std::string(binding_name)});
        return it == bindings.end() ? std::nullopt : std::optional<ProgramRuntimeChildBinding>{it->second};
    }
};

void link_tree_children(ChildBindings&              bindings,
                        const ProgramVersion&       parent_version,
                        std::uint32_t               level,
                        std::uint32_t               tpl_idx,
                        const std::vector<ProgramBundle>&  child_bundles,
                        const std::vector<ProgramVersion>& child_versions,
                        std::uint32_t               width,
                        const BudgetLimits&         child_limits) {
    const std::size_t  m = child_versions.size();
    ProgramModuleData  mod_data;
    mod_data.owner_scope    = kOwner;
    mod_data.coordinate     = ModuleCoordinate{"r6-tree", "d" + std::to_string(level) + "-t" + std::to_string(tpl_idx),
                                           "1.0.0", ""};
    mod_data.attestation_id = "attestation:r6-scale-bench";
    for (std::uint32_t j = 0; j < width; ++j) {
        const auto c_idx = static_cast<std::size_t>((tpl_idx + j) % m);
        const auto& cb   = child_bundles[c_idx];
        const auto& cv   = child_versions[c_idx];
        mod_data.children.push_back(ChildProgramDescriptor{"child_" + std::to_string(j),
                                                           cv.id(),
                                                           {ModulePort{"input", cb.input_contract()}},
                                                           {ModulePort{"output", cb.output_contract()}},
                                                           cb.capability_effect_closure().capabilities,
                                                           cb.capability_effect_closure().effects,
                                                           child_limits,
                                                           ExecutionGuarantee::Unmanaged});
    }
    mod_data.allowed_capabilities = child_bundles[0].capability_effect_closure().capabilities;
    mod_data.declared_effects     = child_bundles[0].capability_effect_closure().effects;
    const auto       parent_mod   = ProgramModule::create(std::move(mod_data));
    ModuleResolution res;
    res.root = parent_mod.coordinate();
    res.modules.push_back(parent_mod);
    for (std::uint32_t j = 0; j < width; ++j) {
        const auto        c_idx = static_cast<std::size_t>((tpl_idx + j) % m);
        const std::string name  = "child_" + std::to_string(j);
        auto receipt = link_module_child(res, parent_mod, name, child_bundles[c_idx], child_versions[c_idx]);
        bindings.bindings.insert_or_assign(ChildBindings::Key{parent_version.id(), name},
                                           ProgramRuntimeChildBinding{std::move(receipt), child_versions[c_idx]});
    }
}

void track_peak_live(std::atomic<std::size_t>& live, std::atomic<std::size_t>& peak) {
    const auto cur = live.fetch_add(1, std::memory_order_relaxed) + 1;
    auto       p   = peak.load(std::memory_order_relaxed);
    while (cur > p && !peak.compare_exchange_weak(p, cur, std::memory_order_relaxed)) {}
}

std::string pending_id_of(const ProgramResult& r) {
    const auto interrupt = r.interrupt();
    if (!interrupt) throw std::runtime_error("expected Interrupted result");
    if (interrupt->pending_input) return interrupt->pending_input->call_id();
    if (interrupt->pending_effect) return interrupt->pending_effect->call_id();
    throw std::runtime_error("Interrupted result lacked pending_input/pending_effect");
}

// ---------------------------------------------------------------------------------------------------------------------
// Benchmark Execution
// ---------------------------------------------------------------------------------------------------------------------

struct BenchOutcome {
    bool                 check_ok                   = false;
    std::string          error_detail;
    std::uint64_t        completed_runs             = 0;
    std::uint64_t        parked_runs                = 0;
    std::uint64_t        woken_runs                 = 0;
    std::uint64_t        reprogrammed_runs          = 0;
    std::uint64_t        peak_live_runs             = 0;
    std::uint64_t        initial_versions_admitted  = 0;
    std::uint64_t        distinct_versions_admitted = 0;
    double               compile_admit_ms           = 0.0;
    double               run_wall_ms                = 0.0;
    double               reprogram_compile_p50_ms   = 0.0;
    double               reprogram_replace_p50_ms   = 0.0;
    double               reprogram_replace_p95_ms   = 0.0;
    double               cold_wake_p50_ms           = 0.0;
    double               cold_wake_p95_ms           = 0.0;
    double               cold_wake_p99_ms           = 0.0;
    double               cold_wake_total_ms         = 0.0;
    MemoryStats          mem_start;
    MemoryStats          mem_after_compile;
    MemoryStats          mem_after_runs;
    MemoryStats          mem_after_trim;
    MemoryStats          mem_after_teardown;
    MemoryStats          mem_after_wake;
    MemoryStats          mem_after_wake_teardown;
    StorageStats         storage;
};

BenchOutcome run_pool_or_parked(const Options& o) {
    BenchOutcome outcome;
    outcome.mem_start = read_memory_stats();

#ifdef NEOGRAPH_R6_POSTGRES
    if (o.store == "postgres" || o.program_store == "postgres") {
        verify_postgres_schema_empty(resolve_postgres_url(o));
    }
#endif

    std::filesystem::path sqlite_dir;
    if (o.store == "sqlite" || o.program_store == "sqlite") sqlite_dir = prepare_sqlite_run_dir(o);

    struct DirCleanup {
        bool                  enabled = false;
        std::filesystem::path dir;
        ~DirCleanup() {
            if (enabled && !dir.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(dir, ec);
            }
        }
    } cleanup{o.cleanup, sqlite_dir};

    const auto        reg     = make_registry();
    const auto        profile = make_profile(reg);
    const std::uint64_t ops   = static_cast<std::uint64_t>(o.history_steps) * 4ULL + 32ULL;
    const std::uint64_t steps = static_cast<std::uint64_t>(o.history_steps) * 8ULL + 32ULL;
    const RunBudget   floor{1, 0, 0, 1, 1, 1, 0, 0, 0};
    const RunBudget   run_budget{3'600'000ULL, 1000, 1000, 4, ops, steps, 4, 2, 16};
    const auto        policy  = make_policy(profile, limits_of(run_budget));
    const auto        comp_cfg = make_compiler_config();
    const json        shared_ctx = make_context_payload(o.context_bytes);

    std::vector<ProgramVersion> initial_versions;
    initial_versions.reserve(o.distinct_programs);
    std::vector<std::uint32_t> parked_sample_indices;
    struct ParkedRecord {
        std::string run_id;
        std::string pending_id;
        std::string expected_path;
    };
    std::vector<ParkedRecord> parked_samples;

    auto stores  = open_stores(o, sqlite_dir);
    auto engines = std::make_shared<EngineGenerationCache>();
    auto catalog = std::make_shared<ProgramCatalog>(CatalogConfig{stores->programs, reg, engines, kCompilerBuild});

    const auto c_t0 = now_ns();
    {
        ProgramCompiler compiler(reg, comp_cfg);
        const bool      is_parked = (o.mode == "parked");
        for (std::uint32_t tpl = 0; tpl < o.distinct_programs; ++tpl) {
            const auto bundle = compiler.compile(
                ProgramSource::from_javascript(
                    "r6-tpl-" + std::to_string(tpl) + ".js",
                    heterogeneous_pool_source(tpl, is_parked, "v1")),
                ProgramBudgetBounds{floor, run_budget});
            initial_versions.push_back(catalog->admit(bundle, ProgramAdmission{kOwner, profile, policy, {}}));
        }
    }
    const auto c_t1               = now_ns();
    outcome.compile_admit_ms      = static_cast<double>(c_t1 - c_t0) / 1e6;
    outcome.initial_versions_admitted   = initial_versions.size();
    outcome.distinct_versions_admitted += initial_versions.size();
    outcome.mem_after_compile     = read_memory_stats();

    auto handoff_table = std::make_shared<HandoffTable>();
    RuntimeConfig rcfg{catalog, stores->checkpoints, {}, stores->transitions, o.threads};
    if (o.reprogram_pct > 0 && o.mode == "pool") {
        rcfg.checkpoint_handler = [handoff_table](ProgramHandle handle, ProgramHandoff lease) {
            handoff_table->deliver(handle.run_id(), std::move(lease));
        };
    }
    auto runtime = std::make_unique<ProgramRuntime>(std::move(rcfg));

    std::atomic<std::size_t>   next_idx{0};
    std::atomic<std::size_t>   live_runs{0};
    std::atomic<std::size_t>   peak_live{0};
    std::atomic<std::uint64_t> completed{0};
    std::atomic<std::uint64_t> parked{0};
    std::atomic<std::uint64_t> reprogrammed{0};
    std::atomic<std::uint64_t> failed_count{0};
    std::mutex                 diag_mu;
    std::vector<double>        rep_compile_ms;
    std::vector<double>        rep_replace_ms;
    std::string                first_error;

    if (o.mode == "parked" && o.wake_sample > 0) {
        const std::size_t count  = std::min(o.wake_sample, o.runs);
        const std::size_t stride = std::max<std::size_t>(1, o.runs / count);
        for (std::size_t i = 0; i < o.runs && parked_sample_indices.size() < count; i += stride) {
            parked_sample_indices.push_back(static_cast<std::uint32_t>(i));
        }
        parked_samples.resize(o.runs);
    }

    std::vector<bool> want_sample(o.runs, false);
    for (const auto idx : parked_sample_indices) want_sample[idx] = true;

    const std::size_t in_flight =
        (o.max_in_flight == 0) ? o.runs : std::min<std::size_t>(o.max_in_flight, o.runs);

    asio::thread_pool host_pool(o.threads);
    std::vector<std::future<void>> fibers;
    fibers.reserve(in_flight);

    const auto r_t0 = now_ns();
    for (std::size_t slot = 0; slot < in_flight; ++slot) {
        fibers.push_back(asio::co_spawn(
            host_pool,
            [&]() -> asio::awaitable<void> {
                ProgramCompiler local_compiler(reg, comp_cfg);
                auto            ex = co_await asio::this_coro::executor;
                for (;;) {
                    const std::size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= o.runs) break;

                    const std::uint32_t tpl       = static_cast<std::uint32_t>(idx % o.distinct_programs);
                    const std::string   run_id    = "r6-r" + std::to_string(idx);
                    const std::string   path      = "p" + std::to_string(idx);
                    const std::uint64_t idx_u64   = static_cast<std::uint64_t>(idx);
                    const bool          do_reprog =
                        (o.mode == "pool") && (o.reprogram_pct > 0) &&
                        (((idx_u64 + 1ULL) * static_cast<std::uint64_t>(o.reprogram_pct)) / 100ULL >
                         (idx_u64 * static_cast<std::uint64_t>(o.reprogram_pct)) / 100ULL);

                    json input{{"path", path}, {"steps", o.history_steps}, {"run_idx", idx}, {"reprogram", do_reprog}};
                    if (o.context_bytes > 0) input["ctx"] = shared_ctx;

                    track_peak_live(live_runs, peak_live);
                    try {
                        auto handle = co_await runtime->start_async(
                            kOwner, initial_versions[tpl],
                            ProgramInvocation{std::move(input), run_budget, "trace-" + run_id, {}, run_id});

                        if (do_reprog) {
                            asio::co_spawn(
                                ex,
                                [handoff_table, rid = handle.run_id(), h = handle]() mutable -> asio::awaitable<void> {
                                    try {
                                        auto term = co_await h.wait_async();
                                        handoff_table->notify_terminal(
                                            rid,
                                            term.failure() ? (term.failure()->code + ": " + term.failure()->message)
                                                           : "terminated before checkpoint");
                                    } catch (const std::exception& ex_w) {
                                        handoff_table->notify_terminal(rid, ex_w.what());
                                    } catch (...) {
                                        handoff_table->notify_terminal(rid, "wait_async failed");
                                    }
                                },
                                asio::detached);

                            auto lease_opt = co_await handoff_table->await_handoff(handle.run_id());
                            if (!lease_opt) {
                                const auto term = co_await handle.wait_async();
                                throw std::runtime_error(
                                    "gen-1 terminated before checkpoint for " + run_id +
                                    (term.failure() ? (" (" + term.failure()->code + ": " + term.failure()->message + ")")
                                                    : ""));
                            }
                            auto lease = std::move(*lease_opt);

                            const auto tc0 = now_ns();
                            const auto target_bundle = local_compiler.compile(
                                ProgramSource::from_javascript("r6-g2-" + std::to_string(idx) + ".js",
                                                               dynamic_successor_source(idx, tpl)),
                                ProgramBudgetBounds{floor, run_budget});
                            const auto target_ver =
                                co_await catalog->admit_async(target_bundle, ProgramAdmission{kOwner, profile, policy, {}});
                            const auto tc1 = now_ns();

                            const auto tr0     = now_ns();
                            const auto lin_opt = co_await stores->transitions->load_run_lineage(kOwner, handle.run_id());
                            const auto rem     = lin_opt
                                ? lin_opt->remaining_budget()
                                : (co_await handle.snapshot_async()).remaining_budget();

                            json target_in{{"handoff", lease.value()},
                                           {"previous_run_id", handle.run_id()},
                                           {"steps", o.history_steps},
                                           {"run_idx", idx}};
                            if (o.context_bytes > 0) target_in["ctx"] = shared_ctx;

                            auto target_h = co_await runtime->replace_async(
                                kOwner, std::move(lease), target_ver,
                                ProgramInvocation{std::move(target_in), rem, "trace-rep-" + run_id, {}});
                            const auto res = co_await target_h.wait_async();
                            const auto tr1 = now_ns();

                            const bool gen_ok = (res.status() == ProgramTerminalStatus::Completed) &&
                                                res.output().is_object() &&
                                                res.output().value("gen", 0) == 2 &&
                                                res.output().value("value", "") == ("ok:" + path);
                            if (!gen_ok) {
                                failed_count.fetch_add(1, std::memory_order_relaxed);
                                std::lock_guard lock(diag_mu);
                                if (first_error.empty()) {
                                    first_error = "reprogram mismatch run=" + run_id + " status=" +
                                                  std::to_string(static_cast<int>(res.status())) +
                                                  (res.failure() ? (" " + res.failure()->code + ": " + res.failure()->message)
                                                                 : "");
                                }
                            } else {
                                completed.fetch_add(1, std::memory_order_relaxed);
                                reprogrammed.fetch_add(1, std::memory_order_relaxed);
                                std::lock_guard lock(diag_mu);
                                rep_compile_ms.push_back(static_cast<double>(tc1 - tc0) / 1e6);
                                rep_replace_ms.push_back(static_cast<double>(tr1 - tr0) / 1e6);
                            }
                        } else {
                            const auto res = co_await handle.wait_async();
                            if (o.mode == "parked") {
                                if (res.status() != ProgramTerminalStatus::Interrupted) {
                                    failed_count.fetch_add(1, std::memory_order_relaxed);
                                    std::lock_guard lock(diag_mu);
                                    if (first_error.empty()) {
                                        first_error = "expected Interrupted for " + run_id +
                                                      (res.failure() ? (" " + res.failure()->code) : "");
                                    }
                                } else {
                                    parked.fetch_add(1, std::memory_order_relaxed);
                                    if (want_sample[idx]) {
                                        parked_samples[idx] = ParkedRecord{res.run_id(), pending_id_of(res), path};
                                    }
                                }
                            } else {
                                const bool ok = (res.status() == ProgramTerminalStatus::Completed) &&
                                                res.output().is_object() &&
                                                res.output().value("value", "") == ("ok:" + path) &&
                                                res.output().value("steps", 0u) == o.history_steps;
                                if (!ok) {
                                    failed_count.fetch_add(1, std::memory_order_relaxed);
                                    std::lock_guard lock(diag_mu);
                                    if (first_error.empty()) {
                                        first_error = "run failed " + run_id +
                                                      (res.failure() ? (" " + res.failure()->code + ": " + res.failure()->message)
                                                                     : "");
                                    }
                                } else {
                                    completed.fetch_add(1, std::memory_order_relaxed);
                                }
                            }
                        }
                    } catch (const std::exception& ex) {
                        handoff_table->cancel_pending(run_id);
                        failed_count.fetch_add(1, std::memory_order_relaxed);
                        std::lock_guard lock(diag_mu);
                        if (first_error.empty()) first_error = std::string("exception on ") + run_id + ": " + ex.what();
                    }
                    live_runs.fetch_sub(1, std::memory_order_relaxed);
                }
            },
            asio::use_future));
    }

    for (auto& f : fibers) f.get();
    host_pool.join();
    const auto r_t1 = now_ns();

    outcome.run_wall_ms                = static_cast<double>(r_t1 - r_t0) / 1e6;
    outcome.completed_runs             = completed.load();
    outcome.parked_runs                = parked.load();
    outcome.reprogrammed_runs          = reprogrammed.load();
    outcome.peak_live_runs             = peak_live.load();
    outcome.distinct_versions_admitted += reprogrammed.load();
    if (!rep_compile_ms.empty()) {
        outcome.reprogram_compile_p50_ms = percentile_ms(rep_compile_ms, 0.50);
        outcome.reprogram_replace_p50_ms = percentile_ms(rep_replace_ms, 0.50);
        outcome.reprogram_replace_p95_ms = percentile_ms(rep_replace_ms, 0.95);
    }

    outcome.mem_after_runs = read_memory_stats();
    trim_allocator();
    outcome.mem_after_trim = read_memory_stats();
    outcome.storage        = collect_storage_stats_live(*stores);

    // Explicitly tear down all runtime/catalog/store state before measuring post-teardown retention
    // and before cold-wake reopen.
    initial_versions.clear();
    handoff_table.reset();
    runtime.reset();
    catalog.reset();
    engines.reset();
    stores.reset();
    trim_allocator();
    outcome.mem_after_teardown = read_memory_stats();

#ifdef NEOGRAPH_R6_POSTGRES
    if (o.store == "postgres" || o.program_store == "postgres") {
        query_postgres_storage(resolve_postgres_url(o), outcome.storage);
    }
#endif

    // Cold wake phase for durable parked runs (reopening completely fresh stores, catalog & runtime).
    if (o.mode == "parked" && o.wake_sample > 0 && o.store != "memory" && failed_count.load() == 0) {
        auto wake_stores  = open_stores(o, sqlite_dir);
        auto wake_engines = std::make_shared<EngineGenerationCache>();
        auto wake_catalog =
            std::make_shared<ProgramCatalog>(CatalogConfig{wake_stores->programs, reg, wake_engines, kCompilerBuild});
        auto wake_runtime = std::make_unique<ProgramRuntime>(
            RuntimeConfig{wake_catalog, wake_stores->checkpoints, {}, wake_stores->transitions, o.threads});

        std::vector<double> wake_lat_ms;
        wake_lat_ms.reserve(parked_sample_indices.size());
        const auto w_t0 = now_ns();
        for (const auto idx : parked_sample_indices) {
            const auto& ps = parked_samples[idx];
            if (ps.run_id.empty()) {
                failed_count.fetch_add(1, std::memory_order_relaxed);
                if (first_error.empty()) first_error = "missing parked sample for idx=" + std::to_string(idx);
                continue;
            }
            try {
                const auto wt0 = now_ns();
                auto       wh  = wake_runtime->resume(
                    kOwner, ps.run_id, ProgramResume{json{{"approve", true}}, "wake-" + ps.run_id, {}, ps.pending_id});
                const auto wres = wh.wait();
                const auto wt1  = now_ns();
                const bool ok   = (wres.status() == ProgramTerminalStatus::Completed) &&
                                wres.output().is_object() &&
                                wres.output().value("value", "") == ("ok:" + ps.expected_path);
                if (!ok) {
                    failed_count.fetch_add(1, std::memory_order_relaxed);
                    if (first_error.empty()) {
                        first_error = "cold wake failed on " + ps.run_id + " status=" +
                                      std::to_string(static_cast<int>(wres.status())) +
                                      (wres.failure() ? (" " + wres.failure()->code + ": " + wres.failure()->message)
                                                      : (" output=" + wres.output().dump()));
                    }
                } else {
                    ++outcome.woken_runs;
                    wake_lat_ms.push_back(static_cast<double>(wt1 - wt0) / 1e6);
                }
            } catch (const std::exception& ex) {
                failed_count.fetch_add(1, std::memory_order_relaxed);
                if (first_error.empty()) first_error = "cold wake exception on " + ps.run_id + ": " + ex.what();
            }
        }
        const auto w_t1            = now_ns();
        outcome.cold_wake_total_ms = static_cast<double>(w_t1 - w_t0) / 1e6;
        if (!wake_lat_ms.empty()) {
            outcome.cold_wake_p50_ms = percentile_ms(wake_lat_ms, 0.50);
            outcome.cold_wake_p95_ms = percentile_ms(wake_lat_ms, 0.95);
            outcome.cold_wake_p99_ms = percentile_ms(wake_lat_ms, 0.99);
        }
        outcome.mem_after_wake = read_memory_stats();
        wake_runtime.reset();
        wake_catalog.reset();
        wake_engines.reset();
        wake_stores.reset();
        trim_allocator();
        outcome.mem_after_wake_teardown = read_memory_stats();
    }

    const std::uint64_t expected_done = static_cast<std::uint64_t>(o.runs);
    const bool counts_match =
        (o.mode == "parked")
            ? (outcome.parked_runs == expected_done &&
               ((o.store == "memory" || o.wake_sample == 0)
                    ? true
                    : outcome.woken_runs == std::min<std::uint64_t>(o.wake_sample, expected_done)))
            : (outcome.completed_runs == expected_done);
    outcome.check_ok     = (failed_count.load() == 0) && counts_match;
    outcome.error_detail = first_error;
    return outcome;
}

BenchOutcome run_tree(const Options& o) {
    BenchOutcome outcome;
    outcome.mem_start = read_memory_stats();

#ifdef NEOGRAPH_R6_POSTGRES
    if (o.store == "postgres" || o.program_store == "postgres") {
        verify_postgres_schema_empty(resolve_postgres_url(o));
    }
#endif

    std::filesystem::path sqlite_dir;
    if (o.store == "sqlite" || o.program_store == "sqlite") sqlite_dir = prepare_sqlite_run_dir(o);

    struct DirCleanup {
        bool                  enabled = false;
        std::filesystem::path dir;
        ~DirCleanup() {
            if (enabled && !dir.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(dir, ec);
            }
        }
    } cleanup{o.cleanup, sqlite_dir};

    // Compute per-level subtree budgets bottom-up so every parent holds its full subtree allocation.
    std::vector<std::uint64_t> sub_runs(o.depth + 1, 1);
    std::vector<RunBudget>     level_budgets(o.depth + 1);
    for (int d = static_cast<int>(o.depth); d >= 0; --d) {
        const auto du = static_cast<std::uint32_t>(d);
        if (du < o.depth) {
            sub_runs[du] = checked_add_u64(
                1ULL,
                checked_mul_u64(static_cast<std::uint64_t>(o.width), sub_runs[du + 1], "tree sub_runs"),
                "tree sub_runs");
        }
        RunBudget b;
        b.wall_time_ms           = checked_mul_u64(120'000ULL, sub_runs[du], "tree wall_time_ms");
        b.model_tokens           = sub_runs[du];
        b.monetary_microunits    = sub_runs[du];
        if (du == o.depth) {
            b.max_concurrency = 1;
        } else {
            const std::uint64_t needed = checked_mul_u64(
                static_cast<std::uint64_t>(o.width),
                static_cast<std::uint64_t>(level_budgets[du + 1].max_concurrency),
                "tree max_concurrency");
            if (needed > std::numeric_limits<std::uint32_t>::max())
                refuse("tree max_concurrency exceeds uint32_t range");
            b.max_concurrency = static_cast<std::uint32_t>(std::max<std::uint64_t>(o.width, needed));
        }
        const std::uint64_t ops_per = checked_add_u64(
            checked_mul_u64(static_cast<std::uint64_t>(o.history_steps), 2ULL, "tree ops"),
            checked_add_u64(
                16ULL,
                checked_mul_u64(static_cast<std::uint64_t>(o.width), 2ULL, "tree width ops"),
                "tree ops"),
            "tree ops");
        b.max_program_operations = checked_mul_u64(ops_per, sub_runs[du], "tree max_program_operations");
        const std::uint64_t steps_per = checked_add_u64(
            checked_mul_u64(static_cast<std::uint64_t>(o.history_steps), 4ULL, "tree core steps"),
            16ULL,
            "tree core steps");
        b.max_core_steps         = checked_mul_u64(steps_per, sub_runs[du], "tree max_core_steps");
        b.max_dynamic_compiles   = 0;
        b.max_child_depth        = o.depth - du;
        b.max_total_children     = sub_runs[du] - 1ULL;
        level_budgets[du]        = b;
    }

    const RunBudget   floor{1, 0, 0, 1, 1, 1, 0, 0, 0};
    const auto        reg           = make_registry();
    const auto        profile       = make_profile(reg);
    auto              policy_limits = limits_of(level_budgets[0]);
    policy_limits.max_dynamic_compiles = 1;
    const auto        policy        = make_policy(profile, policy_limits);
    const auto        comp_cfg = make_compiler_config();
    const json        ctx      = make_context_payload(o.context_bytes);

    auto stores   = open_stores(o, sqlite_dir);
    auto engines  = std::make_shared<EngineGenerationCache>();
    auto catalog  = std::make_shared<ProgramCatalog>(CatalogConfig{stores->programs, reg, engines, kCompilerBuild});
    auto bindings = std::make_shared<ChildBindings>();

    std::vector<std::vector<ProgramBundle>>  bundles(o.depth + 1);
    std::vector<std::vector<ProgramVersion>> versions(o.depth + 1);

    const auto c_t0 = now_ns();
    {
        ProgramCompiler compiler(reg, comp_cfg);
        for (int d = static_cast<int>(o.depth); d >= 0; --d) {
            const auto du = static_cast<std::uint32_t>(d);
            bundles[du].reserve(o.distinct_programs);
            versions[du].reserve(o.distinct_programs);
            for (std::uint32_t tpl = 0; tpl < o.distinct_programs; ++tpl) {
                auto bundle = compiler.compile(
                    ProgramSource::from_javascript(
                        "r6-tree-d" + std::to_string(du) + "-t" + std::to_string(tpl) + ".js",
                        tree_node_source(du, o.depth, o.width, tpl, o.max_in_flight)),
                    ProgramBudgetBounds{floor, level_budgets[du]});
                auto version = catalog->admit(bundle, ProgramAdmission{kOwner, profile, policy, {}});
                if (du < o.depth) {
                    link_tree_children(*bindings, version, du, tpl, bundles[du + 1], versions[du + 1], o.width,
                                       limits_of(level_budgets[du + 1]));
                }
                bundles[du].push_back(std::move(bundle));
                versions[du].push_back(std::move(version));
                ++outcome.distinct_versions_admitted;
            }
        }
    }
    const auto c_t1               = now_ns();
    outcome.compile_admit_ms      = static_cast<double>(c_t1 - c_t0) / 1e6;
    outcome.initial_versions_admitted = outcome.distinct_versions_admitted;
    outcome.mem_after_compile     = read_memory_stats();

    RuntimeConfig rcfg{catalog, stores->checkpoints, {}, stores->transitions, o.threads,
                       [bindings](std::string_view owner_scope, std::string_view parent_version_id,
                                  std::string_view binding_name) {
                           return bindings->resolve(owner_scope, parent_version_id, binding_name);
                       }};
    auto runtime = std::make_unique<ProgramRuntime>(std::move(rcfg));
    // Host starts 1 root invocation; ProgramRuntime drives the internal child tree bounded by max_in_flight per parent.
    outcome.peak_live_runs = 1;

    {
        json root_in{{"path", "r"}, {"steps", o.history_steps}};
        if (o.context_bytes > 0) root_in["ctx"] = ctx;

        const auto r_t0 = now_ns();
        auto       root = runtime->start(
            kOwner, versions[0][0], ProgramInvocation{std::move(root_in), level_budgets[0], "r6-tree-root", {}});
        const auto res  = root.wait();
        const auto r_t1 = now_ns();

        outcome.run_wall_ms = static_cast<double>(r_t1 - r_t0) / 1e6;
        const std::uint64_t expected_runs   = sub_runs[0];
        std::uint64_t       expected_leaves = 1;
        for (std::uint32_t d = 0; d < o.depth; ++d) {
            expected_leaves = checked_mul_u64(
                expected_leaves, static_cast<std::uint64_t>(o.width), "tree expected_leaves");
        }

        if (res.status() == ProgramTerminalStatus::Completed && res.output().is_object()) {
            const auto got_runs   = res.output().value("runs", std::uint64_t{0});
            const auto got_leaves = res.output().value("leaves", std::uint64_t{0});
            outcome.completed_runs = got_runs;
            outcome.check_ok       = (got_runs == expected_runs) && (got_leaves == expected_leaves);
            if (!outcome.check_ok) {
                outcome.error_detail = "tree count mismatch got_runs=" + std::to_string(got_runs) +
                                       " expected=" + std::to_string(expected_runs) +
                                       " got_leaves=" + std::to_string(got_leaves) +
                                       " expected_leaves=" + std::to_string(expected_leaves);
            }
        } else {
            outcome.error_detail = "tree failed status=" + std::to_string(static_cast<int>(res.status())) +
                                   (res.failure() ? (" " + res.failure()->code + ": " + res.failure()->message) : "");
        }
    }

    outcome.mem_after_runs = read_memory_stats();
    trim_allocator();
    outcome.mem_after_trim = read_memory_stats();
    outcome.storage        = collect_storage_stats_live(*stores);

    bundles.clear();
    versions.clear();
    runtime.reset();
    catalog.reset();
    bindings.reset();
    engines.reset();
    stores.reset();
    trim_allocator();
    outcome.mem_after_teardown = read_memory_stats();

#ifdef NEOGRAPH_R6_POSTGRES
    if (o.store == "postgres" || o.program_store == "postgres") {
        query_postgres_storage(resolve_postgres_url(o), outcome.storage);
    }
#endif
    return outcome;
}

json to_json_report(const Options& o, const BenchOutcome& out) {
    const std::uint64_t denom_runs = (o.mode == "parked") ? std::max<std::uint64_t>(1, out.parked_runs)
                                                          : std::max<std::uint64_t>(1, out.completed_runs);
    const double        ms_per_run = out.run_wall_ms / static_cast<double>(denom_runs);
    const double        runs_sec   = out.run_wall_ms > 0.0 ? (1000.0 * static_cast<double>(denom_runs) / out.run_wall_ms) : 0.0;
    const std::uint64_t init_v     = out.initial_versions_admitted;
    const double        compile_per_v_ms =
        init_v > 0 ? (out.compile_admit_ms / static_cast<double>(init_v)) : 0.0;
    const double        rss_per_v  = init_v > 0
                                         ? static_cast<double>(out.mem_after_compile.rss_kb > out.mem_start.rss_kb
                                                                   ? (out.mem_after_compile.rss_kb - out.mem_start.rss_kb)
                                                                   : 0) /
                                               static_cast<double>(init_v)
                                         : 0.0;
    const std::uint64_t peak_rss_kb = std::max({
        out.mem_start.peak_rss_kb,
        out.mem_after_compile.peak_rss_kb,
        out.mem_after_runs.peak_rss_kb,
        out.mem_after_trim.peak_rss_kb,
        out.mem_after_teardown.peak_rss_kb,
        out.mem_after_wake.peak_rss_kb,
        out.mem_after_wake_teardown.peak_rss_kb});
    json j{
        {"check_ok", out.check_ok},
        {"error", out.error_detail},
        {"mode", o.mode},
        {"store", o.store},
        {"program_store", o.program_store},
        {"write_format", o.write_format},
        {"runs", o.runs},
        {"depth", o.depth},
        {"width", o.width},
        {"max_in_flight", o.max_in_flight},
        {"threads", o.threads},
        {"distinct_programs", o.distinct_programs},
        {"history_steps", o.history_steps},
        {"context_bytes", o.context_bytes},
        {"reprogram_pct", o.reprogram_pct},
        {"wake_sample", o.wake_sample},
        {"completed_runs", out.completed_runs},
        {"parked_runs", out.parked_runs},
        {"woken_runs", out.woken_runs},
        {"reprogrammed_runs", out.reprogrammed_runs},
        {"peak_live_runs", out.peak_live_runs},
        {"initial_versions_admitted", init_v},
        {"distinct_versions_admitted", out.distinct_versions_admitted},
        {"compile_admit_ms", out.compile_admit_ms},
        {"compile_per_version_ms", compile_per_v_ms},
        {"run_wall_ms", out.run_wall_ms},
        {"ms_per_run", ms_per_run},
        {"runs_per_sec", runs_sec},
        {"reprogram_compile_p50_ms", out.reprogram_compile_p50_ms},
        {"reprogram_replace_p50_ms", out.reprogram_replace_p50_ms},
        {"reprogram_replace_p95_ms", out.reprogram_replace_p95_ms},
        {"cold_wake_p50_ms", out.cold_wake_p50_ms},
        {"cold_wake_p95_ms", out.cold_wake_p95_ms},
        {"cold_wake_p99_ms", out.cold_wake_p99_ms},
        {"cold_wake_total_ms", out.cold_wake_total_ms},
        {"rss_start_kb", out.mem_start.rss_kb},
        {"rss_after_compile_kb", out.mem_after_compile.rss_kb},
        {"rss_peak_kb", peak_rss_kb},
        {"rss_after_runs_kb", out.mem_after_runs.rss_kb},
        {"rss_after_trim_kb", out.mem_after_trim.rss_kb},
        {"rss_after_teardown_kb", out.mem_after_teardown.rss_kb},
        {"rss_after_wake_kb", out.mem_after_wake.rss_kb},
        {"rss_after_wake_teardown_kb", out.mem_after_wake_teardown.rss_kb},
        {"heap_after_compile_kb", out.mem_after_compile.heap_in_use_kb},
        {"heap_after_runs_kb", out.mem_after_runs.heap_in_use_kb},
        {"heap_after_teardown_kb", out.mem_after_teardown.heap_in_use_kb},
        {"heap_after_wake_kb", out.mem_after_wake.heap_in_use_kb},
        {"heap_after_wake_teardown_kb", out.mem_after_wake_teardown.heap_in_use_kb},
        {"rss_kb_per_version", rss_per_v},
        {"sqlite_total_bytes", out.storage.sqlite_total_bytes},
        {"sqlite_db_bytes", out.storage.sqlite_db_bytes},
        {"sqlite_wal_bytes", out.storage.sqlite_wal_bytes},
        {"sqlite_v3_rows", out.storage.sqlite_v3_rows},
        {"sqlite_total_rows", out.storage.sqlite_total_rows},
        {"postgres_total_bytes", out.storage.postgres_total_bytes},
        {"postgres_v3_rows", out.storage.postgres_v3_rows},
        {"postgres_total_rows", out.storage.postgres_total_rows},
    };
    return j;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const auto opts    = parse_options(argc, argv);
        const auto outcome = (opts.mode == "tree") ? run_tree(opts) : run_pool_or_parked(opts);
        std::cout << "R6_RESULT " << to_json_report(opts, outcome).dump() << "\n";
        return outcome.check_ok ? 0 : 1;
    } catch (const std::invalid_argument& e) {
        std::cerr << "refused: " << e.what() << "\n";
        return 2;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
}

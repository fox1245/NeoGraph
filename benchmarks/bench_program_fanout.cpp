// Durable fan-out benchmark: F children run to completion under a Program, on a fresh store per repetition.
//
//   --form full     the parent Program joins F child Program runs (each child has its own run record, relation row and
//                   lineage); the parent's JavaScript control source issues one `ng.all` over F `ng.spawn` members
//   --form matched  one Program run whose Core graph fans out to F parallel node invocations with `Send`
//
// The work of a child is trivial and deterministic: it writes "ok:<path>" to a channel. No model call, no sleep.
// Every value comes from the command line (see usage()) or from a named default below that the earlier probe
// rigs also used. The executable prints one line per repetition and one summary line:
//
//   DEPTH_RESULT {json}     one repetition (the prefix is the one of the earlier probe rigs, so that their drivers and
//                           analysis scripts can read these lines)
//   DEPTH_SUMMARY {json}    the repetitions of this process
//
// It is a diagnostic, not a gate: the exit code says whether the result check held in every repetition (0), failed
// in one (1), or the arguments or the environment were refused (2). It is never run for timing on a machine that
// other work shares.
#include <neograph/graph/engine.h>
#include <neograph/graph/node.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/neograph.h>
#include <neograph/program/program.h>
#include <neograph/program/store.h>
#include <neograph/program/transition_store.h>

#include "memory_transition_store_shadow.h"
#ifdef NEOGRAPH_FANOUT_SQLITE
#include <neograph/graph/sqlite_checkpoint.h>
#include <neograph/program/sqlite_store.h>
#include <neograph/program/sqlite_transition_store.h>

#include "publication_queue.h"
#include "sqlite_v3_store_shadow.h"

#include <sqlite3.h>
#endif
#ifdef NEOGRAPH_FANOUT_POSTGRES
#include <neograph/graph/postgres_checkpoint.h>
#include <neograph/program/postgres_store.h>
#include <neograph/program/postgres_transition_store.h>

#include "postgres_v3_seed.h"
#include "postgres_v3_source.h"
#endif

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {
using neograph::json;
using namespace neograph::graph;
using namespace neograph::program;
using Clock = std::chrono::steady_clock;

// ---------------------------------------------------------------------------------------------------------------------
// Options
// ---------------------------------------------------------------------------------------------------------------------

// The owner scope the benchmark's Programs, runs and child bindings belong to.
constexpr const char* kOwner = "fanout-bench";
// The compiler build identity the catalog and the compiler agree on.
constexpr const char* kCompilerBuild = "fanout-bench/v1";

// The per-run budget shape of the earlier probe rigs. A child run's own limits are `base`; the parent's limits add F
// times the child's. Every field can be changed with --budget <name>=<value>.
struct BudgetBase {
    std::uint64_t own_wall_ms           = 100000;
    std::uint64_t model_tokens          = 10;
    std::uint64_t monetary_microunits   = 7;
    std::uint64_t program_operations    = 16;
    std::uint64_t operations_per_child  = 4;
    std::uint64_t core_steps            = 8;
    std::uint64_t dynamic_compiles      = 1;
    // The Core step limit of the matched form's single run (the earlier probe rig's value).
    std::uint64_t matched_core_steps    = 4096;
};

// The busy timeout of SqliteCheckpointStore's one-argument constructor, for the constructor that takes the queue.
constexpr std::chrono::milliseconds kCoreStoreBusyTimeout{5000};

struct Options {
    std::string   form = "full";
    std::string   store = "memory";
    std::string   program_store = "memory";
    std::uint32_t fanout = 16;
    std::uint32_t repetitions = 1;
    std::uint32_t threads = 4;
    // 0: the store's own default format.
    std::int64_t  write_format = 0;
    std::string   data_dir;
    std::string   postgres_url_env = "NEOGRAPH_FANOUT_POSTGRES_URL";
    std::uint64_t payload_bytes = 0;
    std::uint64_t timeout_s = 600;
    std::uint32_t max_concurrency = 4;  // the Core concurrency grant of the matched form
    // The SQLite Core checkpoint store's commit queue. Unless a flag names it, the store is opened as a host opens it
    // (its constructor's defaults: the queue with its default caps); 0 members turns the queue off.
    bool          core_queue_named   = false;
#ifdef NEOGRAPH_FANOUT_SQLITE
    std::uint64_t core_queue_members = SqliteCheckpointStore::CommitQueueOptions::kDefaultMaxBatchMembers;
    std::uint64_t core_queue_bytes   = SqliteCheckpointStore::CommitQueueOptions::kDefaultMaxBatchBytes;
#else
    std::uint64_t core_queue_members = 0;
    std::uint64_t core_queue_bytes   = 0;
#endif
    bool          core_queue_off() const { return core_queue_named && core_queue_members == 0; }
    bool          cleanup = false;
    // The PostgreSQL store records what its read pipelines and its writes' first batches send, and the output counts
    // their statements by kind (in a build for tests only; the recording costs time, so a timed run leaves it off).
    bool          postgres_statement_kinds = false;
    BudgetBase    budget;
    // The SQLite Program store's commit queue: 0 members means absent (every publication commits alone).
    std::uint64_t program_queue_members = 0;
    std::uint64_t program_queue_bytes   = std::uint64_t{1} << 24;
};

[[noreturn]] void refuse(const std::string& message) { throw std::invalid_argument(message); }

std::uint64_t number(const std::string& name, const std::string& value) {
    std::uint64_t result = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (error != std::errc{} || end != value.data() + value.size() || value.empty())
        refuse("option " + name + " needs a non-negative integer, got '" + value + "'");
    return result;
}

std::uint32_t number32(const std::string& name, const std::string& value) {
    const auto parsed = number(name, value);
    if (parsed > 0xffffffffULL) refuse("option " + name + " is out of range");
    return static_cast<std::uint32_t>(parsed);
}

void usage(std::ostream& out) {
    out << "usage: bench_program_fanout --form full|matched --fanout F --store memory|sqlite|postgres [options]\n"
           "  --form full|matched     full: F child Program runs joined by the parent; matched: one run, Core Send fan-out\n"
           "  --fanout F              number of children (>= 1)\n"
           "  --repetitions N         runs, each on a fresh store (default 1)\n"
           "  --store S               memory, sqlite or postgres\n"
           "  --program-store S       memory, sqlite or postgres (default memory; catalog/bundle/version store)\n"
           "  --write-format 2|3      write format of the transition store (default: the store's own)\n"
           "  --data-dir DIR          parent directory of the SQLite files; every repetition gets its own new subdirectory\n"
           "  --threads N             scheduler threads of the Program runtime (default 4)\n"
           "  --postgres-url-env NAME environment variable holding the connection string (default NEOGRAPH_FANOUT_POSTGRES_URL);\n"
           "                          repetition k uses NAME_k when it is set; several repetitions need NAME_1..NAME_N, each\n"
           "                          naming an empty database (the store creates its tables in it)\n"
           "  --payload-bytes N       full form: a message-like context of about N bytes travels to every child (default 0)\n"
           "  --max-concurrency N     matched form: concurrency grant of the Core run (default 4)\n"
           "  --core-commit-queue N   SQLite store: the Core checkpoint store queues concurrent writes into shared\n"
           "                          transactions of at most N writes; 0: no queue (default: the store as a host\n"
           "                          opens it, with the queue and its default caps)\n"
           "  --core-commit-queue-bytes N  the queue's byte cap per transaction (default: the store's default cap)\n"
           "  --timeout-s N           a repetition that has not ended after N seconds is reported as a hang (default 600)\n"
           "  --cleanup 0|1           1: delete the repetition's own SQLite directory after its counters were read\n"
           "  --program-commit-queue N  SQLite store at write format 3: the Program transition store queues concurrent\n"
           "                          publications into shared transactions of at most N members (default 0: no queue)\n"
           "  --program-commit-queue-bytes N  the queue's byte cap per transaction (default 16777216)\n"
           "  --postgres-statement-kinds 0|1  1: count the PostgreSQL store's read and write-seed statements by kind\n"
           "                          (a build with tests only; it records every pipeline, so a timed run leaves it 0)\n"
           "  --budget NAME=VALUE     own_wall_ms, model_tokens, monetary_microunits, program_operations,\n"
           "                          operations_per_child, core_steps, dynamic_compiles, matched_core_steps (the earlier\n"
           "                          probe's values by default)\n";
}

Options parse_options(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string name = argv[i];
        if (name == "--help" || name == "-h") {
            usage(std::cout);
            std::exit(0);
        }
        if (++i >= argc) refuse("option needs a value: " + name);
        const std::string value = argv[i];
        if (name == "--form") o.form = value;
        else if (name == "--store") o.store = value;
        else if (name == "--program-store") o.program_store = value;
        else if (name == "--fanout") o.fanout = number32(name, value);
        else if (name == "--repetitions") o.repetitions = number32(name, value);
        else if (name == "--threads") o.threads = number32(name, value);
        else if (name == "--write-format") o.write_format = static_cast<std::int64_t>(number(name, value));
        else if (name == "--data-dir") o.data_dir = value;
        else if (name == "--postgres-url-env") o.postgres_url_env = value;
        else if (name == "--payload-bytes") o.payload_bytes = number(name, value);
        else if (name == "--max-concurrency") o.max_concurrency = number32(name, value);
        else if (name == "--core-commit-queue") {
            o.core_queue_members = number(name, value);
            o.core_queue_named   = true;
        } else if (name == "--core-commit-queue-bytes") {
            o.core_queue_bytes = number(name, value);
            o.core_queue_named = true;
        }
        else if (name == "--timeout-s") o.timeout_s = number(name, value);
        else if (name == "--cleanup") o.cleanup = number(name, value) != 0;
        else if (name == "--program-commit-queue") o.program_queue_members = number(name, value);
        else if (name == "--program-commit-queue-bytes") o.program_queue_bytes = number(name, value);
        else if (name == "--postgres-statement-kinds") o.postgres_statement_kinds = number(name, value) != 0;
        else if (name == "--budget") {
            const auto eq = value.find('=');
            if (eq == std::string::npos) refuse("--budget needs NAME=VALUE");
            const std::string key = value.substr(0, eq);
            const auto        amount = number("--budget " + key, value.substr(eq + 1));
            const std::unordered_map<std::string, std::uint64_t*> fields{
                {"own_wall_ms", &o.budget.own_wall_ms},
                {"model_tokens", &o.budget.model_tokens},
                {"monetary_microunits", &o.budget.monetary_microunits},
                {"program_operations", &o.budget.program_operations},
                {"operations_per_child", &o.budget.operations_per_child},
                {"core_steps", &o.budget.core_steps},
                {"dynamic_compiles", &o.budget.dynamic_compiles},
                {"matched_core_steps", &o.budget.matched_core_steps}};
            const auto found = fields.find(key);
            if (found == fields.end()) refuse("unknown budget field: " + key);
            *found->second = amount;
        } else {
            refuse("unknown option: " + name);
        }
    }
    if (o.form != "full" && o.form != "matched") refuse("--form must be full or matched");
    if (o.store != "memory" && o.store != "sqlite" && o.store != "postgres")
        refuse("--store must be memory, sqlite or postgres");
    if (o.program_store != "memory" && o.program_store != "sqlite" && o.program_store != "postgres")
        refuse("--program-store must be memory, sqlite or postgres");
    if (o.fanout == 0) refuse("--fanout must be at least 1");
    if (o.repetitions == 0) refuse("--repetitions must be at least 1");
    if (o.threads == 0) refuse("--threads must be at least 1");
    if (o.max_concurrency == 0) refuse("--max-concurrency must be at least 1");
    if (o.write_format != 0 && o.write_format != 2 && o.write_format != 3) refuse("--write-format must be 2 or 3");
    if (o.store == "sqlite" && o.data_dir.empty()) refuse("--store sqlite needs --data-dir");
    if (o.program_store == "sqlite" && o.data_dir.empty()) refuse("--program-store sqlite needs --data-dir");
    if (o.core_queue_named && o.store != "sqlite") refuse("--core-commit-queue applies to --store sqlite only");
    if (o.core_queue_named && !o.core_queue_off() && o.core_queue_bytes == 0)
        refuse("--core-commit-queue-bytes must be at least 1");
    if (o.form == "matched" && o.payload_bytes != 0) refuse("--payload-bytes applies to the full form only");
#ifdef NEOGRAPH_FANOUT_SQLITE
    const std::int64_t effective_sqlite_wf =
        o.write_format != 0 ? o.write_format : SQLiteProgramTransitionStore::default_write_format();
#else
    const std::int64_t effective_sqlite_wf = o.write_format;
#endif
    if (o.program_queue_members != 0 && (o.store != "sqlite" || effective_sqlite_wf != 3))
        refuse("--program-commit-queue applies to --store sqlite at write format 3 only");
    if (o.program_queue_members != 0 && o.program_queue_bytes == 0)
        refuse("--program-commit-queue-bytes must be at least 1");
#ifndef NEOGRAPH_FANOUT_SQLITE
    if (o.store == "sqlite" || o.program_store == "sqlite") refuse("this build has no SQLite stores");
#endif
#ifndef NEOGRAPH_FANOUT_POSTGRES
    if (o.store == "postgres" || o.program_store == "postgres") refuse("this build has no PostgreSQL stores");
#endif
    return o;
}

// ---------------------------------------------------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------------------------------------------------

std::int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

std::uint64_t peak_rss_kb() {
    std::ifstream in("/proc/self/status");
    std::string   key;
    while (in >> key) {
        if (key == "VmHWM:") {
            std::uint64_t value = 0;
            in >> value;
            return value;
        }
        in.ignore(4096, '\n');
    }
    return 0;
}

double median(std::vector<double> values) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const auto n = values.size();
    return n % 2 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2.0;
}

// Waits for the run on a helper thread so that a hang can be reported. The future joins its thread when it is destroyed
// on the normal path; a run that does not end makes the caller leave the process (see run_repetition).
std::optional<ProgramResult> wait_result(const ProgramHandle& handle, std::chrono::seconds timeout) {
    auto future = std::async(std::launch::async, [handle] { return handle.wait(); });
    if (future.wait_for(timeout) != std::future_status::ready) {
        // Not joinable without waiting for the run: the process ends in the caller; leak the future's state.
        new auto(std::move(future));
        return std::nullopt;
    }
    return future.get();
}

// ---------------------------------------------------------------------------------------------------------------------
// The nodes: trivial and deterministic
// ---------------------------------------------------------------------------------------------------------------------

std::atomic<std::uint64_t> g_work_calls{0};

class WorkNode final : public GraphNode {
public:
    explicit WorkNode(std::string name) : name_(std::move(name)) {}
    asio::awaitable<NodeOutput> run(NodeInput input) override {
        ++g_work_calls;
        const std::string path = input.state.get("path").get<std::string>();
        NodeOutput        output;
        output.writes.push_back(ChannelWrite{"value", "ok:" + path});
        co_return output;
    }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

class SetupNode final : public GraphNode {
public:
    explicit SetupNode(std::string name) : name_(std::move(name)) {}
    asio::awaitable<NodeOutput> run(NodeInput) override {
        NodeOutput output;
        output.writes.push_back(ChannelWrite{"setup", "ok"});
        co_return output;
    }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

// Emits `fanout` Sends to the work node, each with its own path.
class FanNode final : public GraphNode {
public:
    FanNode(std::string name, json config) : name_(std::move(name)), config_(std::move(config)) {}
    asio::awaitable<NodeOutput> run(NodeInput input) override {
        const std::string path   = input.state.get("path").get<std::string>();
        const auto        fanout = config_.value("fanout", 0U);
        NodeOutput        output;
        output.sends.reserve(fanout);
        for (unsigned i = 0; i < fanout; ++i)
            output.sends.push_back(Send{"work", json{{"path", path + "." + std::to_string(i)}}});
        co_return output;
    }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
    json        config_;
};

ExecutableManifest manifest(ExecutableKind kind, std::string name, char id) {
    ExecutableManifest m{{kind, std::move(name), "1.0.0", "sha256:" + std::string(64, id)},
                         EffectMode::Brokered,
                         "attestation:fanout-bench",
                         {},
                         {},
                         {}};
    m.execution_guarantee = ExecutionGuarantee::Unmanaged;
    return m;
}

RegistrySnapshot registry() {
    RegistrySnapshotBuilder builder;
    builder.add_node(
        manifest(ExecutableKind::Node, "fanout-work", 'a'),
        [](const std::string& name, const json&, const NodeContext&) { return std::make_unique<WorkNode>(name); },
        json{{"type", "object"}},
        json{{"reads", json::array({"path"})}, {"writes", json::array({"value"})}, {"exports", json::array({"value"})}});
    builder.add_node(
        manifest(ExecutableKind::Node, "fanout-setup", 'b'),
        [](const std::string& name, const json&, const NodeContext&) { return std::make_unique<SetupNode>(name); },
        json{{"type", "object"}}, json{{"reads", json::array({"path"})}, {"writes", json::array({"setup"})}});
    builder.add_node(
        manifest(ExecutableKind::Node, "fanout-fan", 'c'),
        [](const std::string& name, const json& config, const NodeContext&) {
            return std::make_unique<FanNode>(name, config);
        },
        json{{"type", "object"}}, json{{"reads", json::array({"path"})}});
    builder.add_reducer(manifest(ExecutableKind::Reducer, "fanout-append", 'd'),
                        [](const json& current, const json& incoming) {
                            json merged = current.is_array() ? current : json::array();
                            if (incoming.is_array()) {
                                for (const auto& item : incoming) merged.push_back(item);
                            } else {
                                merged.push_back(incoming);
                            }
                            return merged;
                        });
    builder.add_reducer(manifest(ExecutableKind::Reducer, "fanout-overwrite", 'e'),
                        [](const json&, const json& incoming) { return json(incoming); });
    return std::move(builder).build();
}

// ---------------------------------------------------------------------------------------------------------------------
// Budgets and Program sources
// ---------------------------------------------------------------------------------------------------------------------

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

// A leaf child run: its own limits only.
RunBudget child_budget(const Options& o) {
    RunBudget b;
    b.wall_time_ms           = o.budget.own_wall_ms;
    b.model_tokens           = o.budget.model_tokens;
    b.monetary_microunits    = o.budget.monetary_microunits;
    b.max_concurrency        = 1;
    b.max_program_operations = o.budget.program_operations + o.budget.operations_per_child * o.fanout;
    b.max_core_steps         = o.budget.core_steps;
    b.max_dynamic_compiles   = o.budget.dynamic_compiles;
    b.max_child_depth        = 0;
    b.max_total_children     = 0;
    return b;
}

// The parent of F leaf children: its own limits plus F times the child's.
RunBudget parent_budget(const Options& o) {
    const RunBudget c = child_budget(o);
    const auto      f = static_cast<std::uint64_t>(o.fanout);
    RunBudget       b;
    b.wall_time_ms           = o.budget.own_wall_ms + f * c.wall_time_ms;
    b.model_tokens           = o.budget.model_tokens + f * c.model_tokens;
    b.monetary_microunits    = o.budget.monetary_microunits + f * c.monetary_microunits;
    b.max_concurrency        = static_cast<std::uint32_t>(std::max<std::uint64_t>(1U, f * c.max_concurrency));
    b.max_program_operations = c.max_program_operations + f * c.max_program_operations;
    b.max_core_steps         = o.budget.core_steps + f * c.max_core_steps;
    b.max_dynamic_compiles   = o.budget.dynamic_compiles + f * c.max_dynamic_compiles;
    b.max_child_depth        = 1;
    b.max_total_children     = f;
    return b;
}

// The Core run of the matched form: one Program run, one Core graph.
RunBudget matched_budget(const Options& o) {
    RunBudget b;
    b.wall_time_ms           = o.budget.own_wall_ms;
    b.model_tokens           = 0;
    b.monetary_microunits    = 0;
    b.max_concurrency        = o.max_concurrency;
    b.max_program_operations = 1;
    b.max_core_steps         = o.budget.matched_core_steps;
    b.max_dynamic_compiles   = 0;
    b.max_child_depth        = 0;
    b.max_total_children     = 0;
    return b;
}

// A message-like history of about `bytes` bytes (alternating user and assistant messages of about 600 characters built
// from a fixed vocabulary by a fixed linear congruential sequence, so that every run gets the same history).
json make_context(std::uint64_t bytes) {
    static const std::vector<std::string> words{
        "plan", "tool",  "result", "file",   "search", "answer", "step",   "context", "model", "token",
        "budget", "child", "branch", "merge", "review", "patch",  "test",   "cache",   "index", "query",
        "node", "graph", "state",  "write",  "read",   "check",  "retry",  "commit",  "digest", "object",
        "ref",  "thread", "run",   "event",  "chain",  "scope",  "owner",  "policy",  "limit", "quota"};
    json          out = json::array();
    std::uint64_t x = 88172645463325252ULL, total = 0;
    for (unsigned i = 0; total < bytes; ++i) {
        std::string text;
        while (text.size() < 600) {
            x = x * 6364136223846793005ULL + 1442695040888963407ULL;
            text += words[(x >> 33) % words.size()];
            text += ' ';
        }
        out.push_back(json{{"role", i % 2 ? "assistant" : "user"}, {"content", text}});
        total += text.size() + 30;
    }
    return out;
}

// The leaf child: one Core call on a one-node graph, returns {leaves: 1, path, value}.
std::string child_source(bool with_context) {
    std::ostringstream src;
    src << "export function define() {\n  const g = ng.graph('main');\n"
        << "  g.channel('path', {reducer: 'fanout-overwrite', initial: ''});\n"
        << "  g.channel('value', {reducer: 'fanout-overwrite', initial: ''});\n"
        << (with_context ? "  g.channel('ctx', {reducer: 'fanout-overwrite', initial: []});\n" : "")
        << "  g.node('n', {type: 'fanout-work'});\n  g.entry('n'); g.exit('n');\n  return g;\n}\n"
        << "export function* main(input) {\n"
        << "  const own = yield ng.callCore('main', {path: input.path" << (with_context ? ", ctx: input.ctx" : "")
        << "}, 'child:core');\n"
        << "  return {path: input.path, leaves: 1, value: own.value};\n}\n";
    return src.str();
}

// The parent: one `ng.all` over F awaited spawns, max_in_flight = F; returns {results, leaves}.
std::string parent_source(const Options& o) {
    const bool        with_context = o.payload_bytes > 0;
    const auto        await_ms     = o.timeout_s * 1000;
    std::ostringstream src;
    src << "export function define() {\n  const g = ng.graph('main');\n"
        << "  g.channel('path', {reducer: 'fanout-overwrite', initial: ''});\n"
        << "  g.channel('value', {reducer: 'fanout-overwrite', initial: ''});\n"
        << "  g.node('n', {type: 'fanout-work'});\n  g.entry('n'); g.exit('n');\n  return g;\n}\n"
        << "export function* main(input) {\n"
        << "  const own = yield ng.callCore('main', {path: input.path}, 'parent:core');\n";
    if (with_context)
        src << "  const next = input.ctx.concat([{role: 'assistant', content: 'result from ' + input.path + ': ' + 'abcdefghij'.repeat(24)}]);\n";
    src << "  const rs = yield ng.all([\n";
    for (unsigned i = 0; i < o.fanout; ++i) {
        src << "    ng.await(ng.spawn('child_" << i << "', {path: input.path + '." << i << "'"
            << (with_context ? ", ctx: next" : "") << "}, 's" << i << "'), " << await_ms << ", 'a" << i << "')"
            << (i + 1 < o.fanout ? "," : "") << "\n";
    }
    src << "  ], {max_in_flight: " << o.fanout << "}, 'all');\n"
        << "  let leaves = 0;\n  for (const r of rs) { leaves += r.leaves; }\n"
        << "  return {path: input.path, results: rs.length, leaves: leaves};\n}\n";
    return src.str();
}

json matched_document(const Options& o, const RunBudget& b) {
    const json channels{{"path", json{{"reducer", "fanout-overwrite"}, {"initial", ""}}},
                        {"setup", json{{"reducer", "fanout-overwrite"}, {"initial", ""}}},
                        {"value", json{{"reducer", "fanout-append"}, {"initial", json::array()}}}};
    const json nodes{{"setup", json{{"type", "fanout-setup"}}},
                     {"fan", json{{"type", "fanout-fan"}, {"fanout", o.fanout}}},
                     {"work", json{{"type", "fanout-work"}}}};
    const json edges = json::array({json{{"from", "__start__"}, {"to", "setup"}}, json{{"from", "setup"}, {"to", "fan"}},
                                    json{{"from", "fan"}, {"to", "__end__"}}, json{{"from", "work"}, {"to", "__end__"}}});
    const json definition{{"schema_version", 1}, {"name", "main"},   {"channels", channels},
                          {"nodes", nodes},      {"edges", edges},   {"conditional_edges", json::array()}};
    const auto requirement = [](const char* resource, std::uint64_t minimum, std::uint64_t maximum) {
        return json{{"resource", resource}, {"minimum", minimum}, {"maximum", maximum}};
    };
    return json{{"program_schema_version", 1},
                {"input_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
                {"output_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
                {"root", json{{"op", "call_core"}, {"name", "main"}, {"definition", definition}}},
                {"declared_budget_requirements",
                 json::array({requirement("wall_time_ms", 1, b.wall_time_ms), requirement("model_tokens", 0, b.model_tokens),
                              requirement("monetary_microunits", 0, b.monetary_microunits),
                              requirement("max_concurrency", 1, b.max_concurrency),
                              requirement("max_program_operations", 1, b.max_program_operations),
                              requirement("max_core_steps", 1, b.max_core_steps),
                              requirement("max_dynamic_compiles", 0, b.max_dynamic_compiles),
                              requirement("max_child_depth", 0, b.max_child_depth),
                              requirement("max_total_children", 0, b.max_total_children)})}};
}

// ---------------------------------------------------------------------------------------------------------------------
// Stores of one repetition and their own counters
// ---------------------------------------------------------------------------------------------------------------------

#ifdef NEOGRAPH_FANOUT_SQLITE
struct CommitCounters {
    std::atomic<std::uint64_t> commits{0};
    std::atomic<std::uint64_t> rollbacks{0};
};
int on_commit(void* context) {
    static_cast<CommitCounters*>(context)->commits.fetch_add(1, std::memory_order_relaxed);
    return 0;
}
void on_rollback(void* context) { static_cast<CommitCounters*>(context)->rollbacks.fetch_add(1, std::memory_order_relaxed); }
#endif

// Nothing in this struct moves after it is built: the hooks of the SQLite connection point into it.
struct Stores {
    Stores() = default;
    Stores(const Stores&) = delete;
    Stores& operator=(const Stores&) = delete;

#ifdef NEOGRAPH_FANOUT_SQLITE
    CommitCounters hook_counters;
#endif
    std::shared_ptr<ProgramStore>           programs;
    std::shared_ptr<CheckpointStore>        checkpoints;
    std::shared_ptr<ProgramTransitionStore> transitions;
#ifdef NEOGRAPH_FANOUT_SQLITE
    std::shared_ptr<SQLiteProgramTransitionStore> sqlite;
    std::shared_ptr<SqliteCheckpointStore>        sqlite_core;
#endif
#ifdef NEOGRAPH_FANOUT_POSTGRES
    std::shared_ptr<PostgreSQLProgramTransitionStore> postgres;
#endif
    std::filesystem::path directory;  // the repetition's own SQLite directory (empty for the other stores)
    std::filesystem::path database;
    std::filesystem::path catalog_database;

    // Values read just before the run starts; the counters in the output are the differences to these.
    std::uint64_t core_transactions_before = 0, core_statements_before = 0;
    std::uint64_t program_lock_waits_before = 0, program_lock_wait_ns_before = 0, program_preparations_before = 0;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    std::uint64_t batch_members_before = 0, batch_stored_hints_before = 0, batch_hints_one_by_one_before = 0,
                  batch_stored_hints_not_one_by_one_before = 0;
#endif
    std::uint64_t postgres_statements_before = 0, postgres_syncs_before = 0;
#ifdef NEOGRAPH_FANOUT_POSTGRES
    // What the transition store sent on its connection and did with kept frames, read just before the run.
    neograph::program::detail::PostgresStoreTestAccess::StoreCounters postgres_counters_before{};
    std::uint64_t postgres_read_pipelines_before = 0, postgres_read_retries_before = 0, postgres_read_misses_before = 0;
#endif
};

#ifdef NEOGRAPH_FANOUT_POSTGRES
std::string resolve_postgres_url(const Options& o, std::uint32_t repetition) {
    const std::string indexed = o.postgres_url_env + "_" + std::to_string(repetition);
    const char*       url     = std::getenv(indexed.c_str());
    if (url == nullptr || *url == '\0') {
        if (o.repetitions != 1)
            refuse("several repetitions on PostgreSQL need " + o.postgres_url_env + "_1 .. " + o.postgres_url_env +
                   "_" + std::to_string(o.repetitions) + ", one empty database each");
        url = std::getenv(o.postgres_url_env.c_str());
    }
    if (url == nullptr || *url == '\0') refuse("the environment variable " + o.postgres_url_env + " is not set");
    return url;
}
#endif

std::unique_ptr<Stores> open_stores(const Options& o, std::uint32_t repetition) {
    auto stores = std::make_unique<Stores>();
    if (o.store == "sqlite" || o.program_store == "sqlite") {
#ifdef NEOGRAPH_FANOUT_SQLITE
        const std::filesystem::path parent = o.data_dir;
        std::filesystem::create_directories(parent);
        const std::string leaf = o.form + "-" + o.store + "-f" + std::to_string(o.fanout) + "-wf" +
                                 (o.write_format ? std::to_string(o.write_format) : std::string("default")) +
                                 (o.program_store != "memory" ? "-ps-" + o.program_store : std::string()) +
                                 (o.core_queue_named ? "-q" + std::to_string(o.core_queue_members) : std::string()) +
                                 (o.program_queue_members ? "-pq" + std::to_string(o.program_queue_members)
                                                          : std::string()) +
                                 "-r" + std::to_string(repetition);
        stores->directory = parent / leaf;
        // A repetition runs on a store that did not exist: an existing directory is refused, never reused.
        if (!std::filesystem::create_directory(stores->directory))
            refuse("the data directory of this repetition already exists: " + stores->directory.string());
#endif
    }

    try {
        if (o.program_store == "memory") {
            stores->programs = std::make_shared<InMemoryProgramStore>();
        } else if (o.program_store == "sqlite") {
#ifdef NEOGRAPH_FANOUT_SQLITE
            stores->catalog_database = stores->directory / "program_catalog.db";
            stores->programs         = std::make_shared<SQLiteProgramStore>(stores->catalog_database.string());
#endif
        } else {
#ifdef NEOGRAPH_FANOUT_POSTGRES
            stores->programs = std::make_shared<PostgreSQLProgramStore>(resolve_postgres_url(o, repetition));
#endif
        }

        if (o.store == "memory") {
            stores->checkpoints = std::make_shared<InMemoryCheckpointStore>();
            neograph::program::detail::InMemoryStoreShadowAccess::InternalOptions store_options;
            if (o.write_format) store_options.write_format = o.write_format;
            stores->transitions =
                neograph::program::detail::InMemoryStoreShadowAccess::make_shared_store(store_options);
        } else if (o.store == "sqlite") {
#ifdef NEOGRAPH_FANOUT_SQLITE
            stores->database = stores->directory / "fanout.db";
            SQLiteProgramTransitionStore::Options store_options;
            if (o.write_format) store_options.write_format = o.write_format;
            if (o.program_queue_members != 0)
                store_options.commit_queue = SQLiteProgramTransitionStore::Options::CommitQueueOptions{
                    static_cast<std::size_t>(o.program_queue_members), static_cast<std::size_t>(o.program_queue_bytes)};
            stores->sqlite      = std::make_shared<SQLiteProgramTransitionStore>(stores->database.string(), store_options);
            if (!o.core_queue_named) {
                stores->sqlite_core = std::make_shared<SqliteCheckpointStore>(stores->database.string());
            } else {
                auto core_queue = SqliteCheckpointStore::CommitQueueOptions::off();
                if (!o.core_queue_off()) {
                    core_queue                   = SqliteCheckpointStore::CommitQueueOptions{};
                    core_queue.max_batch_members = static_cast<std::size_t>(o.core_queue_members);
                    core_queue.max_batch_bytes   = static_cast<std::size_t>(o.core_queue_bytes);
                }
                stores->sqlite_core = std::make_shared<SqliteCheckpointStore>(
                    stores->database.string(), kCoreStoreBusyTimeout, SqliteCheckpointStore::WriteGuard{},
                    SqliteCheckpointStore::RaiseGuard{}, core_queue);
            }
            stores->transitions = stores->sqlite;
            stores->checkpoints = stores->sqlite_core;
            // The program store's connection: count its commits and rollbacks (a read-only observer; the store does not
            // use commit hooks itself).
            sqlite3* handle = neograph::program::detail::SqliteStoreShadowAccess::database_handle(*stores->sqlite);
            if (handle != nullptr) {
                sqlite3_commit_hook(handle, on_commit, &stores->hook_counters);
                sqlite3_rollback_hook(handle, on_rollback, &stores->hook_counters);
            }
#endif
        } else {
#ifdef NEOGRAPH_FANOUT_POSTGRES
            const std::string url = resolve_postgres_url(o, repetition);
            PostgreSQLProgramTransitionStore::Options store_options;
            if (o.write_format) store_options.write_format = o.write_format;
            stores->postgres    = std::make_shared<PostgreSQLProgramTransitionStore>(url, store_options);
#if defined(NEOGRAPH_PROGRAM_TESTING)
            if (o.postgres_statement_kinds) {
                neograph::program::detail::PostgresStoreTestAccess::record_v3_reads(*stores->postgres, true);
            }
#endif
            stores->checkpoints = std::make_shared<PostgresCheckpointStore>(url);
            stores->transitions = stores->postgres;
#endif
        }
    } catch (...) {
        if (o.cleanup && !stores->directory.empty()) {
            std::error_code ec;
#ifdef NEOGRAPH_FANOUT_POSTGRES
            stores->postgres.reset();
#endif
#ifdef NEOGRAPH_FANOUT_SQLITE
            stores->sqlite_core.reset();
            stores->sqlite.reset();
#endif
            stores->transitions.reset();
            stores->checkpoints.reset();
            stores->programs.reset();
            std::filesystem::remove_all(stores->directory, ec);
        }
        throw;
    }
    return stores;
}

void snapshot_before(Stores& stores) {
#ifdef NEOGRAPH_FANOUT_SQLITE
    if (stores.sqlite) {
        neograph::program::detail::SqliteStoreShadowAccess::reset_statement_count(*stores.sqlite);
#if defined(NEOGRAPH_PROGRAM_TESTING)
        const auto contention = neograph::program::detail::SqliteStoreShadowAccess::store_lock_contention(*stores.sqlite);
        stores.program_lock_waits_before   = contention.waits;
        stores.program_lock_wait_ns_before = contention.waited_ns;
        stores.program_preparations_before =
            neograph::program::detail::SqliteStoreShadowAccess::publication_preparations(*stores.sqlite);
        const auto hints = neograph::program::detail::SqliteStoreShadowAccess::batch_hint_counts(*stores.sqlite);
        stores.batch_members_before                     = hints.members;
        stores.batch_stored_hints_before                = hints.with_a_stored_hint;
        stores.batch_hints_one_by_one_before            = hints.with_a_hint_one_by_one;
        stores.batch_stored_hints_not_one_by_one_before = hints.stored_hint_not_one_by_one;
#endif
        stores.hook_counters.commits.store(0);
        stores.hook_counters.rollbacks.store(0);
        stores.core_transactions_before =
            neograph::graph::test_access::SqliteCheckpointStoreTestAccess::committed_write_transactions(*stores.sqlite_core);
        stores.core_statements_before =
            neograph::graph::test_access::SqliteCheckpointStoreTestAccess::executed_write_statements(*stores.sqlite_core);
    }
#endif
#ifdef NEOGRAPH_FANOUT_POSTGRES
    if (stores.postgres) {
        stores.postgres_statements_before = stores.postgres->statements_sent();
        stores.postgres_syncs_before      = stores.postgres->pipeline_syncs_sent();
        stores.postgres_counters_before =
            neograph::program::detail::PostgresStoreTestAccess::store_counters(*stores.postgres);
        using Access = neograph::program::detail::PostgresStoreTestAccess;
        stores.postgres_read_pipelines_before = Access::v3_read_pipelines(*stores.postgres);
        stores.postgres_read_retries_before   = Access::v3_read_retries(*stores.postgres);
        stores.postgres_read_misses_before    = Access::v3_read_misses(*stores.postgres);
#if defined(NEOGRAPH_PROGRAM_TESTING)
        (void)Access::take_v3_read_log(*stores.postgres);
        (void)Access::take_v3_write_seed_log(*stores.postgres);
#endif
    }
#endif
    (void)stores;
}

#if defined(NEOGRAPH_FANOUT_POSTGRES) && defined(NEOGRAPH_PROGRAM_TESTING)
// The name of a statement kind of the PostgreSQL store's seeds, for the output.
const char* seed_statement_name(neograph::program::detail::postgres_v3::PostgresSeedStatement statement) {
    using S = neograph::program::detail::postgres_v3::PostgresSeedStatement;
    switch (statement) {
        case S::LockSession: return "LockSession";
        case S::AfterSessionHold: return "AfterSessionHold";
        case S::Begin: return "Begin";
        case S::LockTransaction: return "LockTransaction";
        case S::UnlockSession: return "UnlockSession";
        case S::Profiles: return "Profiles";
        case S::TransactionId: return "TransactionId";
        case S::Injected: return "Injected";
        case S::Run: return "Run";
        case S::RunIndexRows: return "RunIndexRows";
        case S::RunLineage: return "RunLineage";
        case S::RunLineageGenerations: return "RunLineageGenerations";
        case S::Lineage: return "Lineage";
        case S::Generations: return "Generations";
        case S::Generation: return "Generation";
        case S::Relation: return "Relation";
        case S::Children: return "Children";
        case S::EffectIds: return "EffectIds";
        case S::RelationHead: return "RelationHead";
        case S::RelationRow: return "RelationRow";
        case S::Segments: return "Segments";
        case S::Ref: return "Ref";
        case S::ReencodedStream: return "ReencodedStream";
        case S::Commit: return "Commit";
    }
    return "?";
}
#endif

std::uint64_t file_bytes(const std::filesystem::path& path) {
    std::error_code ec;
    const auto      size = std::filesystem::file_size(path, ec);
    return ec ? 0 : static_cast<std::uint64_t>(size);
}

// The counters the stores keep themselves. "n/a" where the store has none, or exposes none without a product change.
// Read right after the run and before the result check reads the store (the check's reads are not counted).
json counters_after(const Stores& stores, const Options& o) {
    const json na = "n/a";
    json       c  = json::object();
    c["program_store_statements"]   = na;
    c["program_store_commits"]      = na;
    c["program_store_rollbacks"]    = na;
    c["core_store_transactions"]    = na;
    c["core_store_statements"]      = na;
    c["postgres_statements"]        = na;
    c["postgres_pipeline_syncs"]    = na;
    // Everything the PostgreSQL transition store sent on its connection (the two counters above count the store's
    // own statements and the pipeline flushes; these count every statement and every network round trip, synchronous
    // queries included), in all and per child, and what its codec did with kept frames: frames answered from the
    // kept table, frames built cold, and segments compared by digest before a kept frame was used.
    for (const char* key : {"postgres_wire_statements", "postgres_wire_statements_per_child", "postgres_round_trips",
                            "postgres_round_trips_per_child", "postgres_kept_frames", "postgres_cold_frames",
                            "postgres_digest_checks"}) {
        c[key] = na;
    }
    // Durable flushes are not exposed by any store. Under the SQLite store's synchronous=FULL every commit syncs the
    // write-ahead log once; `strace -c -e trace=fdatasync,fsync -f` on the process counts them.
    c["program_store_lock_waits"]   = na;
    c["program_store_lock_wait_ms"] = na;
    c["program_publication_preparations"] = na;
    c["program_commit_queue_batches"]     = na;
    c["program_batch_member_hints"]       = na;
    c["syncs"]                      = na;
    c["stored_bytes"]               = na;
    c["stored_bytes_db"]            = na;
    c["stored_bytes_wal"]           = na;
    c["stored_bytes_shm"]           = na;
    c["program_store_bytes"]        = na;
#ifdef NEOGRAPH_FANOUT_SQLITE
    if (stores.sqlite) {
        c["program_store_statements"] = neograph::program::detail::SqliteStoreShadowAccess::statement_count(*stores.sqlite);
        c["program_store_commits"]    = stores.hook_counters.commits.load();
        c["program_store_rollbacks"]  = stores.hook_counters.rollbacks.load();
#if defined(NEOGRAPH_PROGRAM_TESTING)
        // Counted in a build with the Program test access only (NEOGRAPH_BUILD_TESTS=ON defines it for the Program
        // library and what links it); "n/a" otherwise. How often a call of the Program store waited for its lock (a
        // read behind a flush), and how long in all; the preparations; the commit queue's batch sizes.
        const auto contention = neograph::program::detail::SqliteStoreShadowAccess::store_lock_contention(*stores.sqlite);
        c["program_store_lock_waits"]   = contention.waits - stores.program_lock_waits_before;
        c["program_store_lock_wait_ms"] = static_cast<double>(contention.waited_ns - stores.program_lock_wait_ns_before) / 1e6;
        c["program_publication_preparations"] =
            neograph::program::detail::SqliteStoreShadowAccess::publication_preparations(*stores.sqlite) -
            stores.program_preparations_before;
        {
            // The batch members that read their run's own-head hint: with one in the store's hints at their turn, with
            // one where their batch's earlier members made one by one would have left it, and with the first only.
            const auto hints = neograph::program::detail::SqliteStoreShadowAccess::batch_hint_counts(*stores.sqlite);
            c["program_batch_member_hints"] = json{
                {"members", hints.members - stores.batch_members_before},
                {"with_a_stored_hint", hints.with_a_stored_hint - stores.batch_stored_hints_before},
                {"with_a_hint_one_by_one", hints.with_a_hint_one_by_one - stores.batch_hints_one_by_one_before},
                {"stored_hint_not_one_by_one",
                 hints.stored_hint_not_one_by_one - stores.batch_stored_hints_not_one_by_one_before}};
        }
        if (neograph::program::detail::SqliteStoreShadowAccess::has_publication_queue(*stores.sqlite)) {
            // The sizes of the transactions the queue ran: size -> how many.
            json batches = json::object();
            for (const auto& [size, count] :
                 neograph::program::detail::SqliteStoreShadowAccess::publication_queue(*stores.sqlite).batch_sizes())
                batches[std::to_string(size)] = count;
            c["program_commit_queue_batches"] = batches;
        }
#endif
        c["core_store_transactions"] =
            neograph::graph::test_access::SqliteCheckpointStoreTestAccess::committed_write_transactions(*stores.sqlite_core) -
            stores.core_transactions_before;
        c["core_store_statements"] =
            neograph::graph::test_access::SqliteCheckpointStoreTestAccess::executed_write_statements(*stores.sqlite_core) -
            stores.core_statements_before;
        const auto db  = file_bytes(stores.database);
        const auto wal = file_bytes(stores.database.string() + "-wal");
        const auto shm = file_bytes(stores.database.string() + "-shm");
        c["stored_bytes"]     = db + wal + shm;
        c["stored_bytes_db"]  = db;
        c["stored_bytes_wal"] = wal;
        c["stored_bytes_shm"] = shm;
    }
    if (!stores.catalog_database.empty()) {
        const auto p_db    = file_bytes(stores.catalog_database);
        const auto p_wal   = file_bytes(stores.catalog_database.string() + "-wal");
        const auto p_shm   = file_bytes(stores.catalog_database.string() + "-shm");
        const auto p_total = p_db + p_wal + p_shm;
        const auto prev_db  = c["stored_bytes_db"].is_number_unsigned() ? c["stored_bytes_db"].get<std::uint64_t>() : 0;
        const auto prev_wal = c["stored_bytes_wal"].is_number_unsigned() ? c["stored_bytes_wal"].get<std::uint64_t>() : 0;
        const auto prev_shm = c["stored_bytes_shm"].is_number_unsigned() ? c["stored_bytes_shm"].get<std::uint64_t>() : 0;
        c["program_store_bytes"] = p_total;
        c["stored_bytes_db"]     = prev_db + p_db;
        c["stored_bytes_wal"]    = prev_wal + p_wal;
        c["stored_bytes_shm"]    = prev_shm + p_shm;
        c["stored_bytes"]        = prev_db + prev_wal + prev_shm + p_total;
    }
#endif
#ifdef NEOGRAPH_FANOUT_POSTGRES
    if (stores.postgres) {
        c["postgres_statements"]     = stores.postgres->statements_sent() - stores.postgres_statements_before;
        c["postgres_pipeline_syncs"] = stores.postgres->pipeline_syncs_sent() - stores.postgres_syncs_before;
        const auto after =
            neograph::program::detail::PostgresStoreTestAccess::store_counters(*stores.postgres);
        const auto& before   = stores.postgres_counters_before;
        const auto  wire     = after.wire - before.wire;
        const auto  children = static_cast<double>(o.fanout);
        c["postgres_wire_statements"]           = wire.statements;
        c["postgres_wire_statements_per_child"] = static_cast<double>(wire.statements) / children;
        c["postgres_round_trips"]               = wire.round_trips;
        c["postgres_round_trips_per_child"]     = static_cast<double>(wire.round_trips) / children;
        c["postgres_kept_frames"]               = after.scopes.kept - before.scopes.kept;
        c["postgres_cold_frames"]               = after.scopes.cold - before.scopes.cold;
        c["postgres_digest_checks"]             = after.scopes.digest_checks - before.scopes.digest_checks;
        // The store's reads of the binary layout: their pipelines, how often a read was sent again, the lookups their
        // rows did not hold.
        using Access = neograph::program::detail::PostgresStoreTestAccess;
        const auto per_child = [&](std::uint64_t now, std::uint64_t then) { return static_cast<double>(now - then) / children; };
        c["postgres_read_pipelines_per_child"] =
            per_child(Access::v3_read_pipelines(*stores.postgres), stores.postgres_read_pipelines_before);
        c["postgres_reads_sent_again_per_child"] =
            per_child(Access::v3_read_retries(*stores.postgres), stores.postgres_read_retries_before);
        c["postgres_read_misses_per_child"] =
            per_child(Access::v3_read_misses(*stores.postgres), stores.postgres_read_misses_before);
#if defined(NEOGRAPH_PROGRAM_TESTING)
        if (o.postgres_statement_kinds) {
            // The statements of the read pipelines and of the writes' first batches, by kind, per child.
            for (const auto& [key, logs] : {std::pair{"postgres_read_statements_per_child", Access::take_v3_read_log(*stores.postgres)},
                                            std::pair{"postgres_write_seed_statements_per_child",
                                                      Access::take_v3_write_seed_log(*stores.postgres)}}) {
                std::map<std::string, std::uint64_t> counts;
                for (const auto& log : logs) {
                    for (const auto statement : log.statements) ++counts[seed_statement_name(statement)];
                }
                json kinds = json::object();
                for (const auto& [name, count] : counts) kinds[name] = static_cast<double>(count) / children;
                c[key] = kinds;
            }
        }
#endif
    }
#endif
    (void)o;
    return c;
}

// ---------------------------------------------------------------------------------------------------------------------
// The host: registry, admission, catalog, runtime
// ---------------------------------------------------------------------------------------------------------------------

struct ChildBindings {
    using Key = std::pair<std::string, std::string>;
    std::map<Key, ProgramRuntimeChildBinding> bindings;  // read-only once the runtime exists

    std::optional<ProgramRuntimeChildBinding> resolve(std::string_view owner_scope, std::string_view parent_version_id,
                                                      std::string_view binding_name) const {
        if (owner_scope != kOwner) return std::nullopt;
        const auto found = bindings.find(Key{std::string(parent_version_id), std::string(binding_name)});
        return found == bindings.end() ? std::nullopt : std::optional<ProgramRuntimeChildBinding>{found->second};
    }
};

AdmissionProfile make_profile(const RegistrySnapshot& reg) {
    AdmissionProfileBuilder builder;
    builder.id("fanout-bench-profile")
        .semantic_version("1.0.0")
        .registry(reg)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(PROGRAM_SCHEMA_VERSION_V4)
        .minimum_execution_guarantee(ExecutionGuarantee::Unmanaged)
        .allow_source_kind(SourceKind::CppBuilder)
        .allow_source_kind(SourceKind::JavaScript)
        .allow_effect_mode(EffectMode::Brokered);
    for (const auto& identity : reg.identities()) builder.allow_executable(identity);
    return std::move(builder).build();
}

PolicySnapshot make_policy(const AdmissionProfile& profile, const BudgetLimits& ceiling) {
    PolicySnapshotBuilder builder;
    builder.id("fanout-bench-policy")
        .semantic_version("1.0.0")
        .owner_scope(kOwner)
        .admission_profile(profile)
        .budget_ceiling(ceiling)
        .minimum_execution_guarantee(ExecutionGuarantee::Unmanaged);
    return std::move(builder).build();
}

// The limits of the Program the benchmark starts.
RunBudget root_budget_of(const Options& o) { return o.form == "full" ? parent_budget(o) : matched_budget(o); }

// The policy ceiling: the root's limits, and for the full form at least the concurrency of one child.
BudgetLimits ceiling_of(const Options& o, const RunBudget& root) {
    BudgetLimits ceiling = limits_of(root);
    if (o.form == "full")
        ceiling.max_concurrency = std::max(ceiling.max_concurrency, limits_of(child_budget(o)).max_concurrency);
    // The policy refuses a zero ceiling for tokens, money and dynamic compiles, which the matched run never uses:
    // its ceiling carries the base values of the shape instead.
    ceiling.model_tokens        = std::max<std::uint64_t>(ceiling.model_tokens, o.budget.model_tokens);
    ceiling.monetary_microunits = std::max<std::uint64_t>(ceiling.monetary_microunits, o.budget.monetary_microunits);
    ceiling.max_dynamic_compiles =
        std::max<std::uint32_t>(ceiling.max_dynamic_compiles, static_cast<std::uint32_t>(o.budget.dynamic_compiles));
    return ceiling;
}

struct Host {
    RegistrySnapshot                        reg;
    AdmissionProfile                        profile;
    RunBudget                               root_budget;
    PolicySnapshot                          policy;
    std::shared_ptr<ChildBindings>          bindings = std::make_shared<ChildBindings>();
    std::shared_ptr<ProgramCatalog>         catalog;
    std::unique_ptr<ProgramRuntime>         runtime;
    std::optional<ProgramVersion>           root;
    json                                    root_input;

    Host(const Options& o, Stores& stores)
        : reg(registry()),
          profile(make_profile(reg)),
          root_budget(root_budget_of(o)),
          policy(make_policy(profile, ceiling_of(o, root_budget))) {
        const bool full = o.form == "full";
        catalog = std::make_shared<ProgramCatalog>(
            CatalogConfig{stores.programs, reg, std::make_shared<EngineGenerationCache>(), kCompilerBuild});
        ProgramCompiler compiler(reg, ProgramCompilerConfig{kCompilerBuild});
        const auto      admission = ProgramAdmission{kOwner, profile, policy, {}};
        const RunBudget floor{1, 0, 0, 1, 1, 1, 0, 0, 0};
        if (!full) {
            const auto bundle = compiler.compile(
                ProgramSource::from_cpp_builder("fanout-bench:matched", PROGRAM_SCHEMA_VERSION_V1,
                                                matched_document(o, root_budget)));
            root.emplace(catalog->admit(bundle, admission));
            root_input = json{{"path", "r"}};
        } else {
            const bool        with_context = o.payload_bytes > 0;
            const RunBudget   leaf         = child_budget(o);
            const auto        child_bundle = compiler.compile(
                ProgramSource::from_javascript("fanout-bench:child.js", child_source(with_context)),
                ProgramBudgetBounds{floor, leaf});
            const auto child_version = catalog->admit(child_bundle, admission);
            const auto parent_bundle = compiler.compile(
                ProgramSource::from_javascript("fanout-bench:parent.js", parent_source(o)),
                ProgramBudgetBounds{floor, root_budget});
            root.emplace(catalog->admit(parent_bundle, admission));
            link_children(*root, child_bundle, child_version, o.fanout, limits_of(leaf));
            root_input = json{{"path", "r"}};
            if (with_context) root_input["ctx"] = make_context(o.payload_bytes);
        }
        RuntimeConfig config{catalog, stores.checkpoints, {}, stores.transitions, o.threads,
                             [table = bindings](std::string_view owner_scope, std::string_view parent_version_id,
                                                std::string_view binding_name) {
                                 return table->resolve(owner_scope, parent_version_id, binding_name);
                             }};
        runtime = std::make_unique<ProgramRuntime>(std::move(config));
    }

    // One binding `child_<i>` per spawn site, all naming the same child version.
    void link_children(const ProgramVersion& parent, const ProgramBundle& child_bundle, const ProgramVersion& child_version,
                       std::uint32_t count, const BudgetLimits& child_limits) {
        ProgramModuleData module_data;
        module_data.owner_scope    = kOwner;
        module_data.coordinate     = ModuleCoordinate{"fanout-bench", "parent", "1.0.0", ""};
        module_data.attestation_id = "attestation:fanout-bench";
        for (std::uint32_t i = 0; i < count; ++i) {
            module_data.children.push_back(ChildProgramDescriptor{"child_" + std::to_string(i),
                                                                  child_version.id(),
                                                                  {ModulePort{"input", child_bundle.input_contract()}},
                                                                  {ModulePort{"output", child_bundle.output_contract()}},
                                                                  child_bundle.capability_effect_closure().capabilities,
                                                                  child_bundle.capability_effect_closure().effects,
                                                                  child_limits,
                                                                  ExecutionGuarantee::Unmanaged});
        }
        module_data.allowed_capabilities = child_bundle.capability_effect_closure().capabilities;
        module_data.declared_effects     = child_bundle.capability_effect_closure().effects;
        const auto       parent_module   = ProgramModule::create(std::move(module_data));
        ModuleResolution resolution;
        resolution.root = parent_module.coordinate();
        resolution.modules.push_back(parent_module);
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::string name    = "child_" + std::to_string(i);
            auto              receipt = link_module_child(resolution, parent_module, name, child_bundle, child_version);
            bindings->bindings.insert_or_assign(ChildBindings::Key{parent.id(), name},
                                                ProgramRuntimeChildBinding{std::move(receipt), child_version});
        }
    }

    ProgramHandle start(const Options& o, const std::string& run_id) {
        return runtime->start(kOwner, *root, ProgramInvocation{root_input, root_budget, run_id, {}});
    }
};

// ---------------------------------------------------------------------------------------------------------------------
// The result check
// ---------------------------------------------------------------------------------------------------------------------

// Reads the store after the run. Every check is a typed comparison against the structure of the run.
struct Check {
    bool ok = false;
    json detail = json::object();
};

Check check_full(const Options& o, const ProgramResult& result, const Stores& stores, const std::string& root_run_id) {
    Check check;
    json& d = check.detail;
    const bool completed = result.status() == ProgramTerminalStatus::Completed;
    const json output    = result.output();
    const bool shaped    = output.is_object() && output.contains("results") && output.contains("leaves");
    d["parent_completed"] = completed;
    d["join_results"]     = shaped ? output["results"] : json();
    d["join_leaves"]      = shaped ? output["leaves"] : json();
    const bool join_holds = shaped && output["results"] == json(o.fanout) && output["leaves"] == json(o.fanout);
    d["join_holds_all_results"] = join_holds;

    BlockingProgramTransitionStore blocking(stores.transitions);
    const auto                     relations = blocking.load_child_relations(kOwner, root_run_id, false);
    std::uint64_t                  children_completed = 0;
    std::map<std::string, std::uint64_t> states;
    const auto root_record = blocking.load(kOwner, root_run_id);
    if (root_record) ++states[std::string(to_string(root_record->continuation().state))];
    for (const auto& relation : relations) {
        const auto record = blocking.load(kOwner, relation.child().child_run_id);
        if (!record) {
            ++states["missing"];
            continue;
        }
        ++states[std::string(to_string(record->continuation().state))];
        if (record->continuation().state == ContinuationState::Completed &&
            relation.child().state == ProgramChildState::Completed)
            ++children_completed;
    }
    json states_json = json::object();
    for (const auto& [name, count] : states) states_json[name] = count;
    d["children"]           = relations.size();
    d["children_completed"] = children_completed;
    d["runs"]               = relations.size() + (root_record ? 1 : 0);
    d["states"]             = states_json;
    d["work_calls"]         = g_work_calls.load();
    // The parent's own Core call runs the work node once, and each of the F children runs it once.
    check.ok = completed && join_holds && relations.size() == o.fanout && children_completed == o.fanout &&
               g_work_calls.load() == static_cast<std::uint64_t>(o.fanout) + 1;
    return check;
}

Check check_matched(const Options& o, const ProgramResult& result, const Stores& stores, const std::string& root_run_id) {
    Check check;
    json& d = check.detail;
    const bool completed = result.status() == ProgramTerminalStatus::Completed;
    const json output    = result.output();
    std::vector<std::string> values;
    bool shaped = output.is_object() && output.contains("channels") && output["channels"].contains("value") &&
                  output["channels"]["value"].contains("value") && output["channels"]["value"]["value"].is_array();
    if (shaped)
        for (const auto& item : output["channels"]["value"]["value"])
            values.push_back(item.is_string() ? item.get<std::string>() : item.dump());
    std::vector<std::string> expected;
    for (unsigned i = 0; i < o.fanout; ++i) expected.push_back("ok:r." + std::to_string(i));
    std::sort(values.begin(), values.end());
    std::sort(expected.begin(), expected.end());
    d["parent_completed"]      = completed;
    d["output_shaped"]         = shaped;
    d["results"]               = values.size();
    d["output_equals_expected"] = shaped && values == expected;
    d["join_holds_all_results"] = shaped && values == expected;
    d["work_calls"]            = g_work_calls.load();
    BlockingProgramTransitionStore blocking(stores.transitions);
    const auto                     record = blocking.load(kOwner, root_run_id);
    json states = json::object();
    if (record) states[std::string(to_string(record->continuation().state))] = 1;
    d["runs"]   = record ? 1 : 0;
    d["states"] = states;
    check.ok    = completed && shaped && values == expected && g_work_calls.load() == o.fanout && record &&
               record->continuation().state == ContinuationState::Completed;
    return check;
}

// ---------------------------------------------------------------------------------------------------------------------
// One repetition
// ---------------------------------------------------------------------------------------------------------------------

struct Repetition {
    json   line;
    bool   ok = false;
    double wall_ms = 0, per_child_ms = 0;
};

Repetition run_repetition(const Options& o, std::uint32_t repetition) {
    Repetition out;
    json&      line = out.line;
    line["test"]     = o.form == "full" ? "full_form" : "core_send";
    line["form"]     = o.form;
    line["fanout"]   = o.fanout;
    line["store"]    = o.store;
    line["program_store"] = o.program_store;
    line["rep"]      = repetition;
    line["threads"]  = o.threads;
    line["payload_bytes"] = o.payload_bytes;
    line["program_commit_queue"] = o.program_queue_members
                                       ? json{{"max_batch_members", o.program_queue_members},
                                              {"max_batch_bytes", o.program_queue_bytes}}
                                       : json("absent");
    line["write_format"]         = o.write_format ? json(o.write_format) : json("store default");
    line["write_format_applies"] = true;
    line["core_commit_queue"] = o.store != "sqlite" ? json("n/a")
                                : o.core_queue_off()  ? json("off")
                                                      : json{{"max_batch_members", o.core_queue_members},
                                                             {"max_batch_bytes", o.core_queue_bytes},
                                                             {"store_default", !o.core_queue_named}};
    g_work_calls = 0;
    std::unique_ptr<Stores> stores;
    try {
        const auto setup0 = now_ns();
        stores            = open_stores(o, repetition);
        const std::int64_t stores_ns = now_ns() - setup0;
        line["store_open_ms"]        = stores_ns / 1e6;
        std::string run_id           = "fanout-" + o.form + "-r" + std::to_string(repetition);
        {
            Host host(o, *stores);
            line["setup_ms"] = (now_ns() - setup0) / 1e6;  // store open, compile, admit and link; outside wall_ms
            if (o.store == "sqlite" || o.program_store == "sqlite") {
                // The size of the files right before the run: the schema and the codec profile of an empty store.
                json empty = counters_after(*stores, o);
                line["stored_bytes_before_run"] = empty["stored_bytes"];
            }
            snapshot_before(*stores);
            const auto t0     = now_ns();
            auto       handle = host.start(o, run_id);
            const auto result = wait_result(handle, std::chrono::seconds(o.timeout_s));
            const auto t1     = now_ns();
            out.wall_ms       = (t1 - t0) / 1e6;
            line["wall_ms"]   = out.wall_ms;
            line["per_child_ms"] = out.wall_ms / o.fanout;
            if (!result) {
                line["outcome"]  = "hang";
                line["check_ok"] = false;
                out.ok           = false;
                // The run has not ended; its threads are still using the stores. Report and leave the process.
                line["peak_rss_kb"] = peak_rss_kb();
                std::cout << "DEPTH_RESULT " << line.dump() << std::endl;
                std::_Exit(3);
            }
            const json counters = counters_after(*stores, o);
            for (const auto& [key, value] : counters.items()) line[key] = value;
            line["outcome"] = std::string(to_string(result->status()));
            if (result->failure())
                line["failure"] = json{{"code", result->failure()->code}, {"message", result->failure()->message}};
            const Check check = o.form == "full" ? check_full(o, *result, *stores, handle.run_id())
                                                 : check_matched(o, *result, *stores, handle.run_id());
            for (const auto& [key, value] : check.detail.items()) line[key] = value;
            line["check_ok"] = check.ok;
            out.ok           = check.ok;
            line["leaf_done"] = g_work_calls.load();
            line["peak_rss_kb"] = peak_rss_kb();
            // Keys of the earlier probe's output that this benchmark cannot fill: its wrapper store counted publish
            // attempts and rejections (the stores do not expose them), and its checkpoint wrapper counted calls.
            line["publish_attempts"] = "n/a";
            line["publish_rejected"] = "n/a";
        }
    } catch (const ProgramCompileError& error) {
        json codes = json::array();
        for (const auto& d : error.diagnostics()) codes.push_back(d.code + ": " + d.message);
        line["outcome"]      = "refused_at_compile";
        line["diagnostics"] = codes;
        line["check_ok"]    = false;
    } catch (const ProgramAdmissionError& error) {
        json codes = json::array();
        for (const auto& d : error.diagnostics()) codes.push_back(d.code + ": " + d.message);
        line["outcome"]      = "refused_at_admission";
        line["diagnostics"] = codes;
        line["check_ok"]    = false;
    } catch (const std::invalid_argument&) {
        throw;
    } catch (const std::exception& error) {
        // Connection errors can carry credentials: never print the configured connection strings.
        std::string message = error.what();
        for (std::uint32_t k = 0; k <= o.repetitions; ++k) {
            const std::string name = k == 0 ? o.postgres_url_env : o.postgres_url_env + "_" + std::to_string(k);
            const char*       url  = std::getenv(name.c_str());
            if (url == nullptr || *url == '\0') continue;
            std::size_t at;
            while ((at = message.find(url)) != std::string::npos) message.replace(at, std::string(url).size(), "[redacted]");
        }
        line["outcome"]  = "refused";
        line["what"]     = message;
        line["check_ok"] = false;
    }
    out.per_child_ms = out.wall_ms / o.fanout;
    // The stores and the runtime are closed here (the scope above ended). The directory is the benchmark's own.
    if (stores && o.cleanup && !stores->directory.empty()) {
        std::error_code             ec;
        const std::filesystem::path own_directory = stores->directory;
        stores.reset();
        std::filesystem::remove_all(own_directory, ec);
    }
    return out;
}
}  // namespace

int main(int argc, char** argv) {
    Options o;
    try {
        o = parse_options(argc, argv);
    } catch (const std::invalid_argument& error) {
        std::cerr << "error: " << error.what() << "\n";
        usage(std::cerr);
        return 2;
    }
    std::vector<double> walls, per_child;
    std::uint32_t       ok_count = 0;
    bool                refused  = false;
    try {
        for (std::uint32_t rep = 1; rep <= o.repetitions; ++rep) {
            const Repetition result = run_repetition(o, rep);
            std::cout << "DEPTH_RESULT " << result.line.dump() << std::endl;
            if (result.ok) {
                ++ok_count;
                walls.push_back(result.wall_ms);
                per_child.push_back(result.per_child_ms);
            }
        }
    } catch (const std::invalid_argument& error) {
        std::cerr << "error: " << error.what() << "\n";
        refused = true;
    }
    json summary{{"form", o.form},
                 {"store", o.store},
                 {"program_store", o.program_store},
                 {"fanout", o.fanout},
                 {"repetitions", o.repetitions},
                 {"repetitions_ok", ok_count},
                 {"build_type", NEOGRAPH_BENCH_BUILD_TYPE},
                 {"wall_ms_median", median(walls)},
                 {"wall_ms_min", walls.empty() ? 0.0 : *std::min_element(walls.begin(), walls.end())},
                 {"wall_ms_max", walls.empty() ? 0.0 : *std::max_element(walls.begin(), walls.end())},
                 {"per_child_ms_median", median(per_child)}};
    std::cout << "DEPTH_SUMMARY " << summary.dump() << std::endl;
    if (refused) return 2;
    return ok_count == o.repetitions ? 0 : 1;
}

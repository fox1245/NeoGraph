// Long-run scaling benchmark across 100, 1000, and 10000 steps ([8.O-T1]).
//
// Scenarios:
//   commands        one admitted JavaScript Program run issuing --steps ng.emit commands
//   context         single-run ProgramTransitionStore publish chain with chained ContextEpochs
//   hooks           single-run ProgramTransitionStore publish chain appending HookOutboxEntries
//   catalog_fanout  ProgramCatalog::resolve_version_async across distinct admitted versions
//   core_attempts   GraphEngine executing --steps sequential/concurrent node attempts with async checkpoint saves
//
// Emits:
//   LONGRUN_RESULT  {json}   per repetition
//   LONGRUN_SUMMARY {json}   aggregate over repetitions
//
// Exit codes: 0 all checks passed, 1 check failure, 2 invalid arguments or environment.

#include <neograph/graph/checkpoint.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/node.h>
#include <neograph/hook_outbox.h>
#include <neograph/neograph.h>
#include <neograph/program/program.h>
#include <neograph/program/store.h>
#include <neograph/program/transition_store.h>
#include <neograph/runtime_context.h>

#ifdef NEOGRAPH_LONGRUN_SQLITE
#include <neograph/graph/sqlite_checkpoint.h>
#include <neograph/program/sqlite_store.h>
#include <neograph/program/sqlite_transition_store.h>
#endif

#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/thread_pool.hpp>
#include <asio/use_future.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
using neograph::ContextArtifact;
using neograph::ContextArtifactData;
using neograph::ContextArtifactKind;
using neograph::ContextAssemblyReceipt;
using neograph::ContextAssemblyReceiptData;
using neograph::ContextEpoch;
using neograph::ContextEpochData;
using neograph::ContextPlacement;
using neograph::HookDelivery;
using neograph::HookExecutionState;
using neograph::HookFailureMode;
using neograph::HookIdempotency;
using neograph::HookInvocation;
using neograph::HookOutboxEntry;
using neograph::HookPhase;
using neograph::RuntimeEvent;
using neograph::RuntimeGuaranteeProfile;
using neograph::ToolEffectClass;
using neograph::json;
using namespace neograph::graph;
using namespace neograph::program;
using Clock = std::chrono::steady_clock;

constexpr const char* kOwner         = "long-run-bench";
constexpr const char* kCompilerBuild = "long-run-bench/v1";

struct Options {
    std::string   scenario      = "commands";
    std::string   store         = "memory";
    std::int64_t  write_format  = 3;
    std::uint64_t steps         = 100;
    std::uint32_t repetitions   = 1;
    std::uint32_t threads       = 1;
    std::uint64_t payload_bytes = 0;
    std::string   data_dir;
    bool          cleanup       = true;
};

[[noreturn]] void refuse(const std::string& message) { throw std::invalid_argument(message); }

std::uint64_t number(const std::string& name, const std::string& value) {
    std::uint64_t result      = 0;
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
    out << "usage: bench_program_long_run [options]\n"
           "  --scenario S      commands|context|hooks|catalog_fanout|core_attempts (default commands)\n"
           "  --store S         memory|sqlite (default memory)\n"
           "  --write-format N  2|3 for SQLite transition store (default 3)\n"
           "  --steps N         step count >= 1 (default 100; e.g. 100, 1000, 10000)\n"
           "  --repetitions N   number of repetitions (default 1)\n"
           "  --threads N       worker thread count >= 1 (default 1)\n"
           "  --payload-bytes N byte payload attached per step where applicable (default 0)\n"
           "  --data-dir DIR    parent directory for SQLite stores (required with --store sqlite)\n"
           "  --cleanup 0|1     remove repetition SQLite directory after run (default 1)\n";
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
        if (name == "--scenario") o.scenario = value;
        else if (name == "--store") o.store = value;
        else if (name == "--write-format") o.write_format = static_cast<std::int64_t>(number(name, value));
        else if (name == "--steps") o.steps = number(name, value);
        else if (name == "--repetitions") o.repetitions = number32(name, value);
        else if (name == "--threads") o.threads = number32(name, value);
        else if (name == "--payload-bytes") o.payload_bytes = number(name, value);
        else if (name == "--data-dir") o.data_dir = value;
        else if (name == "--cleanup") o.cleanup = number(name, value) != 0;
        else refuse("unknown option: " + name);
    }
    if (o.scenario != "commands" && o.scenario != "context" && o.scenario != "hooks" &&
        o.scenario != "catalog_fanout" && o.scenario != "core_attempts") {
        refuse("--scenario must be commands, context, hooks, catalog_fanout or core_attempts");
    }
    if (o.store != "memory" && o.store != "sqlite") refuse("--store must be memory or sqlite");
    if (o.write_format != 2 && o.write_format != 3) refuse("--write-format must be 2 or 3");
    if (o.steps == 0) refuse("--steps must be at least 1");
    if (o.repetitions == 0) refuse("--repetitions must be at least 1");
    if (o.threads == 0) refuse("--threads must be at least 1");
    if (o.store == "sqlite" && o.data_dir.empty()) refuse("--store sqlite needs --data-dir");
#ifndef NEOGRAPH_LONGRUN_SQLITE
    if (o.store == "sqlite") refuse("this build has no SQLite stores");
#endif
    return o;
}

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

std::uint64_t directory_db_bytes(const std::filesystem::path& dir) {
    if (dir.empty()) return 0;
    std::error_code ec;
    std::uint64_t   total = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec)) total += entry.file_size(ec);
    }
    return total;
}

std::string digest_char(char c) { return "sha256:" + std::string(64, c); }

// Deterministic placeholder node used for core_attempts and catalog program compile schemas.
class CoreAttemptWorkNode final : public GraphNode {
public:
    explicit CoreAttemptWorkNode(std::string name) : name_(std::move(name)) {}
    asio::awaitable<NodeOutput> run(NodeInput input) override {
        const auto cur    = input.state.get("counter").get<std::uint64_t>();
        const auto target = input.state.get("target").get<std::uint64_t>();
        NodeOutput out;
        out.writes.push_back(ChannelWrite{"counter", cur + 1});
        if (cur + 1 < target) {
            out.command = Command{"work", {}};
        }
        co_return out;
    }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

class LegacyBridgeInMemoryCheckpointStore final : public InMemoryCheckpointStore {};

ExecutableManifest make_manifest(ExecutableKind kind, std::string name, char id) {
    ExecutableManifest m{{kind, std::move(name), "1.0.0", digest_char(id)},
                         EffectMode::Brokered,
                         "attestation:long-run-bench",
                         {},
                         {},
                         {}};
    m.execution_guarantee = ExecutionGuarantee::Unmanaged;
    return m;
}

RegistrySnapshot make_registry() {
    RegistrySnapshotBuilder builder;
    builder.add_node(
        make_manifest(ExecutableKind::Node, "lr-work", 'a'),
        [](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<CoreAttemptWorkNode>(name);
        },
        json{{"type", "object"}},
        json{{"reads", json::array({"counter", "target"})}, {"writes", json::array({"counter"})}});
    builder.add_reducer(make_manifest(ExecutableKind::Reducer, "lr-overwrite", 'b'),
                        [](const json&, const json& incoming) { return json(incoming); });
    return std::move(builder).build();
}

AdmissionProfile make_profile(const RegistrySnapshot& reg) {
    AdmissionProfileBuilder builder;
    builder.id("long-run-bench-profile")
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
    builder.id("long-run-bench-policy")
        .semantic_version("1.0.0")
        .owner_scope(kOwner)
        .admission_profile(profile)
        .budget_ceiling(ceiling)
        .minimum_execution_guarantee(ExecutionGuarantee::Unmanaged);
    return std::move(builder).build();
}

struct Stores {
    std::shared_ptr<ProgramStore>           programs;
    std::shared_ptr<CheckpointStore>        checkpoints;
    std::shared_ptr<ProgramTransitionStore> transitions;
    std::filesystem::path                   directory;
};

std::unique_ptr<Stores> open_stores(const Options& o, std::uint32_t repetition) {
    auto stores = std::make_unique<Stores>();
    if (o.store == "memory") {
        stores->programs    = std::make_shared<InMemoryProgramStore>();
        stores->checkpoints = std::make_shared<LegacyBridgeInMemoryCheckpointStore>();
        stores->transitions = std::make_shared<InMemoryProgramTransitionStore>();
        return stores;
    }
#ifdef NEOGRAPH_LONGRUN_SQLITE
    const std::filesystem::path parent = o.data_dir;
    std::filesystem::create_directories(parent);
    const std::string leaf = o.scenario + "-sqlite-s" + std::to_string(o.steps) + "-wf" +
                             std::to_string(o.write_format) + "-t" + std::to_string(o.threads) + "-r" +
                             std::to_string(repetition);
    stores->directory = parent / leaf;
    if (!std::filesystem::create_directory(stores->directory))
        refuse("the data directory of this repetition already exists: " + stores->directory.string());

    try {
        if (o.scenario == "catalog_fanout") {
            stores->programs = std::make_shared<SQLiteProgramStore>((stores->directory / "program_catalog.db").string());
        } else {
            stores->programs = std::make_shared<InMemoryProgramStore>();
        }
        if (o.scenario == "core_attempts") {
            stores->checkpoints =
                std::make_shared<SqliteCheckpointStore>((stores->directory / "core_checkpoint.db").string());
        } else if (o.scenario == "commands") {
            stores->checkpoints =
                std::make_shared<SqliteCheckpointStore>((stores->directory / "program_core_checkpoint.db").string());
        } else {
            stores->checkpoints = std::make_shared<InMemoryCheckpointStore>();
        }
        if (o.scenario == "commands" || o.scenario == "context" || o.scenario == "hooks") {
            SQLiteProgramTransitionStore::Options opts;
            opts.write_format   = o.write_format;
            stores->transitions = std::make_shared<SQLiteProgramTransitionStore>(
                (stores->directory / "transitions.db").string(), opts);
        } else {
            stores->transitions = std::make_shared<InMemoryProgramTransitionStore>();
        }
    } catch (...) {
        if (o.cleanup && !stores->directory.empty()) {
            std::error_code ec;
            stores->transitions.reset();
            stores->checkpoints.reset();
            stores->programs.reset();
            std::filesystem::remove_all(stores->directory, ec);
        }
        throw;
    }
#endif
    return stores;
}

// Helpers for context & hooks direct transition publish scenarios.
ProgramTransitionPublication make_initial_pub(const std::string& run_id, const RunBudget& granted, std::int64_t time) {
    auto journal = ProgramJournalRecord::create(
        {{}, run_id, digest_char('1'), digest_char('2'), 1, {"root", ContinuationState::Running, 1}, granted, {}, std::nullopt, time});

    neograph::program::RunInvocation invocation;
    invocation.owner_scope        = kOwner;
    invocation.agent_id           = "agent-lr";
    invocation.program_version_id = digest_char('1');
    invocation.run_id             = run_id;
    invocation.budget             = granted;
    invocation.input              = json{{"input", 1}};
    invocation.message_sequence   = 1;
    invocation.idempotency_key    = "idem-" + run_id;
    invocation.correlation_id     = "trace-" + run_id;

    ProgramRunRecordData data;
    data.owner_scope         = kOwner;
    data.run_id              = run_id;
    data.program_version_id  = digest_char('1');
    data.bundle_id           = digest_char('2');
    data.binding_fingerprint = digest_char('3');
    data.invocation          = std::move(invocation);
    data.continuation        = journal.continuation;
    data.remaining_budget    = granted;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = time;
    data.updated_at_ms       = time;
    auto run                 = ProgramRunRecord::create(std::move(data));

    ProgramEvent started;
    started.sequence           = 1;
    started.timestamp_ms       = time;
    started.run_id             = run_id;
    started.program_version_id = digest_char('1');
    started.bundle_id          = digest_char('2');
    started.operation_id       = "root";
    started.core_generation_id = digest_char('4');
    started.core_run_id        = program_root_core_thread_id(run_id, digest_char('4'));
    started.trace_id           = "trace-" + run_id;
    started.kind               = ProgramEventKind::Started;
    started.payload            = ProgramStartedEvent{granted};
    started.attempt            = 1;

    return {std::move(run), std::move(journal), {ProgramEvent::create(std::move(started))}, {}};
}

ProgramTransitionPublication make_next_pub(const ProgramTransitionPublication& previous, std::int64_t time) {
    const auto& old_run = previous.run_record;
    auto        journal = ProgramJournalRecord::create({previous.journal_record.id,
                                                 old_run.run_id(),
                                                 old_run.program_version_id(),
                                                 old_run.bundle_id(),
                                                 previous.journal_record.sequence + 1,
                                                 old_run.continuation(),
                                                 old_run.remaining_budget(),
                                                 previous.journal_record.inflight_reservation,
                                                 old_run.exact_checkpoint(),
                                                 time});
    ProgramRunRecordData data;
    data.owner_scope         = old_run.owner_scope();
    data.run_id              = old_run.run_id();
    data.program_version_id  = old_run.program_version_id();
    data.bundle_id           = old_run.bundle_id();
    data.binding_fingerprint = old_run.binding_fingerprint();
    data.invocation          = old_run.invocation();
    data.child_depth         = old_run.child_depth();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.exact_checkpoint    = old_run.exact_checkpoint();
    data.exact_checkpoint_content_id = old_run.exact_checkpoint_content_id();
    data.journal_head        = journal.id;
    data.event_sequence      = old_run.event_sequence();
    data.effect_sequence     = old_run.effect_sequence();
    data.created_at_ms       = old_run.created_at_ms();
    data.updated_at_ms       = time;
    return {ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
}

ProgramContextPublication make_context_pub(const std::string&                run_id,
                                           std::uint64_t                     step,
                                           const std::optional<std::string>& predecessor,
                                           const std::string&                payload_text) {
    std::vector<ContextArtifact> artifacts;
    std::vector<std::string>     artifact_ids;
    if (!payload_text.empty()) {
        artifacts.push_back(ContextArtifact::create(ContextArtifactData{ContextArtifactKind::DerivedContext,
                                                                        "payload",
                                                                        digest_char('c'),
                                                                        {},
                                                                        0,
                                                                        0,
                                                                        "text/plain",
                                                                        ContextPlacement::AfterHistory,
                                                                        0,
                                                                        false,
                                                                        json(payload_text)}));
        artifact_ids.push_back(artifacts.front().id());
    }
    ContextEpochData epoch_data;
    epoch_data.run_id            = run_id;
    epoch_data.sequence          = step;
    epoch_data.predecessor_id    = predecessor;
    epoch_data.raw_window_digest = digest_char('9');
    epoch_data.artifact_ids      = std::move(artifact_ids);
    epoch_data.guarantee_profile = RuntimeGuaranteeProfile::Recorded;
    auto epoch                   = ContextEpoch::create(std::move(epoch_data));

    ContextAssemblyReceiptData receipt_data;
    receipt_data.context_epoch_id          = epoch.id();
    receipt_data.normalized_request_digest = digest_char('a');
    receipt_data.message_window_digest     = digest_char('b');
    receipt_data.artifact_ids              = epoch.artifact_ids();
    auto receipt                           = ContextAssemblyReceipt::create(std::move(receipt_data), epoch, artifacts);
    return {std::move(epoch), std::move(artifacts), std::move(receipt)};
}

HookOutboxEntry make_hook_entry(const std::string& run_id, std::uint64_t step, const json& payload) {
    static constexpr auto kFixedDeadline =
        std::chrono::system_clock::time_point(std::chrono::milliseconds(1'000'000'000LL));
    const auto ev = RuntimeEvent::create(
        {{}, step, HookPhase::BeforeToolExecution, "tool_execution", kOwner, run_id, payload});
    const auto inv = HookInvocation::create(
        {{}, digest_char('f'), ev.id(), "bench-hook", HookPhase::BeforeToolExecution, HookDelivery::BlockingMandatory,
         HookFailureMode::FailClosed, HookIdempotency::Idempotent, ToolEffectClass::ReadOnly, {}, {}, json::object()});
    return HookOutboxEntry::create({inv, ev, HookExecutionState::Pending, 0, 1, kFixedDeadline});
}

struct ScenarioOutcome {
    double        wall_ms      = 0.0;
    bool          check_ok     = false;
    std::uint64_t stored_bytes = 0;
};

ScenarioOutcome run_commands(const Options& o, Stores& stores, std::uint32_t repetition) {
    const auto reg = make_registry();
    const auto ops = o.steps + 64;
    const auto core_steps = o.steps * 4 + 64;
    const BudgetLimits ceiling{3600000ULL, 10000, 1000000, std::max<std::uint32_t>(4U, o.threads),
                               ops,        core_steps, 4, 4, 32};
    const auto profile = make_profile(reg);
    const auto policy  = make_policy(profile, ceiling);

    ProgramCompilerConfig comp_cfg;
    comp_cfg.compiler_build_id                  = kCompilerBuild;
    comp_cfg.javascript.max_interrupt_polls     = 200'000'000u;
    comp_cfg.javascript.max_wall_time_ms        = 600'000u;
    comp_cfg.javascript.max_generated_document_bytes = 64u * 1024u * 1024u;
    comp_cfg.javascript.memory_limit_bytes      = 256u * 1024u * 1024u;
    ProgramCompiler compiler(reg, std::move(comp_cfg));

    const char* js_src = R"JS(
export function define() {
  const g = ng.graph('main');
  g.channel('counter', {reducer: 'lr-overwrite', initial: 0});
  g.channel('target', {reducer: 'lr-overwrite', initial: 1});
  g.node('work', {type: 'lr-work'});
  g.entry('work');
  g.exit('work');
  return g;
}
export function* main(input) {
  const p = input.payload || '';
  for (let i = 0; i < input.steps; ++i) {
    yield ng.emit({step: i, p: p}, 'emit:' + i);
  }
  return {count: input.steps};
}
)JS";
    const RunBudget floor{1, 0, 0, 1, 1, 1, 0, 0, 0};
    const RunBudget run_budget{3600000ULL, 1000, 1000, 1, ops, core_steps, 0, 0, 0};
    const auto bundle  = compiler.compile(ProgramSource::from_javascript("long-run:cmd.js", js_src),
                                          ProgramBudgetBounds{floor, run_budget});
    auto       catalog = std::make_shared<ProgramCatalog>(
        CatalogConfig{stores.programs, reg, std::make_shared<EngineGenerationCache>(), kCompilerBuild});
    const auto version = catalog->admit(bundle, ProgramAdmission{kOwner, profile, policy, {}});
    ProgramRuntime runtime(RuntimeConfig{catalog, stores.checkpoints, {}, stores.transitions, o.threads});

    json input{{"steps", o.steps}};
    if (o.payload_bytes > 0) input["payload"] = std::string(o.payload_bytes, 'p');
    const std::string run_id = "lr-cmd-r" + std::to_string(repetition);

    const auto t0     = now_ns();
    const auto result = runtime.run(kOwner, version, ProgramInvocation{std::move(input), run_budget, run_id, {}});
    const auto t1     = now_ns();

    ScenarioOutcome out;
    out.wall_ms      = static_cast<double>(t1 - t0) / 1e6;
    out.stored_bytes = directory_db_bytes(stores.directory);
    BlockingProgramTransitionStore blocking(stores.transitions);
    const auto cmds = blocking.load_javascript_commands(kOwner, result.run_id());
    out.check_ok = (result.status() == ProgramTerminalStatus::Completed) &&
                   (result.output() == json{{"count", o.steps}}) && (cmds.size() == o.steps * 2);
    return out;
}

ScenarioOutcome run_context(const Options& o, Stores& stores, std::uint32_t repetition) {
    BlockingProgramTransitionStore blocking(stores.transitions);
    const RunBudget granted{3600000ULL, 100, 100, 1, 1, 10, 0, 0, 0};
    const std::string run_id = "lr-ctx-r" + std::to_string(repetition);
    const std::string payload(o.payload_bytes, 'c');

    bool                       all_published = true;
    std::optional<std::string> prev_epoch;
    ProgramTransitionPublication prev_pub = make_initial_pub(run_id, granted, 10);

    const auto t0 = now_ns();
    for (std::uint64_t step = 1; step <= o.steps; ++step) {
        ProgramTransitionPublication pub =
            (step == 1) ? prev_pub : make_next_pub(prev_pub, static_cast<std::int64_t>(10 + step));
        pub.context_publication = make_context_pub(run_id, step, prev_epoch, payload);
        const std::string expected_head = (step == 1) ? std::string{} : prev_pub.journal_record.id;
        const auto        res           = blocking.compare_publish(kOwner, expected_head, 1, pub);
        if (res != ProgramTransitionPublishResult::Published) {
            all_published = false;
            break;
        }
        prev_epoch = pub.context_publication->epoch.id();
        prev_pub   = std::move(pub);
    }
    const auto t1 = now_ns();

    ScenarioOutcome out;
    out.wall_ms      = static_cast<double>(t1 - t0) / 1e6;
    out.stored_bytes = directory_db_bytes(stores.directory);
    const auto loaded = blocking.load_context_publications(kOwner, run_id);
    out.check_ok      = all_published && loaded.size() == o.steps && loaded.back().epoch.sequence() == o.steps;
    return out;
}

ScenarioOutcome run_hooks(const Options& o, Stores& stores, std::uint32_t repetition) {
    BlockingProgramTransitionStore blocking(stores.transitions);
    const RunBudget   granted{3600000ULL, 100, 100, 1, 1, 10, 0, 0, 0};
    const std::string run_id = "lr-hook-r" + std::to_string(repetition);
    const json        payload =
        o.payload_bytes > 0 ? json{{"payload", std::string(o.payload_bytes, 'h')}} : json::object();

    bool                         all_published = true;
    ProgramTransitionPublication prev_pub      = make_initial_pub(run_id, granted, 10);

    const auto t0 = now_ns();
    for (std::uint64_t step = 1; step <= o.steps; ++step) {
        ProgramTransitionPublication pub =
            (step == 1) ? prev_pub : make_next_pub(prev_pub, static_cast<std::int64_t>(10 + step));
        pub.hook_outbox_entries         = {make_hook_entry(run_id, step, payload)};
        const std::string expected_head = (step == 1) ? std::string{} : prev_pub.journal_record.id;
        const auto        res           = blocking.compare_publish(kOwner, expected_head, 1, pub);
        if (res != ProgramTransitionPublishResult::Published) {
            all_published = false;
            break;
        }
        prev_pub = std::move(pub);
    }
    const auto t1 = now_ns();

    ScenarioOutcome out;
    out.wall_ms      = static_cast<double>(t1 - t0) / 1e6;
    out.stored_bytes = directory_db_bytes(stores.directory);
    const auto loaded = blocking.load_hook_outbox_entries(kOwner, run_id);
    out.check_ok      = all_published && loaded.size() == o.steps;
    return out;
}

ScenarioOutcome run_catalog_fanout(const Options& o, Stores& stores, std::uint32_t) {
    const auto         reg = make_registry();
    const BudgetLimits ceiling{60000, 1000, 1000, 4, 16, 16, 4, 4, 8};
    const auto         profile = make_profile(reg);
    const auto         policy  = make_policy(profile, ceiling);
    ProgramCompiler    compiler(reg, ProgramCompilerConfig{kCompilerBuild});

    constexpr std::uint32_t     kVersions = 8;
    std::vector<ProgramVersion> versions;
    versions.reserve(kVersions);
    {
        ProgramCatalog setup_catalog(
            CatalogConfig{stores.programs, reg, std::make_shared<EngineGenerationCache>(), kCompilerBuild});
        for (std::uint32_t i = 0; i < kVersions; ++i) {
            const std::string suffix(o.payload_bytes, static_cast<char>('a' + (i % 26)));
            const json doc = {
                {"program_schema_version", 1},
                {"input_contract", {{"schema_version", 1}, {"schema", json::object()}}},
                {"output_contract", {{"schema_version", 1}, {"schema", json::object()}}},
                {"root",
                 {{"op", "call_core"},
                  {"name", "cat-" + std::to_string(i)},
                  {"definition",
                   {{"schema_version", 1},
                    {"name", "cat-" + std::to_string(i)},
                    {"channels",
                     {{"counter", {{"reducer", "lr-overwrite"}, {"initial", 0}}},
                      {"target", {{"reducer", "lr-overwrite"}, {"initial", 1}}},
                      {"pad", {{"reducer", "lr-overwrite"}, {"initial", suffix}}}}},
                    {"nodes", {{"work", {{"type", "lr-work"}}}}},
                    {"edges", json::array({{{"from", "__start__"}, {"to", "work"}},
                                           {{"from", "work"}, {"to", "__end__"}}})},
                    {"conditional_edges", json::array()}}}}},
                {"declared_budget_requirements",
                 json::array({{{"resource", "wall_time_ms"}, {"minimum", 1}, {"maximum", 10000}},
                              {{"resource", "model_tokens"}, {"minimum", 0}, {"maximum", 0}},
                              {{"resource", "monetary_microunits"}, {"minimum", 0}, {"maximum", 0}},
                              {{"resource", "max_concurrency"}, {"minimum", 1}, {"maximum", 1}},
                              {{"resource", "max_program_operations"}, {"minimum", 1}, {"maximum", 1}},
                              {{"resource", "max_core_steps"}, {"minimum", 1}, {"maximum", 10}},
                              {{"resource", "max_dynamic_compiles"}, {"minimum", 0}, {"maximum", 0}},
                              {{"resource", "max_child_depth"}, {"minimum", 0}, {"maximum", 0}},
                              {{"resource", "max_total_children"}, {"minimum", 0}, {"maximum", 0}}})},
            };
            const auto bundle = compiler.compile(
                ProgramSource::from_cpp_builder("long-run:cat-" + std::to_string(i), PROGRAM_SCHEMA_VERSION_V1, doc));
            versions.push_back(setup_catalog.admit(bundle, ProgramAdmission{kOwner, profile, policy, {}}));
        }
    }

    // Separate catalog starts with cold in-memory map, exercising resolve_version_async + store tuple reads.
    auto catalog = std::make_shared<ProgramCatalog>(
        CatalogConfig{stores.programs, reg, std::make_shared<EngineGenerationCache>(), kCompilerBuild});

    bool all_ok = true;
    const auto t0 = now_ns();
    if (o.threads == 1) {
        asio::io_context io;
        auto fut = asio::co_spawn(
            io.get_executor(),
            [&]() -> asio::awaitable<bool> {
                bool ok = true;
                for (std::uint64_t step = 0; step < o.steps; ++step) {
                    const auto& target = versions[step % versions.size()];
                    const auto resolved =
                        co_await catalog->resolve_version_async(std::string(kOwner), target.id());
                    if (!resolved || resolved->id() != target.id()) ok = false;
                }
                co_return ok;
            },
            asio::use_future);
        io.run();
        all_ok = fut.get();
    } else {
        asio::thread_pool                 pool(o.threads);
        std::vector<std::future<bool>>    futures;
        futures.reserve(o.threads);
        const std::uint64_t base = o.steps / o.threads;
        const std::uint64_t rem  = o.steps % o.threads;
        for (std::uint32_t t = 0; t < o.threads; ++t) {
            const std::uint64_t count  = base + (t < rem ? 1U : 0U);
            const std::uint64_t offset = t * base + std::min<std::uint64_t>(t, rem);
            futures.push_back(asio::co_spawn(
                pool.get_executor(),
                [&, count, offset]() -> asio::awaitable<bool> {
                    bool ok = true;
                    for (std::uint64_t i = 0; i < count; ++i) {
                        const auto& target = versions[(offset + i) % versions.size()];
                        const auto resolved =
                            co_await catalog->resolve_version_async(std::string(kOwner), target.id());
                        if (!resolved || resolved->id() != target.id()) ok = false;
                    }
                    co_return ok;
                },
                asio::use_future));
        }
        for (auto& f : futures) all_ok = f.get() && all_ok;
        pool.join();
    }
    const auto t1 = now_ns();

    ScenarioOutcome out;
    out.wall_ms      = static_cast<double>(t1 - t0) / 1e6;
    out.stored_bytes = directory_db_bytes(stores.directory);
    out.check_ok     = all_ok;
    return out;
}

ScenarioOutcome run_core_attempts(const Options& o, Stores& stores, std::uint32_t repetition) {
    NodeFactory::instance().register_type(
        "lr-core-work", [](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<CoreAttemptWorkNode>(name);
        });
    const std::string pad(o.payload_bytes, 'x');
    const json def = {
        {"schema_version", 1},
        {"name", "lr-core-attempts"},
        {"channels",
         {{"counter", {{"reducer", "overwrite"}, {"initial", 0}}},
          {"target", {{"reducer", "overwrite"}, {"initial", 1}}},
          {"pad", {{"reducer", "overwrite"}, {"initial", pad}}}}},
        {"nodes", {{"work", {{"type", "lr-core-work"}}}}},
        {"edges",
         json::array({{{"from", "__start__"}, {"to", "work"}}, {{"from", "work"}, {"to", "__end__"}}})},
        {"conditional_edges", json::array()},
    };

    EngineConfig ecfg;
    ecfg.checkpoint_store = stores.checkpoints;
    ecfg.stderr_notices   = false;
    auto engine           = GraphEngine::build_strict(def, std::move(ecfg));
    engine->set_node_attempt_timeout_ms("work", 60000);

    bool          all_ok        = true;
    std::uint64_t total_counter = 0;

    const auto t0 = now_ns();
    if (o.threads == 1) {
        asio::io_context io;
        RunConfig rcfg;
        rcfg.thread_id = "lr-core-r" + std::to_string(repetition);
        rcfg.max_steps = static_cast<int>(o.steps) + 16;
        rcfg.input     = json{{"counter", 0}, {"target", o.steps}};
        RunMetadata meta;
        meta.shared_scheduler  = true;
        meta.dispatch_executor = io.get_executor();
        auto fut = asio::co_spawn(io.get_executor(), engine->run_async(std::move(rcfg), std::move(meta)),
                                  asio::use_future);
        io.run();
        const auto res = fut.get();
        all_ok         = res.status() == RunStatus::Completed;
        total_counter  = res.channel<std::uint64_t>("counter");
    } else {
        std::vector<std::thread> workers;
        std::vector<bool>        worker_ok(o.threads, false);
        std::vector<std::uint64_t> worker_counts(o.threads, 0);
        const std::uint64_t      base = o.steps / o.threads;
        const std::uint64_t      rem  = o.steps % o.threads;
        workers.reserve(o.threads);
        for (std::uint32_t t = 0; t < o.threads; ++t) {
            const std::uint64_t target_steps = base + (t < rem ? 1U : 0U);
            workers.emplace_back([&, t, target_steps] {
                if (target_steps == 0) {
                    worker_ok[t] = true;
                    return;
                }
                asio::io_context io;
                RunConfig rcfg;
                rcfg.thread_id = "lr-core-r" + std::to_string(repetition) + "-w" + std::to_string(t);
                rcfg.max_steps = static_cast<int>(target_steps) + 16;
                rcfg.input     = json{{"counter", 0}, {"target", target_steps}};
                RunMetadata meta;
                meta.shared_scheduler = true;
                auto fut = asio::co_spawn(io.get_executor(), engine->run_async(std::move(rcfg), std::move(meta)),
                                          asio::use_future);
                io.run();
                const auto res   = fut.get();
                worker_ok[t]     = res.status() == RunStatus::Completed;
                worker_counts[t] = res.channel<std::uint64_t>("counter");
            });
        }
        for (auto& w : workers) w.join();
        for (std::uint32_t t = 0; t < o.threads; ++t) {
            all_ok = all_ok && worker_ok[t];
            total_counter += worker_counts[t];
        }
    }
    const auto t1 = now_ns();

    ScenarioOutcome out;
    out.wall_ms      = static_cast<double>(t1 - t0) / 1e6;
    out.stored_bytes = directory_db_bytes(stores.directory);
    out.check_ok     = all_ok && total_counter == o.steps;
    return out;
}

struct Repetition {
    json   line;
    bool   ok            = false;
    double wall_ms       = 0.0;
    double steps_per_sec = 0.0;
};

Repetition run_repetition(const Options& o, std::uint32_t repetition) {
    Repetition out;
    json&      line      = out.line;
    line["scenario"]     = o.scenario;
    line["store"]        = o.store;
    line["write_format"] = o.store == "sqlite" ? json(o.write_format) : json("n/a");
    line["steps"]        = o.steps;
    line["threads"]      = o.threads;
    line["payload_bytes"] = o.payload_bytes;
    line["repetition"]   = repetition;

    std::unique_ptr<Stores> stores;
    try {
        stores = open_stores(o, repetition);
        ScenarioOutcome outcome;
        if (o.scenario == "commands") outcome = run_commands(o, *stores, repetition);
        else if (o.scenario == "context") outcome = run_context(o, *stores, repetition);
        else if (o.scenario == "hooks") outcome = run_hooks(o, *stores, repetition);
        else if (o.scenario == "catalog_fanout") outcome = run_catalog_fanout(o, *stores, repetition);
        else outcome = run_core_attempts(o, *stores, repetition);

        out.wall_ms       = outcome.wall_ms;
        out.steps_per_sec = outcome.wall_ms > 0.0
                                ? static_cast<double>(o.steps) / (outcome.wall_ms / 1000.0)
                                : 0.0;
        out.ok              = outcome.check_ok;
        line["wall_ms"]     = out.wall_ms;
        line["steps_per_sec"] = out.steps_per_sec;
        line["check_ok"]    = out.ok;
        line["peak_rss_kb"] = peak_rss_kb();
        line["stored_bytes"] = o.store == "sqlite" ? json(outcome.stored_bytes) : json("n/a");
    } catch (const std::invalid_argument&) {
        throw;
    } catch (const std::exception& err) {
        line["wall_ms"]       = 0.0;
        line["steps_per_sec"] = 0.0;
        line["check_ok"]      = false;
        line["error"]         = err.what();
        line["peak_rss_kb"]   = peak_rss_kb();
        out.ok                = false;
    }

    if (stores && o.cleanup && !stores->directory.empty()) {
        std::error_code             ec;
        const std::filesystem::path dir = stores->directory;
        stores.reset();
        std::filesystem::remove_all(dir, ec);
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

    std::vector<double> walls, sps;
    std::uint32_t       ok_count = 0;
    bool                refused  = false;
    try {
        for (std::uint32_t rep = 1; rep <= o.repetitions; ++rep) {
            const Repetition result = run_repetition(o, rep);
            std::cout << "LONGRUN_RESULT " << result.line.dump() << std::endl;
            if (result.ok) {
                ++ok_count;
                walls.push_back(result.wall_ms);
                sps.push_back(result.steps_per_sec);
            }
        }
    } catch (const std::invalid_argument& error) {
        std::cerr << "error: " << error.what() << "\n";
        refused = true;
    }

    json summary{{"scenario", o.scenario},
                 {"store", o.store},
                 {"write_format", o.store == "sqlite" ? json(o.write_format) : json("n/a")},
                 {"steps", o.steps},
                 {"threads", o.threads},
                 {"payload_bytes", o.payload_bytes},
                 {"repetitions", o.repetitions},
                 {"repetitions_ok", ok_count},
                 {"build_type", NEOGRAPH_BENCH_BUILD_TYPE},
                 {"median_wall_ms", median(walls)},
                 {"median_steps_per_sec", median(sps)}};
    std::cout << "LONGRUN_SUMMARY " << summary.dump() << std::endl;
    if (refused) return 2;
    return ok_count == o.repetitions ? 0 : 1;
}

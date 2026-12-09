// What the store conformance suites cannot reach: the adapters of wasm/js_stores.h driven by a JavaScript store whose
// methods settle Promises in later tasks of the host's event loop. A Promise settles only when this module has returned
// to JavaScript, so nothing here waits: wasm/test/js_stores_test.mjs starts a scenario, runs the host's tasks one at a
// time between awaits of its own, and reads the outcome.
//
//   ng_check_begin(scenario, plain, other)  starts a scenario on a HostLoop over a host that runs a task only when asked
//   ng_check_step()                         runs one task of the host; 0 when none is ready
//   ng_check_state()                        0 running, 1 finished, 2 failed
//   ng_check_report()                       the scenario's findings, as JSON
//   ng_check_end()                          destroys the loop, and with it every coroutine that has not finished
//
// `plain` and `other` are handles of stores objects registered with the bridge (wasm/stores.mjs). What each scenario
// expects of them is in the scenario's comment.
#include "js_stores.h"
#include "js_store_codec.h"
#include "js_v3_wire.h"
#include "memory_stores.h"
#include "memory_transition_store_shadow.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "record_v3_stream.h"
#include "transition_history_fold.h"
#include "transition_validator.h"
#if NEOGRAPH_BUILD_SQLITE
#include "sqlite_stores.h"
#endif
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
#define ZDICT_STATIC_LINKING_ONLY
#include <zdict.h>
#include <zstd.h>
#include "sha256.h"
#endif

#include <neograph/async/host_loop.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/graph/compiler.h>
#include <neograph/graph/configuration_failure.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/loader.h>
#include <neograph/graph/node.h>
#include <neograph/graph/safe_point.h>
#include <neograph/graph/types.h>
#include <neograph/json.h>
#include <neograph/program/program.h>
#include <neograph/program/store.h>
#include <neograph/program/transition_store.h>
#include <neograph/tool.h>
#include <neograph/tool_execution.h>

#include <runtime/host.h>

#include <asio/bind_cancellation_slot.hpp>
#include <asio/cancellation_signal.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>

#include <emscripten.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

using neograph::json;
namespace async      = neograph::async;
namespace graph      = neograph::graph;
namespace program    = neograph::program;
namespace wasm       = neograph::wasm;
namespace memory_v3  = program::detail::memory_v3;
namespace record_v3  = program::detail::record_v3;
namespace transition = program::detail::transition;

namespace {

// The host's own loop: it queues what it is given and runs it when the driver asks, as a JavaScript host runs its
// microtasks and timers.
class StepHost final : public sp::runtime::Executor {
public:
    void post(Task task) override { ready_.push_back(std::move(task)); }
    Timer schedule(sp::runtime::SteadyTime at, Task task) override {
        const auto id = ++last_timer_;
        timers_.emplace(id, Timed{at, std::move(task)});
        return id;
    }
    void cancel(Timer id) noexcept override { timers_.erase(id); }
    sp::runtime::SteadyTime now() const noexcept override { return std::chrono::steady_clock::now(); }
    sp::runtime::WallTime wall_now() const noexcept override { return std::chrono::system_clock::now(); }
    bool in_thread() const noexcept override { return running_ != 0; }
    bool host_pumped() const noexcept override { return true; }
    void shutdown() noexcept override {}

    bool step() {
        for (auto it = timers_.begin(); it != timers_.end();) {
            if (it->second.at <= now()) {
                ready_.push_back(std::move(it->second.task));
                it = timers_.erase(it);
            } else {
                ++it;
            }
        }
        if (ready_.empty()) return false;
        auto task = std::move(ready_.front());
        ready_.pop_front();
        ++running_;
        try {
            task();
        } catch (...) {
            --running_;
            throw;
        }
        --running_;
        return true;
    }
    std::size_t ready() const { return ready_.size(); }

private:
    struct Timed {
        sp::runtime::SteadyTime at;
        Task                    task;
    };
    std::deque<Task>       ready_;
    std::map<Timer, Timed> timers_;
    Timer                  last_timer_ = 0;
    unsigned               running_    = 0;
};

class OneNode final : public graph::GraphNode {
public:
    explicit OneNode(std::string name) : name_(std::move(name)) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput) override {
        graph::NodeOutput out;
        out.writes.push_back(graph::ChannelWrite{"value", json("hosted")});
        co_return out;
    }

private:
    std::string name_;
};

// A one-node Program, admitted into the Program store it is given.
struct Fixture {
    program::RegistrySnapshot                registry;
    program::AdmissionProfile                profile;
    program::PolicySnapshot                  policy;
    std::shared_ptr<program::ProgramStore>   store;
    std::shared_ptr<program::ProgramCatalog> catalog;
    std::shared_ptr<graph::CheckpointStore>  checkpoints = std::make_shared<graph::InMemoryCheckpointStore>();
    program::ProgramBundle                   bundle;

    static program::ExecutableManifest manifest(program::ExecutableKind kind, std::string name, char implementation) {
        return program::ExecutableManifest{{kind, std::move(name), "1.0.0", "sha256:" + std::string(64, implementation)},
                                           program::EffectMode::Brokered, "attestation:store-checks", {}, {}, {}};
    }

    explicit Fixture(std::shared_ptr<program::ProgramStore> program_store)
        : registry(make_registry()),
          profile(make_profile(registry)),
          policy(make_policy(profile)),
          store(std::move(program_store)),
          catalog(std::make_shared<program::ProgramCatalog>(
              program::CatalogConfig{store, registry, std::make_shared<program::EngineGenerationCache>(),
                                     "store-checks/v1"})),
          bundle(compile(registry)) {}

    static program::RegistrySnapshot make_registry() {
        program::RegistrySnapshotBuilder builder;
        builder.add_node(
            manifest(program::ExecutableKind::Node, "store-one-node", '1'),
            [](const std::string& name, const json&, const graph::NodeContext&) { return std::make_unique<OneNode>(name); },
            json{{"type", "object"}}, json{{"writes", json::array({"value"})}, {"exports", json::array({"value"})}});
        builder.add_reducer(manifest(program::ExecutableKind::Reducer, "store-overwrite", '3'),
                            [](const json&, const json& incoming) { return json(incoming); });
        return std::move(builder).build();
    }

    static program::AdmissionProfile make_profile(const program::RegistrySnapshot& registry) {
        program::AdmissionProfileBuilder profile_builder;
        profile_builder.id("store-profile")
            .semantic_version("1.0.0")
            .registry(registry)
            .mode(program::AdmissionMode::MultiTenant)
            .max_program_schema_version(program::PROGRAM_SCHEMA_VERSION_V4)
            .allow_source_kind(program::SourceKind::CppBuilder)
            .allow_effect_mode(program::EffectMode::Brokered);
        for (const auto& identity : registry.identities()) profile_builder.allow_executable(identity);
        return std::move(profile_builder).build();
    }

    static program::PolicySnapshot make_policy(const program::AdmissionProfile& profile) {
        program::PolicySnapshotBuilder policy_builder;
        policy_builder.id("store-policy")
            .semantic_version("1.0.0")
            .owner_scope("store:tenant")
            .admission_profile(profile)
            .budget_ceiling(program::BudgetLimits{10000, 1000, 1000, 4, 32, 20, 4, 4, 32});
        return std::move(policy_builder).build();
    }

    static program::ProgramBundle compile(const program::RegistrySnapshot& registry) {
        const json document{
            {"program_schema_version", 1},
            {"input_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
            {"output_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
            {"root",
             json{{"op", "call_core"},
                  {"name", "main"},
                  {"definition",
                   json{{"schema_version", 1},
                        {"name", "main"},
                        {"channels", json{{"value", json{{"reducer", "store-overwrite"}, {"initial", ""}}}}},
                        {"nodes", json{{"work", json{{"type", "store-one-node"}}}}},
                        {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                               json{{"from", "work"}, {"to", "__end__"}}})},
                        {"conditional_edges", json::array()}}}}},
            {"declared_budget_requirements",
             json::array({
                 json{{"resource", "wall_time_ms"}, {"minimum", 1}, {"maximum", 10000}},
                 json{{"resource", "model_tokens"}, {"minimum", 0}, {"maximum", 1000}},
                 json{{"resource", "monetary_microunits"}, {"minimum", 0}, {"maximum", 1000}},
                 json{{"resource", "max_concurrency"}, {"minimum", 1}, {"maximum", 1}},
                 json{{"resource", "max_program_operations"}, {"minimum", 1}, {"maximum", 1}},
                 json{{"resource", "max_core_steps"}, {"minimum", 1}, {"maximum", 20}},
                 json{{"resource", "max_dynamic_compiles"}, {"minimum", 0}, {"maximum", 0}},
                 json{{"resource", "max_child_depth"}, {"minimum", 0}, {"maximum", 0}},
                 json{{"resource", "max_total_children"}, {"minimum", 0}, {"maximum", 0}},
             })}};
        program::ProgramCompiler compiler(registry, {"store-checks/v1"});
        return compiler.compile(program::ProgramSource::from_cpp_builder("store:checks", 1, document));
    }

    asio::awaitable<program::ProgramVersion> admit() {
        co_return co_await catalog->admit_async(bundle, program::ProgramAdmission{"store:tenant", profile, policy, {}});
    }

    program::RuntimeConfig config(std::shared_ptr<program::ProgramTransitionStore> transitions) const {
        return program::RuntimeConfig{catalog, checkpoints, {}, std::move(transitions), 1};
    }
};

program::ProgramInvocation invocation(std::string trace) {
    return program::ProgramInvocation{json::object(), program::RunBudget{10000, 1000, 1000, 1, 1, 20, 0, 0, 0},
                                      std::move(trace), {}};
}

// ---------------------------------------------------------------------------------------------------------------

struct Run {
    std::shared_ptr<StepHost>    host = std::make_shared<StepHost>();
    std::optional<async::HostLoop> loop;
    wasm::JsStoreSet             plain, other;
    int                          sqlite_set_id = 0;
    std::uint64_t                steps = 0;
    int                          state = 0;  // 0 running, 1 finished, 2 failed
    json                         report = json::object();
    asio::cancellation_signal    cancel;
    std::uint64_t                steps_at_call = 0;
};

std::unique_ptr<Run>                     run;
std::string                              report_text;
std::string                              bridge_text;
std::optional<wasm::JsStoreAdaptOptions> g_v3_adapt_plain_override;
std::optional<wasm::JsStoreAdaptOptions> g_v3_adapt_other_override;
std::vector<std::uint8_t>                g_trained_dict_bytes;
std::string                              g_trained_dict_meta_text;

wasm::JsStoreAdaptOptions make_v3_adapt_opts(const std::optional<wasm::JsStoreAdaptOptions>& over,
                                             int contract_version) {
    if (contract_version == wasm::kJsTransitionContractV3 && over.has_value()) {
        wasm::JsStoreAdaptOptions opts   = *over;
        opts.transition_contract_version = contract_version;
        opts.require_v3_contract         = true;
        return opts;
    }
    return wasm::JsStoreAdaptOptions{contract_version, contract_version == wasm::kJsTransitionContractV3};
}

// The class of a C++ exception, as the contract names it.
std::string class_of(const std::exception& error) {
    if (dynamic_cast<const std::invalid_argument*>(&error)) return "invalid_argument";
    if (dynamic_cast<const std::out_of_range*>(&error)) return "out_of_range";
    if (dynamic_cast<const std::domain_error*>(&error)) return "domain_error";
    if (dynamic_cast<const std::length_error*>(&error)) return "length_error";
    if (dynamic_cast<const std::logic_error*>(&error)) return "logic_error";
    if (dynamic_cast<const std::system_error*>(&error)) return "system_error";
    if (dynamic_cast<const std::runtime_error*>(&error)) return "runtime_error";
    return "exception";
}

json describe(std::exception_ptr error) {
    json out = json::object();
    try {
        std::rethrow_exception(error);
    } catch (const std::exception& failure) {
        out["type"]    = class_of(failure);
        out["message"] = std::string(failure.what());
    } catch (...) {
        out["type"]    = "unknown";
        out["message"] = "";
    }
    return out;
}

// One call of a scenario: what it returned or threw. A value is never a default.
template <class T>
asio::awaitable<void> attempt(json& rows, const char* name, asio::awaitable<T> call) {
    json row    = json::object();
    row["call"] = name;
    try {
        (void)co_await std::move(call);
        row["outcome"] = "value";
    } catch (...) {
        row["outcome"]   = "exception";
        auto detail      = describe(std::current_exception());
        row["type"]      = detail["type"];
        row["message"]   = detail["message"];
    }
    rows.push_back(row);
}

// Calls a spread of operations whose arguments need no stored value: a result of each kind (an optional record, a list,
// a struct of values, an enum, a bool). The stores object decides what each call does.
asio::awaitable<void> probe(const wasm::JsStoreSet& stores, json& rows) {
    static const std::vector<std::string> none;
    co_await attempt(rows, "transitions.load", stores.transitions->load("store:tenant", "run-1"));
    co_await attempt(rows, "transitions.latest", stores.transitions->latest("store:tenant", "run-1"));
    co_await attempt(rows, "transitions.loadRunPublicationHead",
                     stores.transitions->load_run_publication_head("store:tenant", "run-1"));
    co_await attempt(rows, "transitions.loadEvents", stores.transitions->load_events("store:tenant", "run-1", 0));
    co_await attempt(rows, "transitions.loadEffectiveRuntimeState",
                     stores.transitions->load_effective_runtime_state("store:tenant", "run-1"));
    co_await attempt(rows, "programs.getVersion", stores.programs->get_version("store:tenant", "version-1"));
    co_await attempt(rows, "programs.compareActivate",
                     stores.programs->compare_activate("store:tenant", 0, "version-1", "policy-1"));
    co_await attempt(rows, "programs.listVersions", stores.programs->list_versions("store:tenant"));
    co_await attempt(rows, "programs.collectGarbage", stores.programs->collect_garbage("store:tenant", none));
    program::ProgramCoreToolGrantContext context{"store:tenant", "version-1", "run-1", "op-1", 1, "binding-1"};
    co_await attempt(rows, "grants.revoke", stores.grants->revoke(context));
    co_await attempt(rows, "grants.admit",
                     stores.grants->admit({"store:tenant", "version-1", "run-1", "op-1", 1, "binding-1", "grant-1"}));
    co_await attempt(rows, "transitions.loadJavascriptCommands",
                     stores.transitions->load_javascript_commands("store:tenant", "run-1", 0));
    co_await attempt(rows, "programs.getActivation", stores.programs->get_activation("store:tenant"));
    co_await attempt(rows, "fragments.load", stores.fragments->load("fragment-1"));
    co_await attempt(rows, "fragments.findPublishedLineage",
                     stores.fragments->find_published_lineage("store:tenant", "run-1", "operation-1"));
    co_await attempt(rows, "modules.get", stores.modules->get("store:tenant", "module-1"));
}

// Runs the Program of the fixture over `programs` and `transitions` and returns its result.
asio::awaitable<program::ProgramResult> run_program(Run& state, Fixture& fixture,
                                                     std::shared_ptr<program::ProgramTransitionStore> transitions,
                                                     std::string trace, program::ProgramVersion version) {
    auto config     = fixture.config(std::move(transitions));
    config.executor = state.loop->executor();
    program::ProgramRuntime runtime(std::move(config));
    co_return co_await runtime.run_async("store:tenant", version, invocation(std::move(trace)));
}

// -----------------------------------------------------------------------------------------------------------------
// Scenario 0. `other` returns a Promise from every method, which settles in a later task of the JavaScript event loop.
// A Program is run over `plain` first, so that `other` has a run to read. The coroutine reads it through `other`: it
// must suspend, wake no turn while the Promise is pending, and go on in a turn of the loop, on the loop's executor.
asio::awaitable<int> scenario_pending(Run& state) {
    Fixture fixture(state.plain.programs);
    const auto version = co_await fixture.admit();
    const auto result  = co_await run_program(state, fixture, state.plain.transitions, "pending-seed", version);
    const std::string run_id = result.run_id();

    auto& out = state.report;
    out["seed_status"]    = result.status() == program::ProgramTerminalStatus::Completed ? "completed" : "other";
    out["in_turn_before"] = async::in_host_turn();
    state.steps_at_call   = state.steps;
    const auto before     = wasm::js_store_stats();
    const auto record     = co_await state.other.transitions->load("store:tenant", run_id);
    const auto after      = wasm::js_store_stats();
    out["in_turn_after"]  = async::in_host_turn();
    out["on_loop_executor"] = (co_await asio::this_coro::executor) == state.loop->executor();
    out["record_found"]   = record.has_value();
    out["record_matches"] = record && record->run_id() == run_id;
    out["steps_across_call"] = static_cast<unsigned long long>(state.steps - state.steps_at_call);
    out["pending_calls"]  = static_cast<unsigned long long>(after.pending - before.pending);
    out["completed_calls"] = static_cast<unsigned long long>(after.completed - before.completed);
    // A value that is not there is a null, not a failure, and the next call goes on in the same turn as this one.
    const auto missing = co_await state.other.transitions->load("store:tenant", "no-such-run");
    out["missing_is_null"] = !missing.has_value();
    co_return 0;
}

// Scenario 1. `plain` returns values, not Promises. Ten calls of every kind complete in the turn that made them: the
// host runs exactly one task for the whole scenario (the one that starts the coroutine).
asio::awaitable<int> scenario_immediate(Run& state) {
    json rows = json::array();
    for (int index = 0; index < 10; ++index) co_await probe(state.plain, rows);
    state.report["calls"] = static_cast<unsigned long long>(rows.size());
    state.report["rows"]  = rows;
    co_return 0;
}

// Scenarios 2 and 3. `other` throws, rejects, or returns a malformed value from the operations of probe(); the report
// lists what each call did.
asio::awaitable<int> scenario_probe(Run& state) {
    json rows = json::array();
    co_await probe(state.other, rows);
    state.report["rows"] = rows;
    co_return 0;
}

// Scenario 4. `other` has some methods that return values and some that return Promises, and the coroutine uses the
// ones after the others: a Program runs over it, and the run is read back through both kinds.
asio::awaitable<int> scenario_mixed(Run& state) {
    Fixture fixture(state.other.programs);
    const auto version = co_await fixture.admit();
    const auto result  = co_await run_program(state, fixture, state.other.transitions, "mixed", version);
    state.report["status"] = result.status() == program::ProgramTerminalStatus::Completed ? "completed" : "other";
    const auto stored      = co_await state.other.programs->get_version("store:tenant", version.id());
    state.report["version_read_back"] = stored.has_value() && stored->id() == version.id();
    const auto record      = co_await state.other.transitions->load("store:tenant", result.run_id());
    state.report["run_read_back"] = record.has_value() && record->run_id() == result.run_id();
    const auto stats = wasm::js_store_stats();
    state.report["pending_calls"]   = static_cast<unsigned long long>(stats.pending);
    state.report["immediate_calls"] = static_cast<unsigned long long>(stats.immediate);
    co_return 0;
}

// Scenarios 5 and 6. `other` returns a Promise that stays pending until JavaScript settles it. The coroutine waits on
// it; in scenario 5 the loop is destroyed under it, in scenario 6 the coroutine is cancelled. The Promise settles
// afterwards, and its outcome must be dropped.
asio::awaitable<int> scenario_wait(Run& state) {
    state.report["started"] = true;
    try {
        (void)co_await state.other.transitions->load("store:tenant", "run-1");
        state.report["resumed"] = true;
    } catch (...) {
        state.report["cancelled"] = describe(std::current_exception());
        throw;
    }
    co_return 0;
}

// Scenarios 8 and 9. A Program over adapters whose methods all return Promises (8) or whose transition store rejects
// every call (9), with the Program store (9) answering at once so that the version is admitted.
asio::awaitable<int> scenario_program(Run& state, bool rejecting) {
    Fixture fixture(rejecting ? state.plain.programs : state.other.programs);
    const auto version = co_await fixture.admit();
    state.report["admitted"]   = !version.id().empty();
    state.report["version_id"] = version.id();
    try {
        const auto result = co_await run_program(state, fixture, state.other.transitions,
                                                 rejecting ? "rejecting" : "promised", version);
        state.report["status"] = result.status() == program::ProgramTerminalStatus::Completed ? "completed" : "failed";
        state.report["run_id"] = result.run_id();
        if (result.status() == program::ProgramTerminalStatus::Completed) {
            const auto stored = co_await state.other.transitions->load("store:tenant", result.run_id());
            state.report["run_read_back"] = stored.has_value();
            const auto head = co_await state.other.transitions->load_run_publication_head("store:tenant", result.run_id());
            state.report["head_read_back"] = head.has_value();
            const auto stored_version = co_await state.other.programs->get_version("store:tenant", version.id());
            state.report["version_read_back"] = stored_version.has_value();
            const auto resolved = co_await fixture.catalog->resolve_version_async("store:tenant", version.id());
            state.report["catalog_read"] = resolved.has_value();
        }
    } catch (...) {
        state.report["status"]    = "exception";
        auto detail               = describe(std::current_exception());
        state.report["type"]      = detail["type"];
        state.report["message"]   = detail["message"];
    }
    const auto stats = wasm::js_store_stats();
    state.report["pending_calls"]   = static_cast<unsigned long long>(stats.pending);
    state.report["completed_calls"] = static_cast<unsigned long long>(stats.completed);
    state.report["waiting"]         = static_cast<unsigned long long>(stats.waiting);
    co_return 0;
}

// Scenario 10. A Tool that implements only the synchronous execute(), awaited through its default asynchronous entry
// on the loop. This build has no worker thread to run execute() on: the await ends with a typed refusal that says the
// tool did not run, and execute() is never called. No stores are used.
class SynchronousTool final : public neograph::Tool {
public:
    neograph::ChatTool get_definition() const override {
        return {"synchronous", "a tool without an asynchronous entry", json{{"type", "object"}}};
    }
    std::string execute(const json&) override {
        ++executed;
        return "ran";
    }
    std::string get_name() const override { return "synchronous"; }

    unsigned executed = 0;
};

asio::awaitable<int> scenario_synchronous_tool(Run& state) {
    SynchronousTool tool;
    try {
        (void)co_await tool.execute_async(json::object());
        state.report["outcome"] = "value";
    } catch (...) {
        const auto error        = std::current_exception();
        state.report["outcome"] = "exception";
        state.report["error"]   = describe(error);
        try {
            std::rethrow_exception(error);
        } catch (const std::exception& failure) {
            state.report["typed"] = dynamic_cast<const neograph::SynchronousToolUnavailable*>(&failure) != nullptr;
            state.report["configuration_failure"] = dynamic_cast<const graph::ConfigurationFailure*>(&failure) != nullptr;
            const auto* refusal = dynamic_cast<const neograph::ToolRequestRefusal*>(&failure);
            state.report["refused_before_running"] = refusal != nullptr;
            state.report["retryable"]              = refusal != nullptr && refusal->retryable();
        } catch (...) {
        }
    }
    state.report["executed"] = static_cast<unsigned long long>(tool.executed);
    co_return 0;
}

#if NEOGRAPH_BUILD_SQLITE
asio::awaitable<int> scenario_sqlite_native(Run& state) {
    auto* set = wasm::find_sqlite_stores(state.sqlite_set_id);
    if (!set) throw std::invalid_argument("no SQLite store set for scenario 11");
    Fixture fixture(set->programs);
    fixture.checkpoints = set->checkpoints;
    const auto version = co_await fixture.admit();
    state.report["admitted"]   = !version.id().empty();
    state.report["version_id"] = version.id();
    const auto result = co_await run_program(state, fixture, set->transitions, "sqlite-native", version);
    state.report["status"] = result.status() == program::ProgramTerminalStatus::Completed ? "completed" : "other";
    state.report["run_id"] = result.run_id();
    const auto stored = co_await set->transitions->load("store:tenant", result.run_id());
    state.report["run_read_back"] = stored.has_value();
    const auto head = co_await set->transitions->load_run_publication_head("store:tenant", result.run_id());
    state.report["head_read_back"] = head.has_value();
    const auto stored_version = co_await set->programs->get_version("store:tenant", version.id());
    state.report["version_read_back"] = stored_version.has_value();
    const auto grant_admission = co_await set->grants->admit(
        {"store:tenant", version.id(), result.run_id(), "op-1", 1, "binding-1", "grant-1"});
    const auto grant_loaded = co_await set->grants->load(
        {"store:tenant", version.id(), result.run_id(), "op-1", 1, "binding-1"});
    state.report["grant_read_back"] =
        grant_admission == program::ProgramCoreToolGrantAdmission::Admitted &&
        grant_loaded.has_value() && grant_loaded->grant_id == "grant-1";
    co_return 0;
}
#endif

constexpr const char* kV3Owner = "store:tenant";

std::string v3_digest(char c) { return "sha256:" + std::string(64, c); }

program::RunBudget v3_parent_budget() { return {100000, 1000, 1000, 4, 100, 100, 4, 3, 8}; }
program::RunBudget v3_child_grant() { return {100, 10, 10, 1, 10, 10, 2, 2, 3}; }
program::RunBudget v3_leaf_grant() { return {100, 10, 10, 1, 5, 5, 0, 0, 0}; }

program::ProgramEvent v3_make_event(const std::string& run_id, std::uint64_t sequence, program::ProgramEventKind kind,
                                    program::ProgramEventPayload payload, std::int64_t time,
                                    std::string version_id = v3_digest('1'),
                                    std::string bundle_id  = v3_digest('2'),
                                    std::uint64_t attempt  = 1) {
    program::ProgramEvent ev;
    ev.sequence           = sequence;
    ev.timestamp_ms       = time;
    ev.run_id             = run_id;
    ev.program_version_id = std::move(version_id);
    ev.bundle_id          = std::move(bundle_id);
    ev.operation_id       = "root";
    ev.core_generation_id = v3_digest('4');
    ev.core_run_id        = program::program_root_core_thread_id(run_id, v3_digest('4'));
    ev.trace_id           = "trace-" + run_id;
    ev.kind               = kind;
    ev.payload            = std::move(payload);
    ev.attempt            = attempt;
    return program::ProgramEvent::create(std::move(ev));
}

program::ProgramRunRecordData v3_copy_run(const program::ProgramRunRecord& run) {
    program::ProgramRunRecordData data;
    data.owner_scope                      = run.owner_scope();
    data.run_id                           = run.run_id();
    data.program_version_id               = run.program_version_id();
    data.bundle_id                        = run.bundle_id();
    data.binding_fingerprint              = run.binding_fingerprint();
    data.invocation                       = run.invocation();
    if (run.logical_run_id() != run.run_id()) data.logical_run_id = run.logical_run_id();
    data.child_depth                      = run.child_depth();
    data.continuation                     = run.continuation();
    data.remaining_budget                 = run.remaining_budget();
    data.exact_checkpoint                 = run.exact_checkpoint();
    data.exact_checkpoint_content_id      = run.exact_checkpoint_content_id();
    data.attempt_resume                   = run.attempt_resume();
    data.settled_branches                 = run.settled_branches();
    data.pending_input                    = run.pending_input();
    data.pending_effect                   = run.pending_effect();
    data.terminal_result                  = run.terminal_result();
    data.fork_receipt                     = run.fork_receipt();
    data.journal_head                     = run.journal_head();
    data.fork_source_run_id               = run.fork_source_run_id();
    data.fork_source_program_version_id   = run.fork_source_program_version_id();
    data.fork_source_checkpoint_id        = run.fork_source_checkpoint_id();
    data.recorded_binding_set_fingerprint = run.recorded_binding_set_fingerprint();
    data.event_sequence                   = run.event_sequence();
    data.effect_sequence                  = run.effect_sequence();
    data.created_at_ms                    = run.created_at_ms();
    data.updated_at_ms                    = run.updated_at_ms();
    return data;
}

program::ProgramTransitionPublication v3_with_run_data(
    program::ProgramTransitionPublication pub, const std::function<void(program::ProgramRunRecordData&)>& edit) {
    auto data = v3_copy_run(pub.run_record);
    edit(data);
    pub.run_record = program::ProgramRunRecord::create(std::move(data));
    return pub;
}

program::ProgramTransitionPublication v3_first_pub(const std::string& run_id, const program::RunBudget& granted,
                                                   std::int64_t time, const std::string& parent_id = {},
                                                   std::uint32_t depth = 0,
                                                   std::string version_id = v3_digest('1'),
                                                   std::string bundle_id  = v3_digest('2')) {
    auto journal = program::ProgramJournalRecord::create(
        {{}, run_id, version_id, bundle_id, 1, {"root", program::ContinuationState::Running, 1},
         granted, {}, std::nullopt, time});
    program::RunInvocation inv;
    inv.owner_scope        = kV3Owner;
    inv.agent_id           = "agent-a";
    inv.program_version_id = version_id;
    inv.run_id             = run_id;
    inv.parent_run_id      = parent_id;
    inv.budget             = granted;
    inv.input              = json{{"input", 1}};
    inv.message_sequence   = 1;
    inv.idempotency_key    = "idem-" + run_id;
    inv.correlation_id     = "trace-" + run_id;

    program::ProgramRunRecordData data;
    data.owner_scope         = kV3Owner;
    data.run_id              = run_id;
    data.program_version_id  = std::move(version_id);
    data.bundle_id           = std::move(bundle_id);
    data.binding_fingerprint = v3_digest('3');
    data.invocation          = std::move(inv);
    data.child_depth         = depth;
    data.continuation        = journal.continuation;
    data.remaining_budget    = granted;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = time;
    data.updated_at_ms       = time;
    auto run                 = program::ProgramRunRecord::create(std::move(data));
    const auto ev = v3_make_event(run_id, 1, program::ProgramEventKind::Started,
                                  program::ProgramStartedEvent{granted}, time,
                                  run.program_version_id(), run.bundle_id());
    return {std::move(run), std::move(journal), {ev}, {}};
}

program::ProgramTransitionPublication v3_next_pub(const program::ProgramTransitionPublication& previous,
                                                  std::int64_t time) {
    const auto& prev = previous.run_record;
    auto journal = program::ProgramJournalRecord::create(
        {previous.journal_record.id, prev.run_id(), prev.program_version_id(), prev.bundle_id(),
         previous.journal_record.sequence + 1, prev.continuation(), prev.remaining_budget(),
         previous.journal_record.inflight_reservation, previous.journal_record.core_checkpoint, time});
    auto data          = v3_copy_run(prev);
    data.journal_head  = journal.id;
    data.updated_at_ms = time;
    return {program::ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
}

program::ProgramTransitionPublication v3_interrupt_effect_pub(
    const program::ProgramTransitionPublication& previous,
    const program::ProgramPendingEffect&         effect,
    const std::string&                           checkpoint_id,
    std::int64_t                                 time) {
    const auto& prev = previous.run_record;
    const auto  cp   = program::CoreCheckpointIdentity{
        "main", v3_digest('4'), program::program_root_core_thread_id(prev.run_id(), v3_digest('4')),
        checkpoint_id, 1};
    auto cont  = prev.continuation();
    cont.state = program::ContinuationState::Interrupted;
    auto journal = program::ProgramJournalRecord::create(
        {previous.journal_record.id, prev.run_id(), prev.program_version_id(), prev.bundle_id(),
         previous.journal_record.sequence + 1, cont, prev.remaining_budget(),
         previous.journal_record.inflight_reservation, cp, time});
    program::ProgramResultData res_d;
    res_d.status             = program::ProgramTerminalStatus::Interrupted;
    res_d.run_id             = prev.run_id();
    res_d.program_version_id = prev.program_version_id();
    res_d.bundle_id          = prev.bundle_id();
    res_d.operation_id       = cont.operation_id;
    res_d.attempt            = cont.attempt;
    res_d.output             = json::object();
    res_d.remaining_budget   = prev.remaining_budget();
    res_d.checkpoint         = cp;
    res_d.interrupt          = program::ProgramInterrupt{"main", {{"value", "effect"}}, std::nullopt, effect};
    auto data                = v3_copy_run(prev);
    data.continuation        = cont;
    data.exact_checkpoint    = cp;
    data.pending_effect      = effect;
    data.terminal_result     = program::ProgramResult::create(std::move(res_d));
    data.journal_head        = journal.id;
    data.event_sequence      = prev.event_sequence() + 1;
    data.effect_sequence     = prev.effect_sequence() + 1;
    data.updated_at_ms       = time;
    auto ev = v3_make_event(prev.run_id(), data.event_sequence, program::ProgramEventKind::Terminal,
                            program::ProgramTerminalEvent{program::ProgramTerminalStatus::Interrupted},
                            time, prev.program_version_id(), prev.bundle_id(), cont.attempt);
    return {program::ProgramRunRecord::create(std::move(data)),
            std::move(journal),
            {std::move(ev)},
            {{data.effect_sequence, effect}}};
}

program::ProgramTransitionPublication v3_resume_effect_pub(
    const program::ProgramTransitionPublication& previous,
    std::int64_t                                 time,
    std::size_t                                  extra_started_events = 0) {
    const auto& prev = previous.run_record;
    auto        cont = prev.continuation();
    cont.state       = program::ContinuationState::Running;
    cont.attempt += 1;
    auto journal = program::ProgramJournalRecord::create(
        {previous.journal_record.id, prev.run_id(), prev.program_version_id(), prev.bundle_id(),
         previous.journal_record.sequence + 1, cont, prev.remaining_budget(),
         previous.journal_record.inflight_reservation, previous.journal_record.core_checkpoint, time});
    auto data         = v3_copy_run(prev);
    data.continuation = cont;
    data.terminal_result.reset();
    if (prev.pending_effect()) {
        data.pending_effect = prev.pending_effect()
                                  ->submit(prev.pending_effect()->call_id(), prev.pending_effect()->effect_id(),
                                           json{{"ok", true}}, static_cast<std::uint64_t>(time))
                                  .value;
    }
    data.journal_head   = journal.id;
    data.event_sequence = prev.event_sequence() + extra_started_events;
    data.updated_at_ms  = time;
    std::vector<program::ProgramEvent> events;
    events.reserve(extra_started_events);
    for (std::size_t i = 0; i < extra_started_events; ++i) {
        events.push_back(v3_make_event(
            prev.run_id(), prev.event_sequence() + 1 + i, program::ProgramEventKind::Started,
            program::ProgramStartedEvent{prev.remaining_budget()}, time + static_cast<std::int64_t>(i),
            prev.program_version_id(), prev.bundle_id(), cont.attempt));
    }
    return {program::ProgramRunRecord::create(std::move(data)), std::move(journal), std::move(events), {}};
}

program::ProgramPendingEffect v3_pending_effect(std::string effect_id) {
    program::ProgramPendingEffectData data;
    data.operation_id         = "root";
    data.call_id              = "effect-call";
    data.effect_id            = std::move(effect_id);
    data.result_schema        = {{"type", "object"}, {"additionalProperties", true}};
    data.payload              = {{"kind", "publish"}};
    data.expires_at_unix_ms   = 5000;
    data.effect_mode          = program::EffectMode::Brokered;
    data.idempotency          = program::ProgramEffectIdempotency::NonIdempotent;
    data.core_node            = "main";
    data.core_interrupt_value = {{"value", "effect"}};
    return program::ProgramPendingEffect(std::move(data));
}

program::ProgramJavaScriptCommandJournalEntry v3_command(std::uint64_t sequence, std::uint64_t ordinal,
                                                         std::optional<json> result    = std::nullopt,
                                                         std::string         bundle_id = v3_digest('2')) {
    return program::ProgramJavaScriptCommandJournalEntry(program::ProgramJavaScriptCommandJournalEntryData{
        sequence, std::move(bundle_id), ordinal,
        program::JavaScriptCommand::call_core("journal:v3:" + std::to_string(ordinal), "main", json{{"input", 1}}),
        v3_digest('8'), std::move(result)});
}

program::ProgramContextPublication v3_make_context(const std::string& run_id, std::uint64_t seq,
                                                   std::optional<std::string> pred) {
    neograph::ContextEpochData epoch_data{
        run_id, seq, std::move(pred), {}, 0, 0, v3_digest('9'), {}, neograph::RuntimeGuaranteeProfile::Recorded};
    auto epoch = neograph::ContextEpoch::create(std::move(epoch_data));
    neograph::ContextAssemblyReceiptData receipt_data{
        epoch.id(), v3_digest('a'), v3_digest('b'), {}, {}, 0, 0, 1, 0};
    auto receipt = neograph::ContextAssemblyReceipt::create(std::move(receipt_data), epoch, {});
    return program::ProgramContextPublication{std::move(epoch), {}, std::move(receipt)};
}

neograph::HookOutboxEntry v3_make_hook(const std::string& run_id, char def, neograph::HookExecutionState state,
                                       std::uint32_t attempt, std::uint32_t max_attempts) {
    const auto runtime = neograph::RuntimeEvent::create(
        {{}, 1, neograph::HookPhase::BeforeTerminalPublication, "program_terminal", kV3Owner, run_id, json::object()});
    const auto invocation = neograph::HookInvocation::create(
        {{}, v3_digest(def), runtime.id(), "audit", neograph::HookPhase::BeforeTerminalPublication,
         neograph::HookDelivery::BlockingMandatory, neograph::HookFailureMode::FailClosed,
         neograph::HookIdempotency::NonIdempotent, neograph::ToolEffectClass::ExternalWrite, {}, {}, json::object()});
    std::optional<neograph::HookExecutionReceipt> receipt;
    if (state == neograph::HookExecutionState::Succeeded) {
        receipt = neograph::HookExecutionReceipt::create({invocation.id(), attempt, state, {"eff", true, true, {}}, {}});
    }
    return neograph::HookOutboxEntry::create(
        {invocation, runtime, state, attempt, max_attempts,
         std::chrono::system_clock::time_point(std::chrono::milliseconds(1000000)), 0, {}, std::move(receipt)});
}

void v3_attach_initial_lineage(program::ProgramTransitionPublication& pub) {
    const auto& run        = pub.run_record;
    const auto  lineage_id = program::program_run_lineage_id(run.owner_scope(), run.run_id());
    auto        gen        = program::ProgramRunGeneration::create(program::ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms()});
    auto lin = program::ProgramRunLineage::create(program::ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, gen.id(), run.id(), run.journal_head(),
        pub.journal_record.remaining_budget, pub.journal_record.inflight_reservation, std::nullopt, run.created_at_ms(),
        run.updated_at_ms()});
    pub.run_generation = std::move(gen);
    pub.run_lineage    = std::move(lin);
}

void v3_attach_same_generation_lineage(program::ProgramTransitionPublication& pub,
                                       const program::ProgramRunLineage&    prev) {
    const auto& run = pub.run_record;
    pub.run_generation.reset();
    pub.run_lineage = program::ProgramRunLineage::create(program::ProgramRunLineageData{
        prev.owner_scope(), prev.lineage_id(), prev.root_run_id(), prev.active_generation(), prev.active_generation_id(),
        run.id(), run.journal_head(), pub.journal_record.remaining_budget, pub.journal_record.inflight_reservation,
        prev.id(), prev.created_at_ms(), run.updated_at_ms()});
}

program::ProgramExecutionLease v3_lease_for(const program::ProgramTransitionPublication& pub, std::string holder_id) {
    const auto& run = pub.run_record;
    return program::ProgramExecutionLease(program::ProgramExecutionLeaseData{
        run.owner_scope(), run.run_id(), run.continuation().attempt, run.program_version_id(), run.bundle_id(), "main",
        v3_digest('4'), program::program_root_core_thread_id(run.run_id(), v3_digest('4')), std::move(holder_id),
        run.updated_at_ms(), run.updated_at_ms() + static_cast<std::int64_t>(run.remaining_budget().wall_time_ms)});
}

program::ProgramChildRecord v3_child_record(const std::string& id, const program::RunBudget& grant,
                                            const std::string& parent, std::uint32_t depth,
                                            program::ProgramChildState state) {
    return program::ProgramChildRecord{id, v3_digest('7'), "link-receipt",
                                       program::ProgramPersistedInvocation{{{"child", true}}, grant, "trace-" + id,
                                                                         parent, depth},
                                       state};
}

program::ProgramVersion v3_make_test_version() {
    const auto registry = Fixture::make_registry();
    const auto profile  = Fixture::make_profile(registry);
    const auto policy   = Fixture::make_policy(profile);
    const auto bundle   = Fixture::compile(registry);
    return program::ProgramVersion(program::ProgramVersionData(
        bundle.id(), profile, policy, {}, kV3Owner,
        program::CoreMaterializationReceipt{
            "store-checks/v1", registry.fingerprint(), {program::CorePlanIdentity{"main", v3_digest('4')}}}));
}

program::ProgramChildSynthesisRecord v3_make_synthesis(
    const program::ProgramVersion&               version,
    const program::ProgramTransitionPublication& prev_pub,
    const program::ProgramRunLineage&            next_lineage,
    const program::RunBudget&                    after_budget) {
    const auto& prev_run = prev_pub.run_record;
    const auto& prev_lin = *prev_pub.run_lineage;
    const auto& prev_gen = *prev_pub.run_generation;
    const program::ProgramSource js_source =
        program::ProgramSource::from_javascript("child.js", "export function* main() {}");
    const auto lin_id   = prev_lin.lineage_id();
    const auto proposal = program::ProgramSynthesisProposal::create(
        {kV3Owner, lin_id, prev_run.run_id(), std::nullopt, js_source, {}, {}, v3_child_grant(), 20});
    const auto grant = program::ProgramChildSynthesisGrant::create(
        {kV3Owner, prev_run.run_id(), version.id(), version.policy_snapshot().fingerprint(), lin_id, prev_lin.id(),
         v3_digest('a'), program::program_synthesis_source_identity(js_source), v3_digest('b'), v3_digest('c'), {},
         {}, v3_child_grant(), program::ExecutionGuarantee::Strict});
    const auto reservation = program::ProgramSynthesisReservation::create(
        {proposal.id(), lin_id, prev_lin.id(), next_lineage.id(), prev_run.remaining_budget(), after_budget});
    return program::ProgramChildSynthesisRecord::create(
        {proposal, grant, {version, prev_run, prev_lin, prev_gen, prev_lin.committed_descendant_budget()},
         reservation, "child_0", 1, "", program::ProgramChildSynthesisState::Reserved, json::object(), ""});
}

class CapsuleOneNode final : public graph::GraphNode {
public:
    explicit CapsuleOneNode(std::string name) : name_(std::move(name)) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput) override {
        graph::NodeOutput out;
        out.writes.push_back(graph::ChannelWrite{"value", json("captured")});
        co_return out;
    }

private:
    std::string name_;
};

program::GraphMigrationCapsule v3_make_capsule(const program::ProgramRunGeneration& gen,
                                               const program::ProgramRunLineage&    lin,
                                               const program::ProgramVersion&       ver) {
    static const bool registered = [] {
        graph::NodeFactory::instance().register_type(
            "store-checks-capsule-node",
            [](const std::string& name, const json&, const graph::NodeContext&) {
                return std::make_unique<CapsuleOneNode>(name);
            });
        return true;
    }();
    (void)registered;
    auto cp_store = std::make_shared<graph::InMemoryCheckpointStore>();
    const json graph_def = {
        {"name", "main"},
        {"channels", {{"value", {{"reducer", "overwrite"}}}}},
        {"nodes", {{"work", {{"type", "store-checks-capsule-node"}}}}},
        {"edges", json::array({{{"from", "__start__"}, {"to", "work"}}, {{"from", "work"}, {"to", "__end__"}}})}};
    auto compiled = graph::GraphCompiler::compile(graph_def, graph::NodeContext{});
    graph::EngineConfig engine_cfg;
    engine_cfg.checkpoint_store = cp_store;
    const graph::GraphGenerationIdentity identity{"main", v3_digest('4')};
    auto engine  = graph::GraphEngine::link(std::move(compiled), std::move(engine_cfg), {}, identity);
    auto request = std::make_shared<graph::GraphSafePointRequest>(identity);
    if (!request->request()) throw std::runtime_error("failed to arm capsule safe point");
    graph::RunConfig rc;
    rc.thread_id = program::program_root_core_thread_id(gen.run_id(), identity.core_generation_id);
    graph::RunResources res;
    res.checkpoint_store = cp_store;
    asio::io_context io;
    std::optional<graph::RunResult> run_res;
    std::exception_ptr              run_err;
    asio::co_spawn(io, engine->run_until_safe_point_async(rc, request, {}, {}, res),
                   [&](std::exception_ptr err, graph::RunResult out) {
                       if (err) run_err = err;
                       else run_res = std::move(out);
                   });
    io.run();
    if (run_err) std::rethrow_exception(run_err);
    if (!run_res || run_res->status() != graph::RunStatus::SafePoint || !request->safe_point()) {
        throw std::runtime_error("failed to capture capsule safe point");
    }
    return program::GraphMigrationCapsule::seal(gen, lin, ver, *request->safe_point());
}

void v3_write_storage_pub(memory_v3::MemoryV3Storage& storage, const std::string& expected_head,
                          const program::ProgramTransitionPublication& pub, bool seed_from_v2,
                          const program::GraphMigrationCapsule* capsule = nullptr,
                          const program::ProgramExecutionLease* expected_lease = nullptr,
                          const program::ProgramExecutionLease* next_lease = nullptr) {
    const std::string bytes = pub.serialize_canonical();
    transition::TransitionRequest req{kV3Owner,
                                      expected_head,
                                      pub.run_record.continuation().fence,
                                      pub,
                                      bytes,
                                      nullptr,
                                      capsule,
                                      expected_lease,
                                      next_lease,
                                      true};
    transition::TransitionPlan plan;
    memory_v3::PublicationWrite pw{req, plan, std::nullopt, std::nullopt};
    pw.seed_run_from_v2 = seed_from_v2;
    auto stage          = storage.codec().write_publication(storage.layout(), pw);
    const auto verdict  = stage.check();
    if (!verdict.ok()) throw std::runtime_error("v3 fixture write_publication check failed: " + verdict.detail);
    if (!stage.commit()) throw std::runtime_error("v3 fixture write_publication commit failed");
}

void v3_write_storage_rel(memory_v3::MemoryV3Storage& storage, const program::ProgramChildRelation& row,
                          const program::ProgramChildRelationHead& head,
                          const std::optional<program::ProgramChildRelationHead>& head_before,
                          bool seed_relation_from_v2) {
    memory_v3::RelationWrite rw{kV3Owner, row, head, head_before, std::nullopt, seed_relation_from_v2, false};
    auto stage         = storage.codec().write_relation(storage.layout(), rw);
    const auto verdict = stage.check();
    if (!verdict.ok()) throw std::runtime_error("v3 fixture write_relation check failed: " + verdict.detail);
    if (!stage.commit()) throw std::runtime_error("v3 fixture write_relation commit failed");
}

struct V3CheckFixture {
    int mode = 0;
    int v2_set_id = 0;
    int truth_set_id = 0;
    std::shared_ptr<program::InMemoryProgramTransitionStore> truth_owned;
    std::shared_ptr<program::InMemoryProgramTransitionStore> v2_owned;
    std::unique_ptr<memory_v3::MemoryV3Storage>              custom_storage;
    std::map<std::uint64_t, std::string>                     lineage_ids;

    // Mode 0 extra fields
    std::string                    m0_lineage_id;
    std::string                    m0_head1_id;
    std::string                    m0_head2_id;
    std::string                    m0_cap_head_id;
    std::optional<program::GraphMigrationCapsule> m0_expected_capsule;
    std::optional<program::ProgramTransitionPublication> m0_cap_pub;

    // Mode 2 error-injection knobs
    int  error_mode = 0;
    int  header_calls = 0;
    record_v3::SegmentKey err_seg_key{record_v3::StreamKind::Run, 1, 1};

    ~V3CheckFixture() {
        if (v2_set_id) wasm::release_memory_stores(v2_set_id);
        if (truth_set_id) wasm::release_memory_stores(truth_set_id);
    }

    const memory_v3::MemoryV3Storage& storage() const {
        if (custom_storage) return *custom_storage;
        return program::detail::InMemoryStoreShadowAccess::storage(*truth_owned);
    }

    void record_lineage(const std::string& lineage_id) {
        if (const auto owner_ord = storage().layout().find_owner(kV3Owner)) {
            if (const auto lin_ord = storage().layout().find_lineage(*owner_ord, lineage_id)) {
                lineage_ids[*lin_ord] = lineage_id;
            }
        }
    }

    std::vector<std::uint8_t> answer_header() {
        ++header_calls;
        wasm::v3_wire::WireHeaderAndProfiles msg;
        msg.data_version = 1;
        const auto base_profiles = storage().codec().profiles().profiles();
        for (std::size_t i = 0; i < base_profiles.size(); ++i) {
            msg.profiles.push_back(wasm::v3_wire::WireProfileRow{i, base_profiles[i]});
        }
        if (mode == 2) {
            switch (error_mode) {
            case 1: msg.format_version = 2; break;
            case 2: msg.metadata_version = 9; break;
            case 3:
                if (!msg.profiles.empty()) msg.profiles[0].profile_id = 2;
                break;
            case 4: {
                record_v3::CodecProfile zstd_p = base_profiles[0];
                zstd_p.codec_id                = 1;
                zstd_p.dictionary_id           = 1;
                zstd_p.window_log              = 19;
                zstd_p.level                   = 3;
                zstd_p.restart_frame_k         = 4;
                msg.profiles.push_back(wasm::v3_wire::WireProfileRow{msg.profiles.size(), zstd_p});
                break;
            }
            case 5: {
                // First call omits profile 1; refresh call returns both profile 0 and profile 1 (k=4).
                if (header_calls >= 2) {
                    record_v3::CodecProfile p1 = base_profiles[0];
                    p1.restart_frame_k         = 4;
                    msg.profiles.push_back(wasm::v3_wire::WireProfileRow{msg.profiles.size(), p1});
                }
                break;
            }
            case 6:
                // Always omits profile 1 even after refresh.
                break;
            default: break;
            }
        }
        return wasm::v3_wire::encode_header_and_profiles(msg);
    }

    std::vector<std::uint8_t> answer_layout(std::span<const std::uint8_t> req_bytes) {
        const auto& layout  = storage().layout();
        const auto  queries = wasm::v3_wire::decode_layout_request(req_bytes);
        std::vector<wasm::v3_wire::WireLayoutAnswer> answers;
        answers.reserve(queries.size());
        for (const auto& q : queries) {
            wasm::v3_wire::WireLayoutAnswer ans;
            ans.op = q.op;
            switch (q.op) {
            case wasm::v3_wire::LayoutOp::FindOwner: ans.opt_u64 = layout.find_owner(q.s1); break;
            case wasm::v3_wire::LayoutOp::HasOwner: ans.flag = layout.has_owner(q.a); break;
            case wasm::v3_wire::LayoutOp::FindRun: ans.opt_u64 = layout.find_run(q.a, q.s1); break;
            case wasm::v3_wire::LayoutOp::RunMeta:
                ans.run_meta.owner_ordinal   = layout.run_owner(q.a);
                ans.run_meta.lineage_ordinal = layout.run_lineage(q.a);
                ans.run_meta.ref             = layout.run_ref(q.a);
                ans.run_meta.first_sequence  = layout.first_sequence(record_v3::StreamKind::Run, q.a);
                break;
            case wasm::v3_wire::LayoutOp::FindLineage: ans.opt_u64 = layout.find_lineage(q.a, q.s1); break;
            case wasm::v3_wire::LayoutOp::LineageMeta:
                ans.lineage_meta.owner_ordinal  = layout.lineage_owner(q.a);
                ans.lineage_meta.ref            = layout.lineage_ref(q.a);
                ans.lineage_meta.first_sequence = layout.first_sequence(record_v3::StreamKind::Lineage, q.a);
                break;
            case wasm::v3_wire::LayoutOp::RelationMeta:
                ans.relation_meta.ref            = layout.relation_ref(memory_v3::RelationSubject{q.a});
                ans.relation_meta.first_sequence = layout.first_sequence(record_v3::StreamKind::Relation, q.a);
                break;
            case wasm::v3_wire::LayoutOp::EffectIdSegment:
                ans.opt_u64 = layout.effect_id_segment(q.a, q.b, q.s1);
                break;
            case wasm::v3_wire::LayoutOp::CapsuleSegment:
                ans.opt_u64 = layout.capsule_segment(q.a, q.b, q.s1);
                break;
            case wasm::v3_wire::LayoutOp::SynthesisHeadSegment:
                ans.opt_u64 = layout.synthesis_head_segment(q.a, q.b, q.s1);
                break;
            case wasm::v3_wire::LayoutOp::Generation:
                ans.generation = layout.generation(q.a, q.b, q.c);
                break;
            case wasm::v3_wire::LayoutOp::ChildSegment:
                ans.opt_u64 = layout.child_segment(q.a, memory_v3::RelationSubject{q.b}, q.c);
                break;
            case wasm::v3_wire::LayoutOp::HasChildRow:
                ans.flag = layout.has_child_row(q.a, memory_v3::RelationSubject{q.b}, q.c, q.d);
                break;
            case wasm::v3_wire::LayoutOp::ChildrenOf:
                ans.children = layout.children_of(q.a, memory_v3::RelationSubject{q.b});
                break;
            case wasm::v3_wire::LayoutOp::SegmentColumns:
                if (const auto rec = layout.stream(q.kind, q.a).at(q.b)) {
                    ans.segment_columns = memory_v3::StoredSegmentColumns{rec->child_run_ordinal, rec->generation_ordinal};
                }
                break;
            case wasm::v3_wire::LayoutOp::HasV2Run:
                ans.flag = v2_owned && v2_owned->load_sync(q.s1, q.s2).has_value();
                break;
            case wasm::v3_wire::LayoutOp::HasV2Lineage:
                ans.flag = v2_owned && v2_owned->load_lineage_sync(q.s1, q.s2).has_value();
                break;
            case wasm::v3_wire::LayoutOp::HasV2Relation:
                ans.flag = v2_owned && (v2_owned->load_child_relation_head_sync(q.s1, q.s2).has_value() ||
                                        !v2_owned->load_child_relations_sync(q.s1, q.s2, false).empty());
                break;
            case wasm::v3_wire::LayoutOp::LineageIdByOrdinal:
                if (const auto it = lineage_ids.find(q.a); it != lineage_ids.end()) ans.opt_str = it->second;
                break;
            case wasm::v3_wire::LayoutOp::FindSharedBlob:
                ans.shared_blob = layout.find_shared_blob(q.a, q.s1);
                break;
            case wasm::v3_wire::LayoutOp::HasSegmentBlobEdge:
                ans.flag = layout.has_segment_blob_edge(q.a, q.kind, q.b, q.c, q.s1);
                break;
            }
            answers.push_back(std::move(ans));
        }
        return wasm::v3_wire::encode_layout_response(answers);
    }

    std::vector<std::uint8_t> answer_segments(std::span<const std::uint8_t> req_bytes) {
        const auto& layout = storage().layout();
        const auto  keys   = wasm::v3_wire::decode_segments_request(req_bytes);
        std::vector<wasm::v3_wire::WireFetchedSegment> items;
        items.reserve(keys.size());
        for (const auto& k : keys) {
            wasm::v3_wire::WireFetchedSegment item;
            if (mode == 2 && error_mode == 8 && k == err_seg_key) {
                items.push_back(std::move(item));
                continue;
            }
            if (const auto rec = layout.stream(k.kind, k.subject).at(k.sequence)) {
                item.present            = true;
                item.stored.key         = k;
                item.stored.segment     = rec->segment;
                item.stored.peers       = rec->peers_column;
                item.child_run_ordinal  = rec->child_run_ordinal;
                item.generation_ordinal = rec->generation_ordinal;
                if (mode == 2 && (error_mode == 5 || error_mode == 6) && k == err_seg_key) {
                    auto hdr = record_v3::decode_segment_header(item.stored.segment.header);
                    hdr.profile_id = 1;
                    item.stored.segment.header = record_v3::encode_segment_header(hdr);
                } else if (mode == 2 && error_mode == 7 && k == err_seg_key) {
                    item.stored.segment.body = "\xff\xff\xff";
                }
            }
            items.push_back(std::move(item));
        }
        return wasm::v3_wire::encode_segments_response(items);
    }
};

std::map<int, std::unique_ptr<V3CheckFixture>> g_v3_fixtures;
std::vector<std::uint8_t>                      g_v3_reply;
std::string                                    g_v3_err;
int                                            g_v3_subcase = 0;

void v3_must_pub(program::InMemoryProgramTransitionStore& store, std::string_view expected_head,
                 std::uint64_t expected_fence, const program::ProgramTransitionPublication& pub,
                 const char* step, const std::optional<program::ProgramExecutionLease>& expected_lease = std::nullopt,
                 const std::optional<program::ProgramExecutionLease>& next_lease = std::nullopt) {
    const auto res = (expected_lease || next_lease)
                         ? store.compare_publish_execution_sync(kV3Owner, expected_head, expected_fence, pub,
                                                                expected_lease, next_lease)
                         : store.compare_publish_sync(kV3Owner, expected_head, expected_fence, pub);
    if (res != program::ProgramTransitionPublishResult::Published) {
        throw std::runtime_error(std::string("fixture publish failed at: ") + step);
    }
}

void v3_must_rel(program::InMemoryProgramTransitionStore& store, bool insert, std::string_view parent,
                 std::uint64_t fence, std::optional<std::uint64_t> row_version,
                 const program::ProgramChildRecord& child, const char* step) {
    const auto out = insert ? store.insert_child_relation_sync(kV3Owner, parent, fence, child)
                            : store.update_child_relation_sync(kV3Owner, parent, fence, row_version, child);
    if (out.status != program::ProgramChildRelationStatus::Applied) {
        throw std::runtime_error(std::string("fixture relation write failed at: ") + step);
    }
}

std::unique_ptr<V3CheckFixture> build_v3_fixture_mode0() {
    auto fix         = std::make_unique<V3CheckFixture>();
    fix->mode        = 0;
    fix->truth_owned = program::detail::InMemoryStoreShadowAccess::make_shared_store(
        program::detail::InMemoryStoreShadowAccess::InternalOptions{true});
    auto& s = *fix->truth_owned;

    // 1. Primary multi-step run with lineage, generation, commands, contexts, hooks, syntheses, effects, lease, and children.
    const auto v3_ver = v3_make_test_version();
    auto p1 = v3_first_pub("v3-run-1", v3_parent_budget(), 10, {}, 0, v3_ver.id(), v3_ver.bundle_id());
    v3_attach_initial_lineage(p1);
    const auto c1 = v3_make_context("v3-run-1", 1, std::nullopt);
    const auto hook_a_pending = v3_make_hook("v3-run-1", 'a', neograph::HookExecutionState::Pending, 0, 2);
    p1.context_publication = c1;
    p1.hook_outbox_entries = {hook_a_pending};
    p1.commands            = {v3_command(1, 1, std::nullopt, v3_ver.bundle_id())};
    const auto lease1      = v3_lease_for(p1, v3_digest('6'));
    v3_must_pub(s, "", 1, p1, "m0.p1", std::nullopt, lease1);

    const std::string lin_id = p1.run_lineage->lineage_id();
    fix->m0_lineage_id = lin_id;
    fix->m0_head1_id   = p1.run_lineage->id();

    auto hook_a_disp_d              = hook_a_pending.data();
    hook_a_disp_d.state             = neograph::HookExecutionState::Dispatched;
    hook_a_disp_d.attempt_count     = 1;
    hook_a_disp_d.fencing_token     = 1;
    hook_a_disp_d.lease_expires_at  = hook_a_disp_d.deadline;
    const auto hook_a_disp          = neograph::HookOutboxEntry::create(std::move(hook_a_disp_d));
    const json cmd_done_result{
        {"status", "completed"},
        {"output", json{{"ok", true}}},
        {"failure", nullptr},
        {"execution_trace", json::array()},
        {"usage",
         json{{"wall_time_ms", 0}, {"model_tokens", 0}, {"monetary_microunits", 0},
              {"program_operations", 0}, {"core_steps", 0}, {"peak_concurrency", 0}}}};

    program::RunBudget after_budget = v3_parent_budget();
    after_budget.max_dynamic_compiles -= 1;
    auto p2_journal = program::ProgramJournalRecord::create(
        {p1.journal_record.id, "v3-run-1", v3_ver.id(), v3_ver.bundle_id(),
         p1.journal_record.sequence + 1, p1.run_record.continuation(), after_budget,
         p1.journal_record.inflight_reservation, p1.journal_record.core_checkpoint, 20});
    auto p2_data             = v3_copy_run(p1.run_record);
    p2_data.journal_head     = p2_journal.id;
    p2_data.remaining_budget = after_budget;
    p2_data.event_sequence   = 3;
    p2_data.updated_at_ms    = 20;
    program::ProgramTransitionPublication p2{
        program::ProgramRunRecord::create(std::move(p2_data)), std::move(p2_journal), {}, {}};
    p2.events = {
        v3_make_event("v3-run-1", 2, program::ProgramEventKind::Started,
                      program::ProgramStartedEvent{v3_parent_budget()}, 20, v3_ver.id(), v3_ver.bundle_id()),
        v3_make_event("v3-run-1", 3, program::ProgramEventKind::Started,
                      program::ProgramStartedEvent{v3_parent_budget()}, 21, v3_ver.id(), v3_ver.bundle_id()),
    };
    p2.commands            = {v3_command(2, 1, cmd_done_result, v3_ver.bundle_id())};
    p2.context_publication = v3_make_context("v3-run-1", 2, c1.epoch.id());
    p2.hook_outbox_entries = {hook_a_disp};
    v3_attach_same_generation_lineage(p2, *p1.run_lineage);
    p2.child_synthesis_records = {v3_make_synthesis(v3_ver, p1, *p2.run_lineage, after_budget)};
    const auto lease2          = v3_lease_for(p2, v3_digest('7'));
    v3_must_pub(s, p1.journal_record.id, 1, p2, "m0.p2", lease1, lease2);

    // Dedicated pure-v3 multi-effect run using valid Interrupted -> Running -> Interrupted transitions.
    auto ep1 = v3_first_pub("v3-eff-run", v3_parent_budget(), 10);
    v3_must_pub(s, "", 1, ep1, "m0.ep1");
    auto ep2 = v3_interrupt_effect_pub(ep1, v3_pending_effect("eff-v3-1"), "checkpoint-1", 20);
    v3_must_pub(s, ep1.journal_record.id, 1, ep2, "m0.ep2");
    auto ep3 = v3_resume_effect_pub(ep2, 25);
    v3_must_pub(s, ep2.journal_record.id, 1, ep3, "m0.ep3");
    auto ep4 = v3_interrupt_effect_pub(ep3, v3_pending_effect("eff-v3-2"), "checkpoint-2", 30);
    v3_must_pub(s, ep3.journal_record.id, 1, ep4, "m0.ep4");

    // Child relations on v3-run-1 (one open Dispatched, one terminal Completed) BEFORE releasing lease/replacing.
    const auto open_kid = v3_child_record("v3-child-open", v3_leaf_grant(), "v3-run-1", 1,
                                          program::ProgramChildState::Publishing);
    v3_must_rel(s, true, "v3-run-1", 1, std::nullopt, open_kid, "m0.open_kid.ins");
    auto open_kid_disp  = open_kid;
    open_kid_disp.state = program::ProgramChildState::Dispatched;
    v3_must_rel(s, false, "v3-run-1", 1, 1, open_kid_disp, "m0.open_kid.upd");

    auto c_first = v3_first_pub("v3-child-closed", v3_leaf_grant(), 25, "v3-run-1", 1);
    const auto c_row = v3_child_record("v3-child-closed", v3_leaf_grant(), "v3-run-1", 1,
                                       program::ProgramChildState::Dispatched);
    c_first.child_relations        = program::ProgramChildRelationPart{};
    c_first.child_relations->spawn = program::ProgramChildRelationSpawn{"v3-run-1", 1, c_row};
    v3_must_pub(s, "", 1, c_first, "m0.c_first");

    const auto cp = program::CoreCheckpointIdentity{
        "main", v3_digest('4'), program::program_root_core_thread_id("v3-child-closed", v3_digest('4')),
        "checkpoint-1", 1};
    program::ProgramResultData c_res_data;
    c_res_data.status             = program::ProgramTerminalStatus::Completed;
    c_res_data.run_id             = "v3-child-closed";
    c_res_data.program_version_id = v3_digest('1');
    c_res_data.bundle_id          = v3_digest('2');
    c_res_data.attempt            = 1;
    c_res_data.output             = {{"ok", true}};
    c_res_data.remaining_budget   = v3_leaf_grant();
    c_res_data.checkpoint         = cp;
    auto c_res                    = program::ProgramResult::create(std::move(c_res_data));
    auto c_done_j = program::ProgramJournalRecord::create(
        {c_first.journal_record.id, "v3-child-closed", v3_digest('1'), v3_digest('2'), 2,
         {"root", program::ContinuationState::Completed, 1}, v3_leaf_grant(), {}, cp, 26});
    auto c_done_d             = v3_copy_run(c_first.run_record);
    c_done_d.continuation     = c_done_j.continuation;
    c_done_d.exact_checkpoint = cp;
    c_done_d.terminal_result  = c_res;
    c_done_d.journal_head     = c_done_j.id;
    c_done_d.event_sequence   = 2;
    c_done_d.updated_at_ms    = 26;
    auto c_done_ev = v3_make_event("v3-child-closed", 2, program::ProgramEventKind::Terminal,
                                   program::ProgramTerminalEvent{program::ProgramTerminalStatus::Completed}, 26);
    program::ProgramTransitionPublication c_done{program::ProgramRunRecord::create(std::move(c_done_d)),
                                                 std::move(c_done_j), {std::move(c_done_ev)}, {}};
    auto c_completed            = c_row;
    c_completed.state           = program::ProgramChildState::Completed;
    c_completed.terminal_result = c_res;
    c_done.child_relations             = program::ProgramChildRelationPart{};
    c_done.child_relations->completion = program::ProgramChildRelationCompletion{"v3-run-1", 1, std::nullopt,
                                                                               c_completed};
    v3_must_pub(s, c_first.journal_record.id, 1, c_done, "m0.c_done");

    // Checkpoint command + successor generation v3-repl-2 on dedicated clean replacement lineage.
    auto r1 = v3_first_pub("v3-repl-1", v3_parent_budget(), 10);
    v3_attach_initial_lineage(r1);
    v3_must_pub(s, "", 1, r1, "m0.r1");
    const std::string repl_lin_id = r1.run_lineage->lineage_id();
    fix->m0_lineage_id = repl_lin_id;
    fix->m0_head1_id   = r1.run_lineage->id();

    const json handoff{{"cursor", "checkpoint-1"}, {"from_run", "v3-repl-1"}};
    const auto cp_cmd = program::JavaScriptCommand::checkpoint("replacement:cp", handoff);
    auto r2           = v3_next_pub(r1, 27);
    r2.commands       = {program::ProgramJavaScriptCommandJournalEntry(program::ProgramJavaScriptCommandJournalEntryData{
        1, v3_digest('2'), 1, cp_cmd, v3_digest('8'), std::nullopt})};
    v3_attach_same_generation_lineage(r2, *r1.run_lineage);
    v3_must_pub(s, r1.journal_record.id, 1, r2, "m0.r2");
    fix->m0_head2_id = r2.run_lineage->id();

    json cp_done_result      = cmd_done_result;
    cp_done_result["output"] = handoff;
    const auto cp_cmd_done   = program::ProgramJavaScriptCommandJournalEntry(
        program::ProgramJavaScriptCommandJournalEntryData{2, v3_digest('2'), 1, cp_cmd, v3_digest('8'),
                                                          cp_done_result});
    auto r3     = v3_next_pub(r2, 28);
    r3.commands = {cp_cmd_done};
    v3_attach_same_generation_lineage(r3, *r2.run_lineage);
    v3_must_pub(s, r2.journal_record.id, 1, r3, "m0.r3");

    const auto cur_lin = *s.load_lineage_sync(kV3Owner, repl_lin_id);
    const auto gen1    = *s.load_generation_sync(kV3Owner, repl_lin_id, 1);
    const auto rem     = program::program_replacement_remaining_budget(r3.run_record, cur_lin, 30);
    auto succ = v3_with_run_data(v3_first_pub("v3-repl-2", rem, 30), [&](program::ProgramRunRecordData& d) {
        d.invocation.input = json{{"handoff", handoff}, {"previous_run_id", "v3-repl-1"}};
    });
    const program::ProgramReplacementReceipt repl_receipt(program::ProgramReplacementReceiptData{
        kV3Owner, repl_lin_id, gen1.generation(), gen1.id(), cur_lin.id(), "v3-repl-1", r3.run_record.id(),
        r3.journal_record.id, v3_digest('1'), v3_digest('2'), cp_cmd_done.coordinate_id(), cp_cmd_done.id(),
        program::program_replacement_handoff_identity(handoff), 2, "v3-repl-2", v3_digest('1'), v3_digest('2'),
        program::program_replacement_input_identity(succ.run_record.invocation().input),
        succ.run_record.invocation().canonical_identity(), succ.run_record.binding_fingerprint(), succ.run_record.id(),
        succ.run_record.journal_head()});
    auto gen2 = program::ProgramRunGeneration::create(program::ProgramRunGenerationData{
        kV3Owner, repl_lin_id, 2, "v3-repl-2", v3_digest('1'), v3_digest('2'), succ.run_record.id(),
        succ.journal_record.id, gen1.id(), 30, 0, repl_receipt});
    succ.run_lineage = program::ProgramRunLineage::create(program::ProgramRunLineageData{
        kV3Owner, repl_lin_id, cur_lin.root_run_id(), 2, gen2.id(), succ.run_record.id(), succ.journal_record.id, rem,
        program::RunBudget{}, cur_lin.id(), cur_lin.created_at_ms(), 30, cur_lin.committed_descendant_budget()});
    succ.run_generation = std::move(gen2);
    v3_must_pub(s, "", 1, succ, "m0.succ");

    // Active execution lease run (lease-run).
    auto lease_pub = v3_first_pub("v3-lease-run", v3_leaf_grant(), 40);
    const auto active_lease = v3_lease_for(lease_pub, v3_digest('5'));
    v3_must_pub(s, "", 1, lease_pub, "m0.lease", std::nullopt, active_lease);

    // Fork source + Fork target with MigrationPlan.
    auto fork_src = v3_first_pub("v3-fork-src", v3_parent_budget(), 50);
    v3_attach_initial_lineage(fork_src);
    v3_must_pub(s, "", 1, fork_src, "m0.fork_src");

    const json fork_resume{{"result", "recorded"}};
    const auto fork_cp = program::CoreCheckpointIdentity{
        "main", v3_digest('4'), program::program_root_core_thread_id("v3-fork-src", v3_digest('4')),
        "checkpoint-1", 1};
    const auto fork_eff = v3_pending_effect("fork-eff");
    auto fork_src_j2 = program::ProgramJournalRecord::create(
        {fork_src.journal_record.id, "v3-fork-src", v3_digest('1'), v3_digest('2'), 2,
         {"root", program::ContinuationState::Interrupted, 1}, v3_parent_budget(), {}, fork_cp, 51});
    program::ProgramResultData fs_res_d;
    fs_res_d.status             = program::ProgramTerminalStatus::Interrupted;
    fs_res_d.run_id             = "v3-fork-src";
    fs_res_d.program_version_id = v3_digest('1');
    fs_res_d.bundle_id          = v3_digest('2');
    fs_res_d.attempt            = 1;
    fs_res_d.output             = json::object();
    fs_res_d.remaining_budget   = v3_parent_budget();
    fs_res_d.checkpoint         = fork_cp;
    fs_res_d.interrupt          = program::ProgramInterrupt{"main", {{"value", "effect"}}, std::nullopt, fork_eff};
    auto fs_d                   = v3_copy_run(fork_src.run_record);
    fs_d.continuation           = fork_src_j2.continuation;
    fs_d.exact_checkpoint       = fork_cp;
    fs_d.pending_effect         = fork_eff;
    fs_d.terminal_result        = program::ProgramResult::create(std::move(fs_res_d));
    fs_d.journal_head           = fork_src_j2.id;
    fs_d.event_sequence         = 2;
    fs_d.effect_sequence        = 1;
    fs_d.updated_at_ms          = 51;
    auto fs_p2 = program::ProgramTransitionPublication{
        program::ProgramRunRecord::create(std::move(fs_d)), std::move(fork_src_j2),
        {v3_make_event("v3-fork-src", 2, program::ProgramEventKind::Terminal,
                       program::ProgramTerminalEvent{program::ProgramTerminalStatus::Interrupted}, 51)},
        {{1, fork_eff}}};
    v3_attach_same_generation_lineage(fs_p2, *fork_src.run_lineage);
    v3_must_pub(s, fork_src.journal_record.id, 1, fs_p2, "m0.fork_src_int");

    const auto fork_receipt = program::ForkCompatibilityReceipt(program::ForkCompatibilityReceiptData{
                                    kV3Owner, "v3-fork-src", v3_digest('1'), "checkpoint-1", v3_digest('1'),
                                    program::ForkCompatibilityStatus::Compatible, {}})
                                    .with_initial_resume_binding(std::string("effect-call"), fork_resume);
    auto fork_pub = v3_with_run_data(v3_first_pub("v3-fork-1", v3_leaf_grant(), 55), [&](program::ProgramRunRecordData& d) {
        d.fork_receipt                   = fork_receipt;
        d.fork_source_run_id             = "v3-fork-src";
        d.fork_source_program_version_id = v3_digest('1');
        d.fork_source_checkpoint_id      = "checkpoint-1";
        d.pending_effect                 = fork_eff.submit("effect-call", "fork-eff", fork_resume, 55).value;
    });
    fork_pub.migration_plan = program::MigrationPlan::create(program::MigrationPlanData{
        v3_digest('1'), v3_digest('1'), kV3Owner, program::MigrationCompatibility::ForkCompatible, {}, {}, {}});
    v3_attach_initial_lineage(fork_pub);
    program::RunBudget src_rem = fs_p2.run_lineage->remaining_budget();
    src_rem.wall_time_ms -= 100;
    src_rem.model_tokens -= 10;
    src_rem.monetary_microunits -= 10;
    src_rem.max_program_operations -= 5;
    src_rem.max_core_steps -= 5;
    fork_pub.fork_source_lineage = program::ProgramRunLineage::create(program::ProgramRunLineageData{
        kV3Owner, fs_p2.run_lineage->lineage_id(), fs_p2.run_lineage->root_run_id(), fs_p2.run_lineage->active_generation(),
        fs_p2.run_lineage->active_generation_id(), fs_p2.run_lineage->active_run_record_id(),
        fs_p2.run_lineage->active_journal_head(), src_rem, fs_p2.run_lineage->inflight_reservation(),
        fs_p2.run_lineage->id(), fs_p2.run_lineage->created_at_ms(), 55, fs_p2.run_lineage->committed_descendant_budget()});
    v3_must_pub(s, "", 1, fork_pub, "m0.fork_pub");

    // GraphMigrationCapsule run written directly into mutable_storage(*truth_owned) after all store writes.
    const auto registry = Fixture::make_registry();
    const auto profile  = Fixture::make_profile(registry);
    const auto policy   = Fixture::make_policy(profile);
    const auto bundle   = Fixture::compile(registry);
    const program::ProgramVersion cap_ver(program::ProgramVersionData(
        bundle.id(), profile, policy, {}, kV3Owner,
        program::CoreMaterializationReceipt{
            "store-checks/v1", registry.fingerprint(), {program::CorePlanIdentity{"main", v3_digest('4')}}}));
    auto cap_start = v3_first_pub("v3-cap-run", v3_leaf_grant(), 60, {}, 0, cap_ver.id(), cap_ver.bundle_id());
    v3_attach_initial_lineage(cap_start);
    const auto capsule = v3_make_capsule(*cap_start.run_generation, *cap_start.run_lineage, cap_ver);
    auto& mutable_v3   = program::detail::InMemoryStoreShadowAccess::mutable_storage(s);
    v3_write_storage_pub(mutable_v3, "", cap_start, false, &capsule);
    fix->m0_cap_head_id      = cap_start.run_lineage->id();
    fix->m0_expected_capsule = capsule;
    fix->m0_cap_pub          = cap_start;

    fix->record_lineage(lin_id);
    fix->record_lineage(repl_lin_id);
    fix->record_lineage(fork_src.run_lineage->lineage_id());
    fix->record_lineage(fork_pub.run_lineage->lineage_id());
    fix->record_lineage(cap_start.run_lineage->lineage_id());
    return fix;
}

std::unique_ptr<V3CheckFixture> build_v3_fixture_mode1() {
    auto fix          = std::make_unique<V3CheckFixture>();
    fix->mode         = 1;
    fix->v2_set_id    = wasm::create_memory_stores();
    fix->truth_set_id = wasm::create_memory_stores();
    auto* v2_mem      = wasm::find_memory_stores(fix->v2_set_id);
    auto* tr_mem      = wasm::find_memory_stores(fix->truth_set_id);
    v2_mem->transitions = program::detail::InMemoryStoreShadowAccess::make_shared_store(
        program::detail::InMemoryStoreShadowAccess::InternalOptions{false});
    tr_mem->transitions = program::detail::InMemoryStoreShadowAccess::make_shared_store(
        program::detail::InMemoryStoreShadowAccess::InternalOptions{false});
    fix->v2_owned       = v2_mem->transitions;
    fix->truth_owned    = tr_mem->transitions;
    fix->custom_storage = std::make_unique<memory_v3::MemoryV3Storage>(
        record_v3::schema_data().configuration, memory_v3::LayoutOptions{8});

    auto& v2 = *fix->v2_owned;
    auto& tr = *fix->truth_owned;
    auto& v3 = *fix->custom_storage;

    // 1. Pure v2 run + lineage + child relations.
    auto v2_p1 = v3_first_pub("mix-v2-only", v3_parent_budget(), 10);
    v3_attach_initial_lineage(v2_p1);
    const auto v2_c1   = v3_make_context("mix-v2-only", 1, std::nullopt);
    v2_p1.context_publication = v2_c1;
    v2_p1.hook_outbox_entries = {v3_make_hook("mix-v2-only", 'b', neograph::HookExecutionState::Pending, 0, 2)};
    v2_p1.commands            = {v3_command(1, 1)};
    for (auto* st : {&v2, &tr}) v3_must_pub(*st, "", 1, v2_p1, "m1.v2only");
    const auto v2_kid = v3_child_record("mix-v2-kid", v3_leaf_grant(), "mix-v2-only", 1,
                                        program::ProgramChildState::Dispatched);
    for (auto* st : {&v2, &tr}) v3_must_rel(*st, true, "mix-v2-only", 1, std::nullopt, v2_kid, "m1.v2kid");

    // 2. Pure v3 run + lineage + child relations.
    auto v3_p1 = v3_first_pub("mix-v3-only", v3_parent_budget(), 20);
    v3_attach_initial_lineage(v3_p1);
    v3_p1.context_publication = v3_make_context("mix-v3-only", 1, std::nullopt);
    v3_p1.hook_outbox_entries = {v3_make_hook("mix-v3-only", 'c', neograph::HookExecutionState::Pending, 0, 2)};
    v3_p1.commands            = {v3_command(1, 1)};
    v3_must_pub(tr, "", 1, v3_p1, "m1.v3only.tr");
    v3_write_storage_pub(v3, "", v3_p1, false);
    const auto v3_kid_rec = v3_child_record("mix-v3-kid", v3_leaf_grant(), "mix-v3-only", 1,
                                            program::ProgramChildState::Publishing);
    v3_must_rel(tr, true, "mix-v3-only", 1, std::nullopt, v3_kid_rec, "m1.v3kid.tr");
    const auto v3_kid_row  = *tr.load_child_relation_sync(kV3Owner, "mix-v3-only", "mix-v3-kid");
    const auto v3_kid_head = *tr.load_child_relation_head_sync(kV3Owner, "mix-v3-only");
    v3_write_storage_rel(v3, v3_kid_row, v3_kid_head, std::nullopt, false);
    fix->record_lineage(v3_p1.run_lineage->lineage_id());

    // 3. V3Seeded run across v2 -> v3 seam (events, effects, commands, contexts, hooks).
    const std::string sr      = "mix-seeded-run";
    const auto        s_c1    = v3_make_context(sr, 1, std::nullopt);
    const auto        s_c2    = v3_make_context(sr, 2, s_c1.epoch.id());
    const auto        s_c3    = v3_make_context(sr, 3, s_c2.epoch.id());
    const auto        hk_p    = v3_make_hook(sr, 'd', neograph::HookExecutionState::Pending, 0, 2);
    auto              hk_d_d  = hk_p.data();
    hk_d_d.state              = neograph::HookExecutionState::Dispatched;
    hk_d_d.attempt_count      = 1;
    hk_d_d.fencing_token      = 1;
    hk_d_d.lease_expires_at   = hk_d_d.deadline;
    const auto        hk_disp = neograph::HookOutboxEntry::create(std::move(hk_d_d));
    auto              hk_dn_d = hk_disp.data();
    hk_dn_d.state             = neograph::HookExecutionState::Succeeded;
    hk_dn_d.lease_expires_at  = {};
    hk_dn_d.receipt           = neograph::HookExecutionReceipt::create(
        {hk_dn_d.invocation.id(), 1, neograph::HookExecutionState::Succeeded, {"eff", true, true, {}}, {}});
    const auto hk_done = neograph::HookOutboxEntry::create(std::move(hk_dn_d));
    const json cmd_done_json{
        {"status", "completed"},
        {"output", json{{"ok", true}}},
        {"failure", nullptr},
        {"execution_trace", json::array()},
        {"usage", json{{"wall_time_ms", 0}, {"model_tokens", 0}, {"monetary_microunits", 0},
                       {"program_operations", 0}, {"core_steps", 0}, {"peak_concurrency", 0}}}};

    const auto s_eff1 = v3_pending_effect("seed-eff-1");
    const auto s_eff2 = v3_pending_effect("seed-eff-2");
    const auto s_eff3 = v3_pending_effect("seed-eff-3");
    const auto s_eff4 = v3_pending_effect("seed-eff-4");

    auto sp1 = v3_first_pub(sr, v3_parent_budget(), 10);
    auto sp2 = v3_interrupt_effect_pub(sp1, s_eff1, "checkpoint-1", 20);
    sp2.commands            = {v3_command(1, 1)};
    sp2.context_publication = s_c1;
    sp2.hook_outbox_entries = {hk_p};
    auto sp3 = v3_resume_effect_pub(sp2, 30, 2);
    sp3.commands            = {v3_command(2, 1, cmd_done_json)};
    sp3.context_publication = s_c2;
    auto sp4 = v3_interrupt_effect_pub(sp3, s_eff2, "checkpoint-2", 40);

    std::string expected_head;
    for (const auto& p : {sp1, sp2, sp3, sp4}) {
        v3_must_pub(v2, expected_head, 1, p, "m1.seeded.v2");
        v3_must_pub(tr, expected_head, 1, p, "m1.seeded.tr");
        expected_head = p.journal_record.id;
    }

    auto sp5 = v3_resume_effect_pub(sp4, 50, 2);
    sp5.commands            = {v3_command(3, 2)};
    sp5.context_publication = s_c3;
    sp5.hook_outbox_entries = {hk_disp};
    v3_must_pub(tr, sp4.journal_record.id, 1, sp5, "m1.seeded.tr5");
    v3_write_storage_pub(v3, sp4.journal_record.id, sp5, true);

    auto sp6 = v3_interrupt_effect_pub(sp5, s_eff3, "checkpoint-3", 60);
    v3_must_pub(tr, sp5.journal_record.id, 1, sp6, "m1.seeded.tr6");
    v3_write_storage_pub(v3, sp5.journal_record.id, sp6, false);

    auto sp7 = v3_resume_effect_pub(sp6, 70, 1);
    sp7.commands            = {v3_command(4, 2, cmd_done_json)};
    sp7.hook_outbox_entries = {hk_done};
    v3_must_pub(tr, sp6.journal_record.id, 1, sp7, "m1.seeded.tr7");
    v3_write_storage_pub(v3, sp6.journal_record.id, sp7, false);

    auto sp8 = v3_interrupt_effect_pub(sp7, s_eff4, "checkpoint-4", 80);
    v3_must_pub(tr, sp7.journal_record.id, 1, sp8, "m1.seeded.tr8");
    v3_write_storage_pub(v3, sp7.journal_record.id, sp8, false);

    // 4. V3Seeded run whose ONLY command is in v2 (tests v2.load_command_publication_head fallback without re-entry).
    auto cv1     = v3_first_pub("mix-seeded-cmd-v2only", v3_parent_budget(), 10);
    cv1.commands = {v3_command(1, 1)};
    v3_must_pub(v2, "", 1, cv1, "m1.cmdv2.v2");
    v3_must_pub(tr, "", 1, cv1, "m1.cmdv2.tr1");
    auto cv2 = v3_next_pub(cv1, 20);
    v3_must_pub(tr, cv1.journal_record.id, 1, cv2, "m1.cmdv2.tr2");
    v3_write_storage_pub(v3, cv1.journal_record.id, cv2, true);

    // 5. V3Seeded child relations union parent (open + upgraded + new v3 child).
    const std::string sp = "mix-seeded-parent";
    const auto sp_run    = v3_first_pub(sp, v3_parent_budget(), 10);
    v3_must_pub(v2, "", 1, sp_run, "m1.sp.v2");
    v3_must_pub(tr, "", 1, sp_run, "m1.sp.tr");
    const auto k_stays = v3_child_record("kid-v2-stays", v3_leaf_grant(), sp, 1, program::ProgramChildState::Publishing);
    const auto k_up    = v3_child_record("kid-v2-upgraded", v3_leaf_grant(), sp, 1,
                                         program::ProgramChildState::Publishing);
    for (auto* st : {&v2, &tr}) {
        v3_must_rel(*st, true, sp, 1, std::nullopt, k_stays, "m1.sp.k1");
        v3_must_rel(*st, true, sp, 1, std::nullopt, k_up, "m1.sp.k2");
    }
    const auto v2_head_before = *v2.load_child_relation_head_sync(kV3Owner, sp);
    auto k_up_disp            = k_up;
    k_up_disp.state           = program::ProgramChildState::Dispatched;
    v3_must_rel(tr, false, sp, 1, 1, k_up_disp, "m1.sp.tr.k2_upd");
    const auto tr_row_k2  = *tr.load_child_relation_sync(kV3Owner, sp, "kid-v2-upgraded");
    const auto tr_head_3  = *tr.load_child_relation_head_sync(kV3Owner, sp);
    v3_write_storage_rel(v3, tr_row_k2, tr_head_3, v2_head_before, true);

    const auto k_new = v3_child_record("kid-v3-new", v3_leaf_grant(), sp, 1, program::ProgramChildState::Publishing);
    v3_must_rel(tr, true, sp, 1, std::nullopt, k_new, "m1.sp.tr.k3_ins");
    const auto tr_row_k3 = *tr.load_child_relation_sync(kV3Owner, sp, "kid-v3-new");
    const auto tr_head_4 = *tr.load_child_relation_head_sync(kV3Owner, sp);
    v3_write_storage_rel(v3, tr_row_k3, tr_head_4, tr_head_3, false);

    // 6. Corrupt / refusal streams in Mode 1.
    // 6a. Dual layout: present in v2 AND unseeded v3.
    const auto dual_p = v3_first_pub("mix-dual-run", v3_leaf_grant(), 10);
    v3_must_pub(v2, "", 1, dual_p, "m1.dual.v2");
    v3_write_storage_pub(v3, "", dual_p, false);
    // 6b. Orphan seeded ref: absent from v2, present in v3 with from_v2 = true.
    const auto orph_1 = v3_first_pub("mix-orphan-seeded", v3_leaf_grant(), 10);
    const auto orph_2 = v3_next_pub(orph_1, 20);
    v3_write_storage_pub(v3, orph_1.journal_record.id, orph_2, true);
    // 6c. Non-advancing child row_version (v2 has row_version=2, seeded v3 has row_version=1).
    const std::string bv = "mix-bad-ver-parent";
    const auto bv_run    = v3_first_pub(bv, v3_parent_budget(), 10);
    v3_must_pub(v2, "", 1, bv_run, "m1.bv.v2");
    const auto bv_kid = v3_child_record("kid-bad-ver", v3_leaf_grant(), bv, 1, program::ProgramChildState::Publishing);
    v3_must_rel(v2, true, bv, 1, std::nullopt, bv_kid, "m1.bv.ins");
    auto bv_kid_disp  = bv_kid;
    bv_kid_disp.state = program::ProgramChildState::Dispatched;
    v3_must_rel(v2, false, bv, 1, 1, bv_kid_disp, "m1.bv.upd");
    const auto bv_v2_head = *v2.load_child_relation_head_sync(kV3Owner, bv);
    const auto stale_row  = program::ProgramChildRelation::create({kV3Owner, bv, 1, bv_kid_disp, 1});
    const auto stale_head = program::ProgramChildRelationHead::create(
        {kV3Owner, bv, 3, 1, 1, bv_v2_head.committed_budget(), false, {}});
    v3_write_storage_rel(v3, stale_row, stale_head, bv_v2_head, true);

    return fix;
}

std::unique_ptr<V3CheckFixture> build_v3_fixture_mode2() {
    auto fix            = std::make_unique<V3CheckFixture>();
    fix->mode           = 2;
    fix->custom_storage = std::make_unique<memory_v3::MemoryV3Storage>(
        record_v3::schema_data().configuration, memory_v3::LayoutOptions{8});
    const auto p1 = v3_first_pub("err-run", v3_leaf_grant(), 10);
    v3_write_storage_pub(*fix->custom_storage, "", p1, false);
    const auto owner_ord = *fix->storage().layout().find_owner(kV3Owner);
    const auto run_ord   = *fix->storage().layout().find_run(owner_ord, "err-run");
    fix->err_seg_key     = record_v3::SegmentKey{record_v3::StreamKind::Run, run_ord, 1};
    return fix;
}

V3CheckFixture& require_v3_fixture(int id) {
    const auto it = g_v3_fixtures.find(id);
    if (it == g_v3_fixtures.end() || !it->second) throw std::invalid_argument("unknown v3 fixture id");
    return *it->second;
}

template <class T>
void check_equal(json& mismatches, json& checked, const std::string& label, const T& actual, const T& expected) {
    checked.push_back(label);
    const auto a = wasm::Codec<T>::encode(actual);
    const auto e = wasm::Codec<T>::encode(expected);
    if (a != e) {
        mismatches.push_back(json{{"label", label}, {"actual", a}, {"expected", e}});
    }
}

asio::awaitable<void> check_run_parity(json& mismatches, json& checked, const program::ProgramTransitionStore& got,
                                       const program::ProgramTransitionStore& truth, const std::string& prefix,
                                       std::string_view run_id) {
    check_equal(mismatches, checked, prefix + ".load",
                co_await got.load(kV3Owner, run_id), co_await truth.load(kV3Owner, run_id));
    check_equal(mismatches, checked, prefix + ".latest",
                co_await got.latest(kV3Owner, run_id), co_await truth.latest(kV3Owner, run_id));
    check_equal(mismatches, checked, prefix + ".loadRunPublicationHead",
                co_await got.load_run_publication_head(kV3Owner, run_id),
                co_await truth.load_run_publication_head(kV3Owner, run_id));
    for (const std::uint64_t after : {std::uint64_t{0}, std::uint64_t{1}}) {
        const auto sfx = std::to_string(after);
        check_equal(mismatches, checked, prefix + ".loadEvents:" + sfx,
                    co_await got.load_events(kV3Owner, run_id, after),
                    co_await truth.load_events(kV3Owner, run_id, after));
        check_equal(mismatches, checked, prefix + ".loadEffects:" + sfx,
                    co_await got.load_effects(kV3Owner, run_id, after),
                    co_await truth.load_effects(kV3Owner, run_id, after));
        check_equal(mismatches, checked, prefix + ".loadJavascriptCommands:" + sfx,
                    co_await got.load_javascript_commands(kV3Owner, run_id, after),
                    co_await truth.load_javascript_commands(kV3Owner, run_id, after));
        check_equal(mismatches, checked, prefix + ".loadContextPublications:" + sfx,
                    co_await got.load_context_publications(kV3Owner, run_id, after),
                    co_await truth.load_context_publications(kV3Owner, run_id, after));
    }
    check_equal(mismatches, checked, prefix + ".loadCommandPublicationHead",
                co_await got.load_command_publication_head(kV3Owner, run_id),
                co_await truth.load_command_publication_head(kV3Owner, run_id));
    check_equal(mismatches, checked, prefix + ".loadHookOutboxEntries",
                co_await got.load_hook_outbox_entries(kV3Owner, run_id),
                co_await truth.load_hook_outbox_entries(kV3Owner, run_id));
    co_await got.verify_stored_history(kV3Owner, run_id);
    checked.push_back(prefix + ".verifyStoredHistory");
    check_equal(mismatches, checked, prefix + ".loadEffectiveRuntimeState",
                co_await got.load_effective_runtime_state(kV3Owner, run_id),
                co_await truth.load_effective_runtime_state(kV3Owner, run_id));
    check_equal(mismatches, checked, prefix + ".loadChildSyntheses",
                co_await got.load_child_syntheses(kV3Owner, run_id),
                co_await truth.load_child_syntheses(kV3Owner, run_id));
    check_equal(mismatches, checked, prefix + ".loadMigrationPlan",
                co_await got.load_migration_plan(kV3Owner, run_id),
                co_await truth.load_migration_plan(kV3Owner, run_id));
    check_equal(mismatches, checked, prefix + ".loadRunLineage",
                co_await got.load_run_lineage(kV3Owner, run_id),
                co_await truth.load_run_lineage(kV3Owner, run_id));
    check_equal(mismatches, checked, prefix + ".loadExecutionLease",
                co_await got.load_execution_lease(kV3Owner, run_id),
                co_await truth.load_execution_lease(kV3Owner, run_id));
}

// Scenario 12: Pure-v3 field-for-field parity across all 23 read/verify operations (fixture 0).
asio::awaitable<int> scenario_v3_pure_parity(Run& state) {
    const auto& fix   = require_v3_fixture(0);
    const auto& truth = *fix.truth_owned;
    const auto& got   = *state.other.transitions;
    json mismatches   = json::array();
    json checked      = json::array();

    const auto before = wasm::js_store_stats();
    for (const char* rid :
         {"v3-run-1", "v3-eff-run", "v3-repl-1", "v3-repl-2", "v3-fork-src", "v3-fork-1", "v3-lease-run"}) {
        co_await check_run_parity(mismatches, checked, got, truth, rid, rid);
    }

    // Lineage, lineage head, generations, and generation initial publications.
    check_equal(mismatches, checked, "loadLineage",
                co_await got.load_lineage(kV3Owner, fix.m0_lineage_id),
                co_await truth.load_lineage(kV3Owner, fix.m0_lineage_id));
    check_equal(mismatches, checked, "loadLineageHead.1",
                co_await got.load_lineage_head(kV3Owner, fix.m0_lineage_id, fix.m0_head1_id),
                co_await truth.load_lineage_head(kV3Owner, fix.m0_lineage_id, fix.m0_head1_id));
    check_equal(mismatches, checked, "loadLineageHead.2",
                co_await got.load_lineage_head(kV3Owner, fix.m0_lineage_id, fix.m0_head2_id),
                co_await truth.load_lineage_head(kV3Owner, fix.m0_lineage_id, fix.m0_head2_id));
    check_equal(mismatches, checked, "loadLineageHead.absent",
                co_await got.load_lineage_head(kV3Owner, fix.m0_lineage_id, v3_digest('e')),
                std::optional<program::ProgramRunLineage>{});
    for (const std::uint64_t g : {std::uint64_t{1}, std::uint64_t{2}}) {
        check_equal(mismatches, checked, "loadGeneration." + std::to_string(g),
                    co_await got.load_generation(kV3Owner, fix.m0_lineage_id, g),
                    co_await truth.load_generation(kV3Owner, fix.m0_lineage_id, g));
        check_equal(mismatches, checked, "loadGenerationInitialPublication." + std::to_string(g),
                    co_await got.load_generation_initial_publication(kV3Owner, fix.m0_lineage_id, g),
                    co_await truth.load_generation_initial_publication(kV3Owner, fix.m0_lineage_id, g));
    }

    // GraphMigrationCapsule + absent capsule.
    check_equal(mismatches, checked, "loadGraphMigrationCapsule",
                co_await got.load_graph_migration_capsule(kV3Owner, "v3-cap-run", fix.m0_cap_head_id),
                fix.m0_expected_capsule);
    check_equal(mismatches, checked, "loadGraphMigrationCapsule.wrongHead",
                co_await got.load_graph_migration_capsule(kV3Owner, "v3-cap-run", v3_digest('f')),
                std::optional<program::GraphMigrationCapsule>{});

    // Child relation head, single row (present & absent), and list (open_only=false/true).
    check_equal(mismatches, checked, "loadChildRelationHead",
                co_await got.load_child_relation_head(kV3Owner, "v3-run-1"),
                co_await truth.load_child_relation_head(kV3Owner, "v3-run-1"));
    check_equal(mismatches, checked, "loadChildRelation.open",
                co_await got.load_child_relation(kV3Owner, "v3-run-1", "v3-child-open"),
                co_await truth.load_child_relation(kV3Owner, "v3-run-1", "v3-child-open"));
    check_equal(mismatches, checked, "loadChildRelation.closed",
                co_await got.load_child_relation(kV3Owner, "v3-run-1", "v3-child-closed"),
                co_await truth.load_child_relation(kV3Owner, "v3-run-1", "v3-child-closed"));
    check_equal(mismatches, checked, "loadChildRelation.absent",
                co_await got.load_child_relation(kV3Owner, "v3-run-1", "no-child"),
                std::optional<program::ProgramChildRelation>{});
    check_equal(mismatches, checked, "loadChildRelations.all",
                co_await got.load_child_relations(kV3Owner, "v3-run-1", false),
                co_await truth.load_child_relations(kV3Owner, "v3-run-1", false));
    check_equal(mismatches, checked, "loadChildRelations.open",
                co_await got.load_child_relations(kV3Owner, "v3-run-1", true),
                co_await truth.load_child_relations(kV3Owner, "v3-run-1", true));

    // Absent & wrong-owner isolation.
    check_equal(mismatches, checked, "load.absent",
                co_await got.load(kV3Owner, "no-such-run"), std::optional<program::ProgramRunRecord>{});
    check_equal(mismatches, checked, "load.wrongOwner",
                co_await got.load("other-owner", "v3-run-1"), std::optional<program::ProgramRunRecord>{});

    const auto after                   = wasm::js_store_stats();
    state.report["ok"]                 = mismatches.empty();
    state.report["mismatches"]         = std::move(mismatches);
    state.report["checked_count"]      = static_cast<unsigned long long>(checked.size());
    state.report["binary_calls_delta"] = static_cast<unsigned long long>(after.binary_calls - before.binary_calls);
    state.report["pending_delta"]      = static_cast<unsigned long long>(after.pending - before.pending);
    state.report["completed_delta"]    = static_cast<unsigned long long>(after.completed - before.completed);
    state.report["dropped_delta"]      = static_cast<unsigned long long>(after.dropped - before.dropped);
    state.report["waiting"]            = static_cast<unsigned long long>(after.waiting);
    co_return 0;
}

// Scenario 13: Mixed v2 + pure-v3 + V3Seeded splicing and child-relation union (fixture 1).
asio::awaitable<int> scenario_v3_mixed_parity(Run& state) {
    const auto& fix   = require_v3_fixture(1);
    const auto& truth = *fix.truth_owned;
    const auto& got   = *state.other.transitions;
    json mismatches   = json::array();
    json checked      = json::array();

    for (const char* rid : {"mix-v2-only", "mix-v3-only", "mix-seeded-run", "mix-seeded-cmd-v2only"}) {
        co_await check_run_parity(mismatches, checked, got, truth, rid, rid);
    }

    // Extra seeded sequence boundaries (before seam, on seam, mid-v3, past head).
    for (const std::uint64_t after :
         {std::uint64_t{2}, std::uint64_t{3}, std::uint64_t{4}, std::uint64_t{5}, std::uint64_t{7},
          std::uint64_t{10}}) {
        const auto sfx = std::to_string(after);
        check_equal(mismatches, checked, "seeded.events:" + sfx,
                    co_await got.load_events(kV3Owner, "mix-seeded-run", after),
                    co_await truth.load_events(kV3Owner, "mix-seeded-run", after));
        check_equal(mismatches, checked, "seeded.effects:" + sfx,
                    co_await got.load_effects(kV3Owner, "mix-seeded-run", after),
                    co_await truth.load_effects(kV3Owner, "mix-seeded-run", after));
        check_equal(mismatches, checked, "seeded.commands:" + sfx,
                    co_await got.load_javascript_commands(kV3Owner, "mix-seeded-run", after),
                    co_await truth.load_javascript_commands(kV3Owner, "mix-seeded-run", after));
    }
    for (const std::uint64_t after : {std::uint64_t{2}, std::uint64_t{3}}) {
        check_equal(mismatches, checked, "seeded.contexts:" + std::to_string(after),
                    co_await got.load_context_publications(kV3Owner, "mix-seeded-run", after),
                    co_await truth.load_context_publications(kV3Owner, "mix-seeded-run", after));
    }

    // Mixed relation parents (pure v2, pure v3, and V3Seeded union).
    for (const char* pid : {"mix-v2-only", "mix-v3-only", "mix-seeded-parent"}) {
        check_equal(mismatches, checked, std::string(pid) + ".relHead",
                    co_await got.load_child_relation_head(kV3Owner, pid),
                    co_await truth.load_child_relation_head(kV3Owner, pid));
        check_equal(mismatches, checked, std::string(pid) + ".relsAll",
                    co_await got.load_child_relations(kV3Owner, pid, false),
                    co_await truth.load_child_relations(kV3Owner, pid, false));
        check_equal(mismatches, checked, std::string(pid) + ".relsOpen",
                    co_await got.load_child_relations(kV3Owner, pid, true),
                    co_await truth.load_child_relations(kV3Owner, pid, true));
    }
    check_equal(mismatches, checked, "seeded.relSingleV2",
                co_await got.load_child_relation(kV3Owner, "mix-seeded-parent", "kid-v2-stays"),
                co_await truth.load_child_relation(kV3Owner, "mix-seeded-parent", "kid-v2-stays"));
    check_equal(mismatches, checked, "seeded.relSingleV3Upgraded",
                co_await got.load_child_relation(kV3Owner, "mix-seeded-parent", "kid-v2-upgraded"),
                co_await truth.load_child_relation(kV3Owner, "mix-seeded-parent", "kid-v2-upgraded"));
    check_equal(mismatches, checked, "seeded.relSingleV3New",
                co_await got.load_child_relation(kV3Owner, "mix-seeded-parent", "kid-v3-new"),
                co_await truth.load_child_relation(kV3Owner, "mix-seeded-parent", "kid-v3-new"));

    state.report["ok"]            = mismatches.empty();
    state.report["mismatches"]    = std::move(mismatches);
    state.report["checked_count"] = static_cast<unsigned long long>(checked.size());
    co_return 0;
}

// Scenario 14: Dual-layout, orphan seeded v2 head, and non-advancing seeded relation row_version refusals.
asio::awaitable<int> scenario_v3_dual_refusals(Run& state) {
    json rows = json::array();
    co_await attempt(rows, "dual_layout", state.other.transitions->load(kV3Owner, "mix-dual-run"));
    co_await attempt(rows, "orphan_seeded", state.other.transitions->load(kV3Owner, "mix-orphan-seeded"));
    co_await attempt(rows, "stale_seeded_child",
                     state.other.transitions->load_child_relations(kV3Owner, "mix-bad-ver-parent", false));
    state.report["rows"] = rows;
    co_return 0;
}

// Scenario 15: Mode 2 error & recovery probes on "err-run".
asio::awaitable<int> scenario_v3_errors(Run& state) {
    json rows = json::array();
    co_await attempt(rows, "load", state.other.transitions->load(kV3Owner, "err-run"));
    state.report["rows"] = rows;
    co_return 0;
}

// Scenario 16: Transport failures (verify_stored_history also hits layout/segments) and all 6 read-only write guards.
asio::awaitable<int> scenario_v3_transport_and_readonly(Run& state) {
    json       rows  = json::array();
    const auto w_pub = v3_first_pub("w-run", v3_leaf_grant(), 10);
    const auto w_kid = v3_child_record("kid", v3_leaf_grant(), "w-run", 1, program::ProgramChildState::Publishing);
    co_await attempt(rows, "load", state.other.transitions->load(kV3Owner, "err-run"));
    co_await attempt(rows, "compare_publish_readonly", state.other.transitions->compare_publish(kV3Owner, "", 1, w_pub));
    co_await attempt(rows, "compare_publish_execution_readonly",
                     state.other.transitions->compare_publish_execution(kV3Owner, "", 1, w_pub, std::nullopt,
                                                                        std::nullopt));
    co_await attempt(rows, "compare_publish_takeover_readonly",
                     state.other.transitions->compare_publish_takeover(kV3Owner, "w-run", v3_digest('1'), 1));
    co_await attempt(rows, "compare_publish_takeover_execution_readonly",
                     state.other.transitions->compare_publish_takeover_execution(
                         kV3Owner, "w-run", v3_digest('1'), 1, v3_lease_for(w_pub, v3_digest('5'))));
    co_await attempt(rows, "insert_child_readonly",
                     state.other.transitions->insert_child_relation(kV3Owner, "w-run", 1, w_kid));
    auto w_kid_disp  = w_kid;
    w_kid_disp.state = program::ProgramChildState::Dispatched;
    co_await attempt(rows, "update_child_readonly",
                     state.other.transitions->update_child_relation(kV3Owner, "w-run", 1, 1, w_kid_disp));
    state.report["rows"] = rows;
    co_return 0;
}

// Scenario 17: Pending binary v3 Promise across destroy or cancel.
asio::awaitable<int> scenario_v3_wait(Run& state) {
    state.report["started"] = true;
    try {
        (void)co_await state.other.transitions->load(kV3Owner, "err-run");
        state.report["resumed"] = true;
    } catch (...) {
        state.report["cancelled"] = describe(std::current_exception());
        throw;
    }
    co_return 0;
}

struct SpawnJoinState {
    asio::steady_timer timer;
    std::size_t        remaining = 0;
    std::exception_ptr first_error;

    SpawnJoinState(const asio::any_io_executor& ex, std::size_t count)
        : timer(ex, asio::steady_timer::time_point::max()), remaining(count) {}

    void on_done(std::exception_ptr err) {
        if (err && !first_error) first_error = std::move(err);
        if (--remaining == 0) timer.cancel();
    }
};

asio::awaitable<void> await_join(const std::shared_ptr<SpawnJoinState>& join) {
    if (join->remaining > 0) {
        asio::error_code ec;
        co_await join->timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    }
    if (join->first_error) std::rethrow_exception(join->first_error);
}

template <class T>
std::string enum_text(const T& v) {
    return wasm::Codec<T>::encode(v).template get<std::string>();
}

template <class A, class B>
bool codec_equal(const A& a, const B& b) {
    return wasm::Codec<A>::encode(a) == wasm::Codec<B>::encode(b);
}

// Scenario 18: AwaitInterleave read-set claim races (budget exhaustion vs spawn, spawn vs takeover, stale fence).
asio::awaitable<int> scenario_v3_claim_races(Run& state) {
    const auto ex = co_await asio::this_coro::executor;
    const program::RunBudget race_budget{100000, 1000, 1000, 4, 100, 100, 2, 2, 1};

    const auto bud_init = v3_first_pub("race-budget", race_budget, 10);
    const auto tk_init  = v3_first_pub("race-tk", v3_parent_budget(), 10);
    const auto st_init  = v3_first_pub("race-st", v3_parent_budget(), 10);

    if (co_await state.other.transitions->compare_publish(kV3Owner, "", 1, bud_init) !=
            program::ProgramTransitionPublishResult::Published ||
        co_await state.other.transitions->compare_publish(kV3Owner, "", 1, tk_init) !=
            program::ProgramTransitionPublishResult::Published ||
        co_await state.other.transitions->compare_publish(kV3Owner, "", 1, st_init) !=
            program::ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("scenario 18 failed to seed initial runs");
    }

    // (a) parent budget spend vs child spawn
    std::optional<program::ProgramChildRelationOutcome> race_a_plain;
    std::optional<program::ProgramChildRelationOutcome> race_a_other;
    {
        auto join = std::make_shared<SpawnJoinState>(ex, 2);
        asio::co_spawn(
            ex,
            [&]() -> asio::awaitable<void> {
                race_a_plain = co_await state.plain.transitions->insert_child_relation(
                    kV3Owner, "race-budget", 1,
                    v3_child_record("kid-a", v3_leaf_grant(), "race-budget", 1,
                                    program::ProgramChildState::Publishing));
            },
            [join](std::exception_ptr e) { join->on_done(std::move(e)); });
        asio::co_spawn(
            ex,
            [&]() -> asio::awaitable<void> {
                race_a_other = co_await state.other.transitions->insert_child_relation(
                    kV3Owner, "race-budget", 1,
                    v3_child_record("kid-b", v3_leaf_grant(), "race-budget", 1,
                                    program::ProgramChildState::Publishing));
            },
            [join](std::exception_ptr e) { join->on_done(std::move(e)); });
        co_await await_join(join);
    }

    // (b) spawn vs parent takeover
    std::optional<program::ProgramChildRelationOutcome> race_b_plain;
    program::ProgramTransitionPublishResult             race_b_other = program::ProgramTransitionPublishResult::Unknown;
    {
        auto join = std::make_shared<SpawnJoinState>(ex, 2);
        asio::co_spawn(
            ex,
            [&]() -> asio::awaitable<void> {
                race_b_plain = co_await state.plain.transitions->insert_child_relation(
                    kV3Owner, "race-tk", 1,
                    v3_child_record("kid-tk", v3_leaf_grant(), "race-tk", 1, program::ProgramChildState::Publishing));
            },
            [join](std::exception_ptr e) { join->on_done(std::move(e)); });
        asio::co_spawn(
            ex,
            [&]() -> asio::awaitable<void> {
                race_b_other = co_await state.other.transitions->compare_publish_takeover(
                    kV3Owner, "race-tk", tk_init.journal_record.id, 1);
            },
            [join](std::exception_ptr e) { join->on_done(std::move(e)); });
        co_await await_join(join);
    }

    // (c) stale fence superseding an in-flight writer
    program::ProgramTransitionPublishResult race_c_plain = program::ProgramTransitionPublishResult::Unknown;
    program::ProgramTransitionPublishResult race_c_other = program::ProgramTransitionPublishResult::Unknown;
    {
        auto join = std::make_shared<SpawnJoinState>(ex, 2);
        asio::co_spawn(
            ex,
            [&]() -> asio::awaitable<void> {
                race_c_plain = co_await state.plain.transitions->compare_publish(
                    kV3Owner, st_init.journal_record.id, 1, v3_next_pub(st_init, 20));
            },
            [join](std::exception_ptr e) { join->on_done(std::move(e)); });
        asio::co_spawn(
            ex,
            [&]() -> asio::awaitable<void> {
                race_c_other = co_await state.other.transitions->compare_publish_takeover(
                    kV3Owner, "race-st", st_init.journal_record.id, 1);
            },
            [join](std::exception_ptr e) { join->on_done(std::move(e)); });
        co_await await_join(join);
    }

    state.report["a_plain_status"]  = enum_text(race_a_plain->status);
    state.report["a_plain_refusal"] = enum_text(race_a_plain->refusal);
    state.report["a_other_status"]  = enum_text(race_a_other->status);
    state.report["b_plain_status"]  = enum_text(race_b_plain->status);
    state.report["b_plain_refusal"] = enum_text(race_b_plain->refusal);
    state.report["b_other"]         = enum_text(race_b_other);
    state.report["c_plain"]         = enum_text(race_c_plain);
    state.report["c_other"]         = enum_text(race_c_other);
    co_return 0;
}

// Scenario 19: N=4 concurrent commits coalesce into one host commitBatch call.
asio::awaitable<int> scenario_v3_batch_coalesce(Run& state) {
    if (co_await state.plain.transitions->compare_publish(
            kV3Owner, "", 1, v3_first_pub("batch-owner-init", v3_leaf_grant(), 5)) !=
        program::ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("scenario 19 failed to pre-seed owner ordinal");
    }
    const auto ex = co_await asio::this_coro::executor;
    std::vector<program::ProgramTransitionPublishResult> results(4, program::ProgramTransitionPublishResult::Unknown);
    auto join = std::make_shared<SpawnJoinState>(ex, 4);
    for (std::size_t i = 0; i < 4; ++i) {
        asio::co_spawn(
            ex,
            [&, i]() -> asio::awaitable<void> {
                results[i] = co_await state.plain.transitions->compare_publish(
                    kV3Owner, "", 1,
                    v3_first_pub("batch-" + std::to_string(i), v3_leaf_grant(), 10 + static_cast<std::int64_t>(i)));
            },
            [join](std::exception_ptr e) { join->on_done(std::move(e)); });
    }
    co_await await_join(join);

    json verdicts = json::array();
    bool all_loaded = true;
    for (std::size_t i = 0; i < 4; ++i) {
        verdicts.push_back(enum_text(results[i]));
        const auto rec = co_await state.plain.transitions->load(kV3Owner, "batch-" + std::to_string(i));
        if (!rec.has_value()) all_loaded = false;
    }
    state.report["verdicts"]   = std::move(verdicts);
    state.report["all_loaded"] = all_loaded;
    co_return 0;
}

// Scenario 20: Cancelling one caller mid-batch leaves peers publishing cleanly without orphaning.
asio::awaitable<int> scenario_v3_mid_batch_cancel(Run& state) {
    if (co_await state.plain.transitions->compare_publish(
            kV3Owner, "", 1, v3_first_pub("cancel-owner-init", v3_leaf_grant(), 5)) !=
        program::ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("scenario 20 failed to pre-seed owner ordinal");
    }
    const auto ex = co_await asio::this_coro::executor;
    auto keep1 = program::ProgramTransitionPublishResult::Unknown;
    auto keep3 = program::ProgramTransitionPublishResult::Unknown;
    bool drop_cancelled = false;
    std::string drop_error;
    auto join = std::make_shared<SpawnJoinState>(ex, 3);

    asio::co_spawn(
        ex,
        [&]() -> asio::awaitable<void> {
            keep1 = co_await state.plain.transitions->compare_publish(
                kV3Owner, "", 1, v3_first_pub("cancel-keep-1", v3_leaf_grant(), 10));
        },
        [join](std::exception_ptr e) { join->on_done(std::move(e)); });

    asio::co_spawn(
        ex,
        [&]() -> asio::awaitable<void> {
            try {
                (void)co_await state.plain.transitions->compare_publish(
                    kV3Owner, "", 1, v3_first_pub("cancel-drop", v3_leaf_grant(), 20));
            } catch (const std::exception& err) {
                drop_cancelled = true;
                drop_error     = err.what();
            }
        },
        asio::bind_cancellation_slot(state.cancel.slot(),
                                     [join](std::exception_ptr e) { join->on_done(std::move(e)); }));

    asio::co_spawn(
        ex,
        [&]() -> asio::awaitable<void> {
            keep3 = co_await state.plain.transitions->compare_publish(
                kV3Owner, "", 1, v3_first_pub("cancel-keep-3", v3_leaf_grant(), 30));
        },
        [join](std::exception_ptr e) { join->on_done(std::move(e)); });

    co_await await_join(join);

    const auto r1 = co_await state.plain.transitions->load(kV3Owner, "cancel-keep-1");
    const auto r3 = co_await state.plain.transitions->load(kV3Owner, "cancel-keep-3");
    state.report["keep1"]          = enum_text(keep1);
    state.report["keep3"]          = enum_text(keep3);
    state.report["drop_cancelled"] = drop_cancelled;
    state.report["drop_error"]     = drop_error;
    state.report["keep1_loaded"]   = r1.has_value();
    state.report["keep3_loaded"]   = r3.has_value();
    co_return 0;
}

// Scenario 21: Mixed v2 -> v3 lazy per-stream seeding preserves v2 heads untouched and splices readback cleanly.
asio::awaitable<int> scenario_v3_mixed_seeding(Run& state) {
    auto& v3 = *state.plain.transitions;
    auto& v2 = *state.other.transitions;

    const json cmd_done_json{
        {"status", "completed"},
        {"output", json{{"ok", true}}},
        {"failure", nullptr},
        {"execution_trace", json::array()},
        {"usage", json{{"wall_time_ms", 0}, {"model_tokens", 0}, {"monetary_microunits", 0},
                       {"program_operations", 0}, {"core_steps", 0}, {"peak_concurrency", 0}}}};

    auto       sp1 = v3_first_pub("seed-run", v3_parent_budget(), 10);
    v3_attach_initial_lineage(sp1);

    auto       sp2 = v3_interrupt_effect_pub(sp1, v3_pending_effect("seed-eff-1"), "cp-seed-1", 20);
    const auto c1  = v3_make_context("seed-run", 1, std::nullopt);
    const auto hk1 = v3_make_hook("seed-run", 'd', neograph::HookExecutionState::Pending, 0, 2);
    sp2.commands            = {v3_command(1, 1)};
    sp2.context_publication = c1;
    sp2.hook_outbox_entries = {hk1};
    v3_attach_same_generation_lineage(sp2, *sp1.run_lineage);

    const auto sp_parent = v3_first_pub("seed-parent", v3_parent_budget(), 10);
    const auto k_v2 =
        v3_child_record("seed-kid-v2", v3_leaf_grant(), "seed-parent", 1, program::ProgramChildState::Publishing);

    if (co_await v2.compare_publish(kV3Owner, "", 1, sp1) != program::ProgramTransitionPublishResult::Published ||
        co_await v2.compare_publish(kV3Owner, sp1.journal_record.id, 1, sp2) !=
            program::ProgramTransitionPublishResult::Published ||
        co_await v2.compare_publish(kV3Owner, "", 1, sp_parent) !=
            program::ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("scenario 21 failed to seed v2 baseline");
    }
    const auto ins_v2 = co_await v2.insert_child_relation(kV3Owner, "seed-parent", 1, k_v2);
    if (ins_v2.status != program::ProgramChildRelationStatus::Applied) {
        throw std::runtime_error("scenario 21 failed to seed v2 child relation");
    }

    const std::string lin_id        = sp1.run_lineage->lineage_id();
    const auto        v2_head_pre   = co_await v2.latest(kV3Owner, "seed-run");
    const auto        v2_lin_pre    = co_await v2.load_lineage(kV3Owner, lin_id);
    const auto        v2_rel_pre    = co_await v2.load_child_relation_head(kV3Owner, "seed-parent");

    auto       sp3    = v3_resume_effect_pub(sp2, 30, 1);
    const auto c2     = v3_make_context("seed-run", 2, c1.epoch.id());
    auto       hk2_d  = hk1.data();
    hk2_d.state       = neograph::HookExecutionState::Dispatched;
    hk2_d.attempt_count = 1;
    hk2_d.fencing_token = 1;
    hk2_d.lease_expires_at = hk2_d.deadline;
    const auto hk2    = neograph::HookOutboxEntry::create(std::move(hk2_d));
    sp3.commands            = {v3_command(2, 1, cmd_done_json)};
    sp3.context_publication = c2;
    sp3.hook_outbox_entries = {hk2};
    v3_attach_same_generation_lineage(sp3, *sp2.run_lineage);

    const auto pub3 = co_await v3.compare_publish(kV3Owner, sp2.journal_record.id, 1, sp3);
    auto       k_v2_upd = k_v2;
    k_v2_upd.state      = program::ProgramChildState::Dispatched;
    const auto upd_v3   = co_await v3.update_child_relation(kV3Owner, "seed-parent", 1, 1, k_v2_upd);
    const auto k_v3     = v3_child_record("seed-kid-v3", v3_leaf_grant(), "seed-parent", 1,
                                          program::ProgramChildState::Publishing);
    const auto ins_v3   = co_await v3.insert_child_relation(kV3Owner, "seed-parent", 1, k_v3);

    const auto v2_head_post = co_await v2.latest(kV3Owner, "seed-run");
    const auto v2_lin_post  = co_await v2.load_lineage(kV3Owner, lin_id);
    const auto v2_rel_post  = co_await v2.load_child_relation_head(kV3Owner, "seed-parent");

    const auto run_back  = co_await v3.load(kV3Owner, "seed-run");
    const auto evs       = co_await v3.load_events(kV3Owner, "seed-run", 0);
    const auto effs      = co_await v3.load_effects(kV3Owner, "seed-run", 0);
    const auto cmds      = co_await v3.load_javascript_commands(kV3Owner, "seed-run", 0);
    const auto ctxs      = co_await v3.load_context_publications(kV3Owner, "seed-run", 0);
    const auto hooks     = co_await v3.load_hook_outbox_entries(kV3Owner, "seed-run");
    const auto gen1      = co_await v3.load_generation(kV3Owner, lin_id, 1);
    const auto lin_back  = co_await v3.load_lineage(kV3Owner, lin_id);
    const auto rels      = co_await v3.load_child_relations(kV3Owner, "seed-parent", false);
    co_await v3.verify_stored_history(kV3Owner, "seed-run");

    state.report["pub3"]              = enum_text(pub3);
    state.report["upd_v3"]            = enum_text(upd_v3.status);
    state.report["ins_v3"]            = enum_text(ins_v3.status);
    state.report["v2_run_untouched"]  = codec_equal(v2_head_pre, v2_head_post);
    state.report["v2_lin_untouched"]  = codec_equal(v2_lin_pre, v2_lin_post);
    state.report["v2_rel_untouched"]  = codec_equal(v2_rel_pre, v2_rel_post);
    state.report["run_matches"]       = codec_equal(run_back, std::optional<program::ProgramRunRecord>(sp3.run_record));
    state.report["events_count"]      = static_cast<unsigned long long>(evs.size());
    state.report["effects_count"]     = static_cast<unsigned long long>(effs.size());
    state.report["commands_count"]    = static_cast<unsigned long long>(cmds.size());
    state.report["contexts_count"]    = static_cast<unsigned long long>(ctxs.size());
    state.report["hooks_count"]       = static_cast<unsigned long long>(hooks.size());
    state.report["hook_dispatched"]   = (!hooks.empty() && hooks[0].data().state == neograph::HookExecutionState::Dispatched);
    state.report["gen1_matches"]      = (gen1 && gen1->run_id() == "seed-run");
    state.report["lineage_matches"]   = codec_equal(lin_back, sp3.run_lineage);
    state.report["relations_count"]   = static_cast<unsigned long long>(rels.size());
    co_return 0;
}

// Scenario 22: Slice 4c streamed Zstd K=4 continuation, warm ContextCache vs cold re-feed, and conflict non-promotion.
asio::awaitable<int> scenario_v3_zstd_streamed(Run& state) {
    const auto ex = co_await asio::this_coro::executor;
    auto& plain = *state.plain.transitions;
    auto& other = *state.other.transitions;

    std::vector<program::ProgramTransitionPublication> pubs;
    pubs.push_back(v3_first_pub("zstd-run-1", v3_parent_budget(), 10));
    if (co_await plain.compare_publish(kV3Owner, "", 1, pubs.back()) !=
        program::ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("scenario 22 seq 1 failed");
    }
    for (std::size_t step = 2; step <= 6; ++step) {
        const auto& prev = pubs.back();
        const auto  eff  = v3_pending_effect("zstd-eff-" + std::to_string(step));
        auto        next = (step % 2 == 0)
                               ? v3_interrupt_effect_pub(prev, eff, "cp-" + std::to_string(step),
                                                         static_cast<std::int64_t>(step * 10))
                               : v3_resume_effect_pub(prev, static_cast<std::int64_t>(step * 10), 1);
        if (co_await plain.compare_publish(kV3Owner, prev.journal_record.id, 1, next) !=
            program::ProgramTransitionPublishResult::Published) {
            throw std::runtime_error("scenario 22 seq " + std::to_string(step) + " failed");
        }
        pubs.push_back(std::move(next));
    }

    const auto mid_stats = wasm::v3_context_cache_stats(plain);
    const auto& head6    = pubs.back();
    auto        z7_conf  = v3_resume_effect_pub(head6, 70, 1);
    auto        z7_win   = v3_resume_effect_pub(head6, 75, 1);

    // Concurrent conflict on z7: other (cold cache budget=0) wins while plain's commitBatch is held by JS gate.
    auto res_plain7 = program::ProgramTransitionPublishResult::Unknown;
    auto res_other7 = program::ProgramTransitionPublishResult::Unknown;
    {
        auto join = std::make_shared<SpawnJoinState>(ex, 2);
        asio::co_spawn(
            ex,
            [&]() -> asio::awaitable<void> {
                res_plain7 = co_await plain.compare_publish(kV3Owner, head6.journal_record.id, 1, z7_conf);
            },
            [join](std::exception_ptr e) { join->on_done(std::move(e)); });
        asio::co_spawn(
            ex,
            [&]() -> asio::awaitable<void> {
                res_other7 = co_await other.compare_publish(kV3Owner, head6.journal_record.id, 1, z7_win);
            },
            [join](std::exception_ptr e) { join->on_done(std::move(e)); });
        co_await await_join(join);
    }
    const auto after_conflict_stats = wasm::v3_context_cache_stats(plain);

    // Cold re-feed on other (budget=0) for seq 8 on top of z7_win, then read parity across both adapters.
    auto z8 = v3_interrupt_effect_pub(z7_win, v3_pending_effect("zstd-eff-8"), "cp-8", 80);
    const auto res_other8 = co_await other.compare_publish(kV3Owner, z7_win.journal_record.id, 1, z8);

    const auto other_stats = wasm::v3_context_cache_stats(other);
    const auto evs_plain   = co_await plain.load_events(kV3Owner, "zstd-run-1", 0);
    const auto evs_other   = co_await other.load_events(kV3Owner, "zstd-run-1", 0);
    const auto rec_plain   = co_await plain.load(kV3Owner, "zstd-run-1");
    co_await plain.verify_stored_history(kV3Owner, "zstd-run-1");

    state.report["mid_size"]            = mid_stats ? static_cast<unsigned long long>(mid_stats->size) : 0ULL;
    state.report["mid_hits"]            = mid_stats ? static_cast<unsigned long long>(mid_stats->hit_count) : 0ULL;
    state.report["mid_misses"]          = mid_stats ? static_cast<unsigned long long>(mid_stats->miss_count) : 0ULL;
    state.report["mid_evictions"]       = mid_stats ? static_cast<unsigned long long>(mid_stats->eviction_count) : 0ULL;
    state.report["res_plain7"]          = enum_text(res_plain7);
    state.report["res_other7"]          = enum_text(res_other7);
    state.report["after_conflict_size"] = after_conflict_stats
                                              ? static_cast<unsigned long long>(after_conflict_stats->size)
                                              : 99ULL;
    state.report["res_other8"]          = enum_text(res_other8);
    state.report["other_hits"]          = other_stats ? static_cast<unsigned long long>(other_stats->hit_count) : 99ULL;
    state.report["other_misses"]        = other_stats ? static_cast<unsigned long long>(other_stats->miss_count) : 0ULL;
    state.report["events_plain"]        = static_cast<unsigned long long>(evs_plain.size());
    state.report["events_other"]        = static_cast<unsigned long long>(evs_other.size());
    state.report["events_equal"]        = codec_equal(evs_plain, evs_other);
    state.report["run_matches_z8"]      = codec_equal(rec_plain, std::optional<program::ProgramRunRecord>(z8.run_record));
    co_return 0;
}

// Scenario 23: Probe Zstd write failures (fault non-promotion + retry recovery OR manifest / missing-dict / ZSTD=OFF).
asio::awaitable<int> scenario_v3_zstd_probe(Run& state) {
    auto& plain = *state.plain.transitions;
    json  rows  = json::array();
    const auto z1 = v3_first_pub("zstd-probe", v3_parent_budget(), 10);
    co_await attempt(rows, "first", plain.compare_publish(kV3Owner, "", 1, z1));
    if (rows[0]["outcome"] == "value") {
        const auto s1 = wasm::v3_context_cache_stats(plain);
        state.report["cache_size_after_first"] = s1 ? static_cast<unsigned long long>(s1->size) : 0ULL;
        const auto z2 = v3_interrupt_effect_pub(z1, v3_pending_effect("zstd-probe-eff"), "cp-p", 20);
        co_await attempt(rows, "second", plain.compare_publish(kV3Owner, z1.journal_record.id, 1, z2));
        const auto s2 = wasm::v3_context_cache_stats(plain);
        state.report["cache_size_after_second"] = s2 ? static_cast<unsigned long long>(s2->size) : 99ULL;
        if (rows[1]["outcome"] == "exception") {
            co_await attempt(rows, "third", plain.compare_publish(kV3Owner, z1.journal_record.id, 1, z2));
            const auto evs = co_await plain.load_events(kV3Owner, "zstd-probe", 0);
            state.report["recovered_events"] = static_cast<unsigned long long>(evs.size());
            co_await plain.verify_stored_history(kV3Owner, "zstd-probe");
        }
    }
    state.report["rows"] = std::move(rows);
    co_return 0;
}

// Scenario 24: Refresh WriteCodecSetup after mid-demand-loop profiles refresh across all four JsV3Writes ops.
asio::awaitable<int> scenario_v3_write_profile_refresh(Run& state) {
    auto& plain = *state.plain.transitions;
    auto& other = *state.other.transitions;

    // Warm plain's empty profile cache before another writer introduces profile 0.
    (void)co_await plain.load(kV3Owner, "warm-stale-profiles");

    switch (g_v3_subcase) {
    case 0: {
        const auto p1 = v3_first_pub("prof-pub", v3_parent_budget(), 10);
        if (co_await other.compare_publish(kV3Owner, "", 1, p1) !=
            program::ProgramTransitionPublishResult::Published) {
            throw std::runtime_error("scenario 24 subcase 0 other publish failed");
        }
        const auto res = co_await plain.compare_publish(kV3Owner, p1.journal_record.id, 1, v3_next_pub(p1, 20));
        co_await plain.verify_stored_history(kV3Owner, "prof-pub");
        const auto evs = co_await plain.load_events(kV3Owner, "prof-pub", 0);
        state.report["status"]       = enum_text(res);
        state.report["events_count"] = static_cast<unsigned long long>(evs.size());
        break;
    }
    case 1: {
        const auto p1 = v3_first_pub("prof-ins", v3_parent_budget(), 10);
        if (co_await other.compare_publish(kV3Owner, "", 1, p1) !=
            program::ProgramTransitionPublishResult::Published) {
            throw std::runtime_error("scenario 24 subcase 1 other publish failed");
        }
        const auto k0 = v3_child_record("kid-0", v3_leaf_grant(), "prof-ins", 1, program::ProgramChildState::Publishing);
        if ((co_await other.insert_child_relation(kV3Owner, "prof-ins", 1, k0)).status !=
            program::ProgramChildRelationStatus::Applied) {
            throw std::runtime_error("scenario 24 subcase 1 other insert failed");
        }
        const auto k1 = v3_child_record("kid-1", v3_leaf_grant(), "prof-ins", 1, program::ProgramChildState::Publishing);
        const auto ins_res = co_await plain.insert_child_relation(kV3Owner, "prof-ins", 1, k1);
        const auto rels    = co_await plain.load_child_relations(kV3Owner, "prof-ins", false);
        state.report["status"]          = enum_text(ins_res.status);
        state.report["relations_count"] = static_cast<unsigned long long>(rels.size());
        break;
    }
    case 2: {
        const auto p1 = v3_first_pub("prof-upd", v3_parent_budget(), 10);
        if (co_await other.compare_publish(kV3Owner, "", 1, p1) !=
            program::ProgramTransitionPublishResult::Published) {
            throw std::runtime_error("scenario 24 subcase 2 other publish failed");
        }
        auto kid = v3_child_record("kid-0", v3_leaf_grant(), "prof-upd", 1, program::ProgramChildState::Publishing);
        if ((co_await other.insert_child_relation(kV3Owner, "prof-upd", 1, kid)).status !=
            program::ProgramChildRelationStatus::Applied) {
            throw std::runtime_error("scenario 24 subcase 2 other insert failed");
        }
        kid.state = program::ProgramChildState::Dispatched;
        const auto upd_res = co_await plain.update_child_relation(kV3Owner, "prof-upd", 1, 1, kid);
        const auto back    = co_await plain.load_child_relation(kV3Owner, "prof-upd", "kid-0");
        state.report["status"]           = enum_text(upd_res.status);
        state.report["child_dispatched"] = (back && back->child().state == program::ProgramChildState::Dispatched);
        break;
    }
    case 3: {
        const auto p1 = v3_first_pub("prof-tk", v3_parent_budget(), 10);
        if (co_await other.compare_publish(kV3Owner, "", 1, p1) !=
            program::ProgramTransitionPublishResult::Published) {
            throw std::runtime_error("scenario 24 subcase 3 other publish failed");
        }
        const auto tk_res = co_await plain.compare_publish_takeover(kV3Owner, "prof-tk", p1.journal_record.id, 1);
        const auto back   = co_await plain.load(kV3Owner, "prof-tk");
        co_await plain.verify_stored_history(kV3Owner, "prof-tk");
        state.report["status"] = enum_text(tk_res);
        state.report["fence"]  = back ? static_cast<unsigned long long>(back->continuation().fence) : 0ULL;
        break;
    }
    case 4: {
        if (co_await other.compare_publish(kV3Owner, "", 1, v3_first_pub("seed-other-run", v3_parent_budget(), 10)) !=
            program::ProgramTransitionPublishResult::Published) {
            throw std::runtime_error("scenario 24 subcase 4 other publish failed");
        }
        // New Absent run has zero v3 segments to read; relies on ordinal_retry when host profiles grew.
        const auto res = co_await plain.compare_publish(
            kV3Owner, "", 1, v3_first_pub("absent-new-run", v3_parent_budget(), 10));
        co_await plain.verify_stored_history(kV3Owner, "absent-new-run");
        const auto evs = co_await plain.load_events(kV3Owner, "absent-new-run", 0);
        state.report["status"]       = enum_text(res);
        state.report["events_count"] = static_cast<unsigned long long>(evs.size());
        break;
    }
    case 5: {
        const auto ex = co_await asio::this_coro::executor;
        const auto p1 = v3_first_pub("coalesce-existing", v3_parent_budget(), 10);
        if (co_await other.compare_publish(kV3Owner, "", 1, p1) !=
            program::ProgramTransitionPublishResult::Published) {
            throw std::runtime_error("scenario 24 subcase 5 other publish failed");
        }
        auto res_a = program::ProgramTransitionPublishResult::Conflict;
        auto res_b = program::ProgramTransitionPublishResult::Conflict;
        {
            auto join = std::make_shared<SpawnJoinState>(ex, 2);
            asio::co_spawn(
                ex,
                [&]() -> asio::awaitable<void> {
                    res_a = co_await plain.compare_publish(
                        kV3Owner, "", 1, v3_first_pub("coalesce-absent", v3_leaf_grant(), 10));
                },
                [join](std::exception_ptr e) { join->on_done(std::move(e)); });
            asio::co_spawn(
                ex,
                [&]() -> asio::awaitable<void> {
                    res_b = co_await plain.compare_publish(kV3Owner, p1.journal_record.id, 1, v3_next_pub(p1, 20));
                },
                [join](std::exception_ptr e) { join->on_done(std::move(e)); });
            co_await await_join(join);
        }
        if (res_a != program::ProgramTransitionPublishResult::Published ||
            res_b != program::ProgramTransitionPublishResult::Published) {
            throw std::runtime_error("scenario 24 subcase 5 mixed-epoch coalesce publish did not publish");
        }
        co_await plain.verify_stored_history(kV3Owner, "coalesce-absent");
        co_await plain.verify_stored_history(kV3Owner, "coalesce-existing");
        state.report["status_a"]      = enum_text(res_a);
        state.report["status_b"]      = enum_text(res_b);
        state.report["both_verified"] = true;
        break;
    }
    default:
        throw std::invalid_argument("unknown scenario 24 subcase");
    }
    co_return 0;
}

// Scenario 25: Coalesced batch rolls back prior committed member mutations if a later member throws.
asio::awaitable<int> scenario_v3_batch_error_atomic(Run& state) {
    const auto ex = co_await asio::this_coro::executor;
    auto& plain   = *state.plain.transitions;
    auto& seed    = state.other.transitions ? *state.other.transitions : plain;
    if (co_await seed.compare_publish(kV3Owner, "", 1, v3_first_pub("atomic-owner-init", v3_leaf_grant(), 5)) !=
        program::ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("scenario 25 failed to pre-seed owner ordinal");
    }

    bool ok0_threw   = false;
    bool boom1_threw = false;
    {
        auto join = std::make_shared<SpawnJoinState>(ex, 2);
        asio::co_spawn(
            ex,
            [&]() -> asio::awaitable<void> {
                try {
                    (void)co_await plain.compare_publish(kV3Owner, "", 1,
                                                         v3_first_pub("atomic-ok-0", v3_leaf_grant(), 10));
                } catch (const std::exception&) {
                    ok0_threw = true;
                }
            },
            [join](std::exception_ptr e) { join->on_done(std::move(e)); });
        asio::co_spawn(
            ex,
            [&]() -> asio::awaitable<void> {
                try {
                    (void)co_await plain.compare_publish(kV3Owner, "", 1,
                                                         v3_first_pub("atomic-boom-1", v3_leaf_grant(), 20));
                } catch (const std::exception&) {
                    boom1_threw = true;
                }
            },
            [join](std::exception_ptr e) { join->on_done(std::move(e)); });
        co_await await_join(join);
    }

    const auto r0 = co_await plain.load(kV3Owner, "atomic-ok-0");
    const auto r1 = co_await plain.load(kV3Owner, "atomic-boom-1");
    state.report["ok0_threw"]    = ok0_threw;
    state.report["boom1_threw"]  = boom1_threw;
    state.report["ok0_absent"]   = !r0.has_value();
    state.report["boom1_absent"] = !r1.has_value();
    co_return 0;
}

// Scenario 26: Collected and RetryableConflict round-trip across commitBatch and wire codec without promoting contexts.
asio::awaitable<int> scenario_v3_gc_verdicts(Run& state) {
    auto& plain = *state.plain.transitions;

    const auto codec_col = wasm::Codec<program::ProgramTransitionPublishResult>::encode(
        program::ProgramTransitionPublishResult::Collected);
    const auto codec_ret = wasm::Codec<program::ProgramTransitionPublishResult>::encode(
        program::ProgramTransitionPublishResult::RetryableConflict);
    state.report["wire_collected_ok"] =
        (codec_col == json("collected") &&
         wasm::Codec<program::ProgramTransitionPublishResult>::decode(codec_col) ==
             program::ProgramTransitionPublishResult::Collected);
    state.report["wire_retryable_ok"] =
        (codec_ret == json("retryable_conflict") &&
         wasm::Codec<program::ProgramTransitionPublishResult>::decode(codec_ret) ==
             program::ProgramTransitionPublishResult::RetryableConflict);

    const auto seed_pub = v3_first_pub("gc-seed-run", v3_parent_budget(), 5);
    const auto res_seed = co_await plain.compare_publish(kV3Owner, "", 1, seed_pub);
    if (res_seed != program::ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("scenario 26 seed publish failed");
    }
    const auto stats_seed      = wasm::v3_context_cache_stats(plain);
    const auto res_collected   = co_await plain.compare_publish(
        kV3Owner, "", 1, v3_first_pub("gc-collected-run", v3_parent_budget(), 10));
    const auto stats_collected = wasm::v3_context_cache_stats(plain);
    const auto res_retryable   = co_await plain.compare_publish(
        kV3Owner, "", 1, v3_first_pub("gc-retryable-run", v3_parent_budget(), 20));
    const auto stats_retryable = wasm::v3_context_cache_stats(plain);
    const auto res_tk_col      = co_await plain.compare_publish_takeover(
        kV3Owner, "gc-seed-run", seed_pub.journal_record.id, 1);
    const auto res_tk_ret      = co_await plain.compare_publish_takeover(
        kV3Owner, "gc-seed-run", seed_pub.journal_record.id, 1);
    const auto res_retry_ok    = co_await plain.compare_publish(
        kV3Owner, "", 1, v3_first_pub("gc-retryable-run", v3_parent_budget(), 30));
    co_await plain.verify_stored_history(kV3Owner, "gc-retryable-run");
    const auto absent_collected = co_await plain.load(kV3Owner, "gc-collected-run");

    state.report["res_collected"]      = enum_text(res_collected);
    state.report["res_retryable"]      = enum_text(res_retryable);
    state.report["res_tk_collected"]   = enum_text(res_tk_col);
    state.report["res_tk_retryable"]   = enum_text(res_tk_ret);
    state.report["res_retry_ok"]       = enum_text(res_retry_ok);
    state.report["collected_absent"]   = !absent_collected.has_value();
    state.report["seed_cache_size"]    = stats_seed ? static_cast<unsigned long long>(stats_seed->size) : 0ULL;
    state.report["col_cache_size"]     = stats_collected ? static_cast<unsigned long long>(stats_collected->size) : 0ULL;
    state.report["ret_cache_size"]     = stats_retryable ? static_cast<unsigned long long>(stats_retryable->size) : 0ULL;
    co_return 0;
}

program::ProgramTransitionPublication v3_first_pub_with_input(
    const std::string& run_id, const program::RunBudget& granted, std::int64_t time, const json& input_json) {
    auto pub              = v3_first_pub(run_id, granted, time);
    auto data             = v3_copy_run(pub.run_record);
    data.invocation.input = input_json;
    pub.run_record        = program::ProgramRunRecord::create(std::move(data));
    return pub;
}

// Scenario 27: Persistent Format v3 shared_blob & segment_blob_edge over NGV3 binary bridge.
// Subcase 0: dedup across 3 runs, multi-blob embedded 0x00 CBOR headers, concurrent coalesced batch offset shift,
// and cross-instance load + verify_stored_history.
// Subcase 1: verify_stored_history on "sb-1" fails closed after external body tamper or missing edge.
asio::awaitable<int> scenario_v3_shared_blobs(Run& state) {
    auto& plain = *state.plain.transitions;

    if (g_v3_subcase == 1) {
        bool        threw = false;
        std::string err_text;
        try {
            co_await plain.verify_stored_history(kV3Owner, "sb-1");
        } catch (const std::exception& e) {
            threw    = true;
            err_text = e.what();
        }
        state.report["verify_threw"] = threw;
        state.report["verify_error"] = err_text;
        co_return 0;
    }

    auto& other = *state.other.transitions;

    const json shared_input{
        {"kind", "shared"},
        {"blob", std::string(6000, 'd')},
    };
    const json multi_input{
        {"part_a", std::string(4096, 'a')},
        {"part_b", std::string(4352, 'b')},
    };
    const json coal1_input{{"tag", "c1"}, {"blob", std::string(4500, 'm')}};
    const json coal2_input{{"tag", "c2"}, {"blob", std::string(4600, 'n')}};

    for (const std::string& run_id : {"sb-1", "sb-2", "sb-3"}) {
        const auto pub = v3_first_pub_with_input(run_id, v3_parent_budget(), 10, shared_input);
        if (co_await plain.compare_publish(kV3Owner, "", 1, pub) != program::ProgramTransitionPublishResult::Published) {
            throw std::runtime_error("scenario 27 shared publish failed for " + run_id);
        }
    }
    if (co_await plain.compare_publish(
            kV3Owner, "", 1, v3_first_pub_with_input("sb-multi", v3_parent_budget(), 20, multi_input)) !=
        program::ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("scenario 27 multi publish failed");
    }

    const auto ex = co_await asio::this_coro::executor;
    auto       join = std::make_shared<SpawnJoinState>(ex, 2);
    program::ProgramTransitionPublishResult c1_res = program::ProgramTransitionPublishResult::Conflict;
    program::ProgramTransitionPublishResult c2_res = program::ProgramTransitionPublishResult::Conflict;
    asio::co_spawn(
        ex,
        [&]() -> asio::awaitable<void> {
            c1_res = co_await plain.compare_publish(
                kV3Owner, "", 1, v3_first_pub_with_input("sb-c1", v3_leaf_grant(), 30, coal1_input));
        },
        [join](std::exception_ptr e) { join->on_done(std::move(e)); });
    asio::co_spawn(
        ex,
        [&]() -> asio::awaitable<void> {
            c2_res = co_await plain.compare_publish(
                kV3Owner, "", 1, v3_first_pub_with_input("sb-c2", v3_leaf_grant(), 31, coal2_input));
        },
        [join](std::exception_ptr e) { join->on_done(std::move(e)); });
    co_await await_join(join);
    if (c1_res != program::ProgramTransitionPublishResult::Published ||
        c2_res != program::ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("scenario 27 coalesced batch publish failed");
    }

    struct ExpectedRun {
        const char* run_id;
        const json* input;
    };
    const std::array<ExpectedRun, 4> expected_runs{{
        {"sb-1", &shared_input},
        {"sb-multi", &multi_input},
        {"sb-c1", &coal1_input},
        {"sb-c2", &coal2_input},
    }};
    for (const auto& er : expected_runs) {
        const auto loaded = co_await other.load(kV3Owner, er.run_id);
        if (!loaded || loaded->invocation().input != *er.input) {
            throw std::runtime_error(std::string("scenario 27 load mismatch for ") + er.run_id);
        }
        co_await other.verify_stored_history(kV3Owner, er.run_id);
    }

    state.report["sb_ok"] = true;
    co_return 0;
}

asio::awaitable<int> dispatch(int scenario) {
    auto& state = *run;
    switch (scenario) {
    case 0: co_return co_await scenario_pending(state);
    case 1: co_return co_await scenario_immediate(state);
    case 2:
    case 3: co_return co_await scenario_probe(state);
    case 4: co_return co_await scenario_mixed(state);
    case 5:
    case 6: co_return co_await scenario_wait(state);
    case 8: co_return co_await scenario_program(state, false);
    case 9: co_return co_await scenario_program(state, true);
    case 10: co_return co_await scenario_synchronous_tool(state);
#if NEOGRAPH_BUILD_SQLITE
    case 11: co_return co_await scenario_sqlite_native(state);
#endif
    case 12: co_return co_await scenario_v3_pure_parity(state);
    case 13: co_return co_await scenario_v3_mixed_parity(state);
    case 14: co_return co_await scenario_v3_dual_refusals(state);
    case 15: co_return co_await scenario_v3_errors(state);
    case 16: co_return co_await scenario_v3_transport_and_readonly(state);
    case 17: co_return co_await scenario_v3_wait(state);
    case 18: co_return co_await scenario_v3_claim_races(state);
    case 19: co_return co_await scenario_v3_batch_coalesce(state);
    case 20: co_return co_await scenario_v3_mid_batch_cancel(state);
    case 21: co_return co_await scenario_v3_mixed_seeding(state);
    case 22: co_return co_await scenario_v3_zstd_streamed(state);
    case 23: co_return co_await scenario_v3_zstd_probe(state);
    case 24: co_return co_await scenario_v3_write_profile_refresh(state);
    case 25: co_return co_await scenario_v3_batch_error_atomic(state);
    case 26: co_return co_await scenario_v3_gc_verdicts(state);
    case 27: co_return co_await scenario_v3_shared_blobs(state);
    default: throw std::invalid_argument("no such scenario");
    }
}

}  // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE int ng_check_begin_opts(int scenario, int plain, int other,
                                             int plain_contract, int other_contract) {
    try {
        run = std::make_unique<Run>();
        run->loop.emplace(run->host);
        if (scenario == 11) {
            run->sqlite_set_id = plain;
        } else {
            if (plain) {
                run->plain = wasm::adapt_js_stores(plain, make_v3_adapt_opts(g_v3_adapt_plain_override, plain_contract));
            }
            if (other) {
                run->other = wasm::adapt_js_stores(other, make_v3_adapt_opts(g_v3_adapt_other_override, other_contract));
            }
        }
        wasm::set_js_store_executor(run->loop->executor());
        auto done = [state = run.get()](std::exception_ptr error, int) {
            if (error) {
                state->report["failure"] = describe(error);
                state->state             = 2;
            } else {
                state->state = 1;
            }
        };
        if (scenario == 6 || scenario == 17) {
            asio::co_spawn(run->loop->executor(), dispatch(scenario),
                           asio::bind_cancellation_slot(run->cancel.slot(), std::move(done)));
            run->loop->wake();
        } else {
            run->loop->spawn(dispatch(scenario), std::move(done));
        }
        return 0;
    } catch (const std::exception&) {
        report_text = describe(std::current_exception()).dump();
        return -1;
    }
}

// Starts a scenario. Returns 0, or -1 when it could not start (ng_check_report() says why).
EMSCRIPTEN_KEEPALIVE int ng_check_begin(int scenario, int plain, int other) {
    return ng_check_begin_opts(scenario, plain, other, wasm::kJsTransitionContractV2, wasm::kJsTransitionContractV2);
}

// Runs one task of the host. Returns 1 when one ran, 0 when none was ready.
EMSCRIPTEN_KEEPALIVE int ng_check_step() {
    if (!run) return 0;
    try {
        if (!run->host->step()) return 0;
        ++run->steps;
        return 1;
    } catch (...) {
        run->report["step_failure"] = describe(std::current_exception());
        run->state                  = 2;
        return 0;
    }
}

EMSCRIPTEN_KEEPALIVE int ng_check_state() { return run ? run->state : 0; }
EMSCRIPTEN_KEEPALIVE int ng_check_steps() { return run ? static_cast<int>(run->steps) : 0; }
// 1 when the host has no task ready and the loop has no turn scheduled: nothing is waiting to run.
EMSCRIPTEN_KEEPALIVE int ng_check_idle() { return run && run->host->ready() == 0 && run->loop->idle() ? 1 : 0; }

// Emits a terminal cancellation to the coroutine of scenario 6 or 17.
EMSCRIPTEN_KEEPALIVE void ng_check_cancel() {
    if (!run) return;
    run->cancel.emit(asio::cancellation_type::terminal);
    run->loop->wake();  // a cancellation from outside the loop schedules the turn that delivers it
}

// What the bridge has done since the module started, as JSON; it outlives a scenario.
EMSCRIPTEN_KEEPALIVE const char* ng_check_bridge() {
    const auto stats     = wasm::js_store_stats();
    json       bridge    = json::object();
    bridge["calls"]        = static_cast<unsigned long long>(stats.calls);
    bridge["binary_calls"] = static_cast<unsigned long long>(stats.binary_calls);
    bridge["immediate"]    = static_cast<unsigned long long>(stats.immediate);
    bridge["pending"]      = static_cast<unsigned long long>(stats.pending);
    bridge["completed"]    = static_cast<unsigned long long>(stats.completed);
    bridge["dropped"]      = static_cast<unsigned long long>(stats.dropped);
    bridge["waiting"]      = static_cast<unsigned long long>(stats.waiting);
    bridge_text            = bridge.dump();
    return bridge_text.c_str();
}

EMSCRIPTEN_KEEPALIVE const char* ng_check_report() {
    if (run) {
        run->report["host_steps"] = static_cast<unsigned long long>(run->steps);
        report_text               = run->report.dump();
    }
    return report_text.c_str();
}

// Destroys the loop and the scenario. The executor given to the bridge goes first.
EMSCRIPTEN_KEEPALIVE void ng_check_end() {
    wasm::set_js_store_executor({});
    run.reset();
    g_v3_adapt_plain_override.reset();
    g_v3_adapt_other_override.reset();
    g_v3_subcase = 0;
}

EMSCRIPTEN_KEEPALIVE int ng_check_zstd_supported() {
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
    return 1;
#else
    return 0;
#endif
}

EMSCRIPTEN_KEEPALIVE const char* ng_check_train_v3_dict(int dict_id) {
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
    std::string              samples_buf;
    std::vector<std::size_t> sample_sizes;
    for (std::size_t i = 0; i < 96; ++i) {
        std::string sample =
            "{\"format\":\"neograph-program-event\",\"version\":2,\"run_id\":\"zstd-run-" +
            std::to_string(i % 7) + "\",\"sequence\":" + std::to_string(i + 1) +
            ",\"operation_id\":\"root\",\"core_generation_id\":\"sha256:" + std::string(64, '4') +
            "\",\"payload\":{\"kind\":\"started\",\"attempt\":1,\"wall_time_ms\":100000,\"model_tokens\":1000}}";
        sample_sizes.push_back(sample.size());
        samples_buf.append(sample);
    }
    ZDICT_fastCover_params_t params{};
    params.d                         = 8;
    params.steps                     = 4;
    params.f                         = 20;
    params.accel                     = 1;
    params.nbThreads                 = 1;
    params.zParams.compressionLevel  = 3;
    params.zParams.notificationLevel = 0;
    params.zParams.dictID            = static_cast<unsigned>(dict_id);

    std::vector<std::uint8_t> buf(4096);
    const std::size_t         trained_size = ZDICT_optimizeTrainFromBuffer_fastCover(
        buf.data(), buf.size(), samples_buf.data(), sample_sizes.data(), static_cast<unsigned>(sample_sizes.size()),
        &params);
    if (ZDICT_isError(trained_size)) {
        g_trained_dict_bytes.clear();
        g_trained_dict_meta_text =
            json{{"ok", false}, {"error", std::string(ZDICT_getErrorName(trained_size))}}.dump();
        return g_trained_dict_meta_text.c_str();
    }
    buf.resize(trained_size);
    g_trained_dict_bytes = std::move(buf);
    const std::string_view sv(reinterpret_cast<const char*>(g_trained_dict_bytes.data()), g_trained_dict_bytes.size());
    const auto             digest = neograph::detail::sha256_digest(sv);
    static constexpr char  kHex[] = "0123456789abcdef";
    std::string            hex;
    hex.reserve(digest.size() * 2);
    for (const std::uint8_t b : digest) {
        hex.push_back(kHex[b >> 4u]);
        hex.push_back(kHex[b & 0x0fu]);
    }
    g_trained_dict_meta_text =
        json{{"ok", true},
             {"dict_id", dict_id},
             {"byte_length", static_cast<unsigned long long>(g_trained_dict_bytes.size())},
             {"sha256", hex}}
            .dump();
    return g_trained_dict_meta_text.c_str();
#else
    (void)dict_id;
    g_trained_dict_bytes.clear();
    g_trained_dict_meta_text = json{{"ok", false}, {"error", "zstd disabled"}}.dump();
    return g_trained_dict_meta_text.c_str();
#endif
}

EMSCRIPTEN_KEEPALIVE const std::uint8_t* ng_check_v3_dict_ptr() {
    return g_trained_dict_bytes.empty() ? nullptr : g_trained_dict_bytes.data();
}

EMSCRIPTEN_KEEPALIVE int ng_check_v3_dict_len() { return static_cast<int>(g_trained_dict_bytes.size()); }

EMSCRIPTEN_KEEPALIVE void ng_check_set_v3_subcase(int subcase) { g_v3_subcase = subcase; }

EMSCRIPTEN_KEEPALIVE void ng_check_set_v3_adapt_config(int slot, const char* json_text) {
    auto& target = (slot == 0) ? g_v3_adapt_plain_override : g_v3_adapt_other_override;
    if (!json_text || !*json_text) {
        target.reset();
        return;
    }
    const json                 j = json::parse(json_text);
    wasm::JsStoreAdaptOptions  opts;
    opts.transition_contract_version = wasm::kJsTransitionContractV3;
    opts.require_v3_contract         = true;
    if (j.contains("context_cache_budget_bytes")) {
        opts.v3_context_cache_budget_bytes = j["context_cache_budget_bytes"].get<std::uint64_t>();
    }
    if (j.contains("write_profile") && !j["write_profile"].is_null()) {
        const auto&                   wp = j["write_profile"];
        wasm::JsV3WriteProfileConfig  cfg;
        cfg.codec_id = wp["codec_id"].get<std::uint64_t>();
        if (wp.contains("dictionary_id") && !wp["dictionary_id"].is_null()) {
            cfg.dictionary_id = wp["dictionary_id"].get<std::uint64_t>();
        }
        if (wp.contains("window_log") && !wp["window_log"].is_null()) {
            cfg.window_log = wp["window_log"].get<std::uint64_t>();
        }
        if (wp.contains("level") && !wp["level"].is_null()) {
            cfg.level = wp["level"].get<std::int64_t>();
        }
        if (wp.contains("restart_frame_k") && !wp["restart_frame_k"].is_null()) {
            cfg.restart_frame_k = wp["restart_frame_k"].get<std::uint64_t>();
        }
        opts.v3_write_profile = cfg;
    }
    if (j.contains("manifest") && !j["manifest"].is_null()) {
        std::vector<wasm::JsV3DictionaryManifestEntry> entries;
        for (const auto& item : j["manifest"]) {
            entries.push_back(wasm::JsV3DictionaryManifestEntry{
                static_cast<std::uint32_t>(item["id"].get<std::uint64_t>()),
                item["sha256"].get<std::string>(),
                item["byte_length"].get<std::uint64_t>(),
            });
        }
        opts.v3_test_dictionary_manifest = std::move(entries);
    }
    target = std::move(opts);
}

EMSCRIPTEN_KEEPALIVE const char* ng_check_adapt_opts(int handle, int contract_version, int require_v3) {
    json out = json::object();
    try {
        const auto set = wasm::adapt_js_stores(handle, wasm::JsStoreAdaptOptions{contract_version, require_v3 != 0});
        json       members = json::array();
        if (set.transitions) members.push_back(json("transitions"));
        if (set.programs) members.push_back(json("programs"));
        if (set.grants) members.push_back(json("grants"));
        if (set.fragments) members.push_back(json("fragments"));
        if (set.modules) members.push_back(json("modules"));
        if (set.checkpoints) members.push_back(json("checkpoints"));
        out["ok"]      = true;
        out["members"] = members;
    } catch (...) {
        out["ok"]      = false;
        auto detail    = describe(std::current_exception());
        out["type"]    = detail["type"];
        out["message"] = detail["message"];
    }
    report_text = out.dump();
    return report_text.c_str();
}

// Adapts a stores object and says what happened: {"ok": true, "members": [...]} or {"ok": false, "type", "message"}.
EMSCRIPTEN_KEEPALIVE const char* ng_check_adapt(int handle) {
    return ng_check_adapt_opts(handle, wasm::kJsTransitionContractV2, 0);
}

EMSCRIPTEN_KEEPALIVE int ng_check_v3_fixture_setup(int mode) {
    try {
        std::unique_ptr<V3CheckFixture> fix;
        if (mode == 0) fix = build_v3_fixture_mode0();
        else if (mode == 1) fix = build_v3_fixture_mode1();
        else if (mode == 2) fix = build_v3_fixture_mode2();
        else throw std::invalid_argument("unknown v3 fixture mode");
        g_v3_fixtures[mode] = std::move(fix);
        return mode;
    } catch (...) {
        g_v3_err = describe(std::current_exception()).dump();
        return -1;
    }
}

EMSCRIPTEN_KEEPALIVE void ng_check_v3_fixture_reset() {
    g_v3_fixtures.clear();
    g_v3_reply.clear();
}

EMSCRIPTEN_KEEPALIVE void ng_check_v3_fixture_set_error_mode(int fixture_id, int error_mode) {
    auto& fix        = require_v3_fixture(fixture_id);
    fix.error_mode   = error_mode;
    fix.header_calls = 0;
}

EMSCRIPTEN_KEEPALIVE int ng_check_v3_fixture_v2_set(int fixture_id) {
    const auto it = g_v3_fixtures.find(fixture_id);
    return (it == g_v3_fixtures.end() || !it->second) ? 0 : it->second->v2_set_id;
}

EMSCRIPTEN_KEEPALIVE int ng_check_v3_fixture_header(int fixture_id) {
    try {
        g_v3_reply = require_v3_fixture(fixture_id).answer_header();
        return static_cast<int>(g_v3_reply.size());
    } catch (...) {
        g_v3_err = describe(std::current_exception()).dump();
        return -1;
    }
}

EMSCRIPTEN_KEEPALIVE int ng_check_v3_fixture_layout(int fixture_id, const std::uint8_t* req, int req_len) {
    try {
        if (req_len < 0) throw std::invalid_argument("negative request length");
        const std::span<const std::uint8_t> span(req, static_cast<std::size_t>(req_len));
        g_v3_reply = require_v3_fixture(fixture_id).answer_layout(span);
        return static_cast<int>(g_v3_reply.size());
    } catch (...) {
        g_v3_err = describe(std::current_exception()).dump();
        return -1;
    }
}

EMSCRIPTEN_KEEPALIVE int ng_check_v3_fixture_segments(int fixture_id, const std::uint8_t* req, int req_len) {
    try {
        if (req_len < 0) throw std::invalid_argument("negative request length");
        const std::span<const std::uint8_t> span(req, static_cast<std::size_t>(req_len));
        g_v3_reply = require_v3_fixture(fixture_id).answer_segments(span);
        return static_cast<int>(g_v3_reply.size());
    } catch (...) {
        g_v3_err = describe(std::current_exception()).dump();
        return -1;
    }
}

EMSCRIPTEN_KEEPALIVE const std::uint8_t* ng_check_v3_fixture_reply_ptr() {
    return g_v3_reply.empty() ? nullptr : g_v3_reply.data();
}

EMSCRIPTEN_KEEPALIVE const char* ng_check_v3_fixture_error() { return g_v3_err.c_str(); }

}  // extern "C"

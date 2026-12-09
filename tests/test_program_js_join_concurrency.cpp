#include <neograph/async/host_loop.h>
#include <neograph/build_config.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/node.h>
#include <neograph/program/native.h>
#include <neograph/program/program.h>
#include <neograph/program/store.h>

#include "../src/core/host_timer.h"
#include "../src/core/runtime_clock.h"
#include "fixtures/manual_executor.h"
#include "fixtures/thread_census.h"

#include <asio/bind_cancellation_slot.hpp>
#include <asio/redirect_error.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using neograph::json;
using namespace neograph::graph;
using namespace neograph::program;
using neograph::host_test::HostedRuntime;

#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_QUICKJS)

std::string digest_char(char value) {
    return "sha256:" + std::string(64, value);
}

ExecutableManifest jc_manifest(ExecutableKind kind, std::string name, char id) {
    ExecutableManifest manifest{{kind, std::move(name), "1.0.0", digest_char(id)},
                                EffectMode::Brokered,
                                "attestation:jc-test",
                                {},
                                {},
                                {}};
    manifest.execution_guarantee = ExecutionGuarantee::Unmanaged;
    return manifest;
}

struct BarrierGroup {
    explicit BarrierGroup(unsigned parties, std::chrono::milliseconds timeout)
        : target(parties), wait_limit(timeout) {}

    bool arrive_and_wait() {
        std::unique_lock lock(mutex);
        const unsigned cur = ++active;
        if (cur > peak) peak = cur;
        ++arrived;
        if (arrived >= target) {
            released = true;
            cv.notify_all();
        } else {
            const bool met = cv.wait_for(lock, wait_limit, [&] { return released; });
            if (!met) timed_out = true;
        }
        --active;
        return !timed_out;
    }

    std::mutex                mutex;
    std::condition_variable   cv;
    unsigned                  target    = 0;
    std::chrono::milliseconds wait_limit{3000};
    unsigned                  arrived   = 0;
    unsigned                  active    = 0;
    unsigned                  peak      = 0;
    bool                      released  = false;
    bool                      timed_out = false;
};

struct ConcurrencyTracker {
    void enter() {
        const unsigned now = active.fetch_add(1, std::memory_order_acq_rel) + 1;
        unsigned       cur = peak.load(std::memory_order_relaxed);
        while (cur < now &&
               !peak.compare_exchange_weak(cur, now, std::memory_order_acq_rel,
                                           std::memory_order_relaxed)) {}
    }

    void leave() noexcept { active.fetch_sub(1, std::memory_order_acq_rel); }

    std::atomic<unsigned> active{0};
    std::atomic<unsigned> peak{0};
};

struct MemberNodeState {
    std::mutex                        mutex;
    std::map<std::string, unsigned>   runs;
    std::shared_ptr<BarrierGroup>     barrier;
    std::shared_ptr<ConcurrencyTracker> tracker;

    void reset(std::shared_ptr<BarrierGroup> b = {}, std::shared_ptr<ConcurrencyTracker> t = {}) {
        std::lock_guard lock(mutex);
        runs.clear();
        barrier = std::move(b);
        tracker = std::move(t);
    }

    void record(const std::string& key) {
        std::lock_guard lock(mutex);
        ++runs[key];
    }

    unsigned count(const std::string& key) {
        std::lock_guard lock(mutex);
        const auto      it = runs.find(key);
        return it == runs.end() ? 0U : it->second;
    }

    std::shared_ptr<BarrierGroup> current_barrier() {
        std::lock_guard lock(mutex);
        return barrier;
    }

    std::shared_ptr<ConcurrencyTracker> current_tracker() {
        std::lock_guard lock(mutex);
        return tracker;
    }
};

struct TrackGuard {
    std::shared_ptr<ConcurrencyTracker> tracker;
    explicit TrackGuard(std::shared_ptr<ConcurrencyTracker> t) : tracker(std::move(t)) {
        if (tracker) tracker->enter();
    }
    ~TrackGuard() {
        if (tracker) tracker->leave();
    }
};

#if !defined(__wasm32__)

void release_barrier_bytes(void*, const std::uint8_t* data, std::size_t) {
    delete[] data;
}

void destroy_barrier_plugin(void* userdata) {
    delete static_cast<std::shared_ptr<MemberNodeState>*>(userdata);
}

void cancel_barrier_plugin(void*, std::uint64_t) {}

std::int32_t invoke_barrier_plugin(void*                                            userdata,
                                   const neograph_program_native_invoke_request_v1* request,
                                   neograph_program_native_completion_v1            completion_callback,
                                   void* completion_userdata) {
    try {
        const auto& st = *static_cast<const std::shared_ptr<MemberNodeState>*>(userdata);
        const auto  parsed = json::parse(std::string_view(
            reinterpret_cast<const char*>(request->input_json.data), request->input_json.size));
        const std::string id = parsed.value("id", std::string{});
        st->record("hc:" + id);
        bool ok = true;
        if (const auto barrier = st->current_barrier()) {
            ok = barrier->arrive_and_wait();
            if (!ok) st->record("barrier-timeout");
        }
        const std::string payload = json{{"value", (ok ? "ok:" : "timeout:") + id}}.dump();
        auto*             bytes   = new std::uint8_t[payload.size()];
        std::memcpy(bytes, payload.data(), payload.size());
        neograph_program_native_result_v1 result{
            NEOGRAPH_PROGRAM_NATIVE_ABI_V1,
            sizeof(neograph_program_native_result_v1),
            NEOGRAPH_PROGRAM_NATIVE_COMPLETION_SUCCESS,
            {bytes, payload.size(), nullptr, release_barrier_bytes},
        };
        completion_callback(completion_userdata, &result);
        return NEOGRAPH_PROGRAM_NATIVE_INVOKE_ACCEPTED;
    } catch (...) {
        return NEOGRAPH_PROGRAM_NATIVE_INVOKE_REJECTED;
    }
}

#endif

// Multi-purpose deterministic member node driven by its `marker` channel:
//   "barrier:<id>"    -> blocks thread at BarrierGroup until all parties enter or timeout
//   "track:<id>"      -> yields briefly on HostTimer while counting concurrent active entries
//   "wait:<id>"       -> waits on a 30s cancellable HostTimer (cancelled by race/fail-fast/quorum/timeout)
//   "fast:<id>"       -> completes immediately with "ok:<id>"
//   "fail:<id>"       -> throws immediately
//   "fail-slow:<id>"  -> throws after a short cancellable 200ms HostTimer
//   "reconcile:<id>"  -> raises tool_effect_reconciliation until resumed, then waits 150ms cancellably
//   "ask:<id>"        -> raises approval interrupt until resumed
class JoinConcurrencyMemberNode final : public GraphNode {
public:
    JoinConcurrencyMemberNode(std::string name, std::shared_ptr<MemberNodeState> state)
        : name_(std::move(name)), state_(std::move(state)) {}

    asio::awaitable<NodeOutput> run(NodeInput input) override {
        const std::string marker = input.state.get("marker").get<std::string>();
        state_->record(marker);

        const auto colon = marker.find(':');
        const auto kind  = colon == std::string::npos ? marker : marker.substr(0, colon);
        const auto tag   = colon == std::string::npos ? std::string{} : marker.substr(colon + 1);

        if (kind == "barrier") {
            const auto barrier = state_->current_barrier();
            if (!barrier) throw std::runtime_error("missing BarrierGroup");
            const bool ok = barrier->arrive_and_wait();
            if (!ok) state_->record("barrier-timeout");
            NodeOutput output;
            output.writes.push_back(ChannelWrite{"value", (ok ? "ok:" : "timeout:") + tag});
            co_return output;
        }

        if (kind == "fail") {
            throw std::runtime_error("join concurrency failure sentinel:" + tag);
        }

        if (kind == "ask" && !input.ctx.resume_value) {
            throw NodeInterrupt("join approval required", json{{"request", "approve"}, {"tag", tag}});
        }

        if (kind == "reconcile" && !input.ctx.resume_value) {
            throw NodeInterrupt("Mediated Tool effect requires reconciliation",
                                json{{"kind", "tool_effect_reconciliation"},
                                     {"thread_id", input.ctx.thread_id},
                                     {"task_id", "jc-" + tag}});
        }

        const auto tracker = state_->current_tracker();
        TrackGuard guard(tracker);

        if (kind == "wait" || kind == "track" || kind == "fail-slow" || kind == "reconcile") {
            const auto delay = kind == "wait"
                                   ? std::chrono::milliseconds(30000)
                                   : (kind == "track"
                                          ? std::chrono::milliseconds(60)
                                          : (kind == "reconcile" ? std::chrono::milliseconds(150)
                                                                 : std::chrono::milliseconds(200)));
            neograph::async::HostTimer timer(co_await asio::this_coro::executor);
            timer.arm_after(delay);
            asio::error_code ended;
            co_await timer.async_wait(asio::bind_cancellation_slot(
                input.ctx.cancel_token->slot(), asio::redirect_error(asio::use_awaitable, ended)));
            if (ended) throw asio::system_error(ended);
            if (kind == "fail-slow") {
                throw std::runtime_error("join concurrency failure sentinel:" + tag);
            }
            if (kind == "reconcile") {
                state_->record("reconcile-settled:" + tag);
            }
        }

        NodeOutput output;
        if ((kind == "ask" || kind == "reconcile") && input.ctx.resume_value) {
            output.writes.push_back(
                ChannelWrite{"value", input.ctx.resume_value->at("decision")});
        } else {
            output.writes.push_back(ChannelWrite{"value", "ok:" + tag});
        }
        co_return output;
    }

    std::string get_name() const override { return name_; }

private:
    std::string                      name_;
    std::shared_ptr<MemberNodeState> state_;
};

struct JoinTestHarness {
    std::shared_ptr<MemberNodeState>           node_state = std::make_shared<MemberNodeState>();
    RegistrySnapshot                           registry;
    AdmissionProfile                           profile;
    PolicySnapshot                             policy;
    std::shared_ptr<InMemoryProgramStore>      store;
    std::shared_ptr<EngineGenerationCache>     engines;
    std::shared_ptr<ProgramCatalog>            catalog;
    std::shared_ptr<InMemoryCheckpointStore>   checkpoints;
    std::shared_ptr<InMemoryProgramTransitionStore> journal;

    struct ChildEntry {
        ProgramRuntimeChildBinding binding;
    };
    mutable std::mutex                                      bindings_mutex;
    std::map<std::pair<std::string, std::string>, ChildEntry> bindings;

    static constexpr const char* kOwner = "tenant:jc";

    static RegistrySnapshot make_registry(const std::shared_ptr<MemberNodeState>& st) {
        RegistrySnapshotBuilder rb;
#if !defined(__wasm32__)
        ExecutableManifest native_manifest{
            {ExecutableKind::Imported, "jc.barrier", "1.0.0", digest_char('c')},
            EffectMode::TrustedNative,
            "attestation:jc-test",
            {},
            {},
            {},
            ExecutionGuarantee::Unmanaged};
        rb.add_node(
            jc_manifest(ExecutableKind::Node, "jc-member", 'a'),
            [st](const std::string& name, const json&, const NodeContext&) {
                return std::make_unique<JoinConcurrencyMemberNode>(name, st);
            },
            json{{"type", "object"}},
            json{{"reads", json::array({"marker"})},
                 {"writes", json::array({"value"})},
                 {"exports", json::array({"value"})}},
            [native_id = native_manifest.identity](const json&) {
                return std::vector<ExecutableIdentity>{native_id};
            });
        NativeControlMetadata meta;
        meta.input_contract.schema  = json{{"type", "object"}};
        meta.output_contract.schema = json{{"type", "object"}};
        meta.idempotency            = NativeIdempotency::Idempotent;
        meta.replay_behavior        = NativeReplayBehavior::Unmanaged;
        meta.resource_declaration   = {4096, 4096, 10000, 1024 * 1024};
        neograph_program_native_binding_v1 raw_binding{
            NEOGRAPH_PROGRAM_NATIVE_ABI_V1,
            sizeof(neograph_program_native_binding_v1),
            new std::shared_ptr<MemberNodeState>(st),
            invoke_barrier_plugin,
            cancel_barrier_plugin,
            destroy_barrier_plugin,
        };
        rb.add_native(42, native_manifest,
                      NativeControlBinding::create(raw_binding, std::move(meta)));
#else
        rb.add_node(
            jc_manifest(ExecutableKind::Node, "jc-member", 'a'),
            [st](const std::string& name, const json&, const NodeContext&) {
                return std::make_unique<JoinConcurrencyMemberNode>(name, st);
            },
            json{{"type", "object"}},
            json{{"reads", json::array({"marker"})},
                 {"writes", json::array({"value"})},
                 {"exports", json::array({"value"})}});
#endif
        rb.add_reducer(
            jc_manifest(ExecutableKind::Reducer, "jc-overwrite", 'b'),
            [](const json&, const json& incoming) { return json(incoming); });
        return std::move(rb).build();
    }

    static AdmissionProfile make_profile(const RegistrySnapshot& reg) {
        AdmissionProfileBuilder pb;
        pb.id("jc-profile")
            .semantic_version("1.0.0")
            .registry(reg)
            .mode(AdmissionMode::TrustedEmbedding)
            .max_program_schema_version(PROGRAM_SCHEMA_VERSION_V4)
            .minimum_execution_guarantee(ExecutionGuarantee::Unmanaged)
            .allow_source_kind(SourceKind::CppBuilder)
            .allow_source_kind(SourceKind::JavaScript)
            .allow_effect_mode(EffectMode::Brokered)
            .allow_effect_mode(EffectMode::TrustedNative);
        for (const auto& id : reg.identities()) pb.allow_executable(id);
        return std::move(pb).build();
    }

    static PolicySnapshot make_policy(const AdmissionProfile& prof) {
        PolicySnapshotBuilder pol;
        pol.id("jc-policy")
            .semantic_version("1.0.0")
            .owner_scope(kOwner)
            .admission_profile(prof)
            .allow_capability(std::string(TRUSTED_NATIVE_CAPABILITY))
            .budget_ceiling(BudgetLimits{600000, 100000, 1000000, 16, 512, 512, 8, 4, 32})
            .minimum_execution_guarantee(ExecutionGuarantee::Unmanaged);
        return std::move(pol).build();
    }

    explicit JoinTestHarness()
        : registry(make_registry(node_state)),
          profile(make_profile(registry)),
          policy(make_policy(profile)),
          store(std::make_shared<InMemoryProgramStore>()),
          engines(std::make_shared<EngineGenerationCache>()),
          catalog(std::make_shared<ProgramCatalog>(CatalogConfig{
              store,
              registry,
              engines,
              "jc/v1",
              [](const std::vector<ExecutableIdentity>& requested) {
                  CatalogCapabilityBinding binding;
                  for (const auto& executable : requested)
                      binding.receipts.push_back(CapabilityBindingReceipt{executable, digest_char('e')});
                  return binding;
              },
              1,
              {},
              "attestation:jc-test"})),
          checkpoints(std::make_shared<InMemoryCheckpointStore>()),
          journal(std::make_shared<InMemoryProgramTransitionStore>()) {}

    std::unique_ptr<ProgramRuntime> make_runtime(
        std::size_t threads,
        std::optional<asio::any_io_executor> injected_executor = std::nullopt) const {
        RuntimeConfig config{
            catalog,
            checkpoints,
            {},
            journal,
            threads,
            [this](std::string_view owner_scope, std::string_view parent_version_id,
                   std::string_view binding_name) -> std::optional<ProgramRuntimeChildBinding> {
                if (owner_scope != kOwner) return std::nullopt;
                std::lock_guard lock(bindings_mutex);
                const auto it = bindings.find({std::string(parent_version_id),
                                               std::string(binding_name)});
                if (it == bindings.end()) return std::nullopt;
                return it->second.binding;
            }};
        if (injected_executor) config.executor = *injected_executor;
        return std::make_unique<ProgramRuntime>(std::move(config));
    }

    ProgramVersion admit_source(ProgramSource                      source,
                                std::optional<ProgramBudgetBounds> bounds = std::nullopt) const {
        ProgramCompilerConfig cfg{"jc/v1"};
        cfg.max_supported_child_depth = 4;
        ProgramCompiler compiler(registry, std::move(cfg));
        const auto      bundle =
            bounds ? compiler.compile(std::move(source), *bounds) : compiler.compile(std::move(source));
        return catalog->admit(bundle, ProgramAdmission{kOwner, profile, policy, {}});
    }

    ProgramVersion admit_js(std::string              main_body,
                            std::optional<RunBudget> max_budget = std::nullopt) const {
        const std::string src =
            "export function define() {\n"
            "  const g = ng.graph('main');\n"
            "  g.channel('marker', {reducer: 'jc-overwrite', initial: ''});\n"
            "  g.channel('value', {reducer: 'jc-overwrite', initial: ''});\n"
            "  g.node('work', {type: 'jc-member'});\n"
            "  g.entry('work');\n"
            "  g.exit('work');\n"
            "  return g;\n"
            "}\n"
            "export function* main(input) {\n" +
            std::move(main_body) + "\n}\n";
        const RunBudget floor{1, 0, 0, 1, 1, 1, 0, 0, 0};
        const RunBudget default_max{600000, 100000, 1000000, 16, 512, 512, 0, 4, 32};
        return admit_source(ProgramSource::from_javascript("test:jc.js", src),
                            ProgramBudgetBounds{floor, max_budget.value_or(default_max)});
    }

    ProgramVersion admit_core_only_child() const {
        const json definition{
            {"schema_version", 1},
            {"name", "main"},
            {"channels",
             json{{"marker", json{{"reducer", "jc-overwrite"}, {"initial", ""}}},
                  {"value", json{{"reducer", "jc-overwrite"}, {"initial", ""}}}}},
            {"nodes", json{{"work", json{{"type", "jc-member"}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                   json{{"from", "work"}, {"to", "__end__"}}})},
            {"conditional_edges", json::array()}};
        const auto req = [](const char* r, std::uint64_t lo, std::uint64_t hi) {
            return json{{"resource", r}, {"minimum", lo}, {"maximum", hi}};
        };
        const json doc{
            {"program_schema_version", PROGRAM_SCHEMA_VERSION_V1},
            {"input_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
            {"output_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
            {"root", json{{"op", "call_core"}, {"name", "main"}, {"definition", definition}}},
            {"declared_budget_requirements",
             json::array({req("wall_time_ms", 1, 30000), req("model_tokens", 0, 1000),
                          req("monetary_microunits", 0, 1000), req("max_concurrency", 1, 1),
                          req("max_program_operations", 1, 1), req("max_core_steps", 1, 8),
                          req("max_dynamic_compiles", 0, 0), req("max_child_depth", 0, 0),
                          req("max_total_children", 0, 0)})}};
        return admit_source(
            ProgramSource::from_cpp_builder("test:jc-core-child", PROGRAM_SCHEMA_VERSION_V1, doc));
    }

    void link_children_to(const ProgramVersion& parent,
                          const std::vector<std::pair<std::string, ProgramVersion>>& children) {
        ProgramModuleData module_data;
        module_data.owner_scope    = kOwner;
        module_data.coordinate     = ModuleCoordinate{"jc", "parent", "1.0.0", ""};
        module_data.attestation_id = "attestation:jc-test";
        std::vector<ProgramBundle> bundles;
        for (const auto& [name, version] : children) {
            const auto bundle = store->get_bundle_sync(version.bundle_id());
            if (!bundle) throw std::runtime_error("child bundle missing");
            bundles.push_back(*bundle);
            BudgetLimits child_limits{};
            for (const auto& req : bundle->declared_budget_requirements()) {
                if (req.resource == "wall_time_ms") child_limits.wall_time_ms = req.maximum;
                else if (req.resource == "model_tokens") child_limits.model_tokens = req.maximum;
                else if (req.resource == "monetary_microunits")
                    child_limits.monetary_microunits = req.maximum;
                else if (req.resource == "max_concurrency")
                    child_limits.max_concurrency = static_cast<std::uint32_t>(req.maximum);
                else if (req.resource == "max_program_operations")
                    child_limits.max_program_operations = req.maximum;
                else if (req.resource == "max_core_steps")
                    child_limits.max_core_steps = req.maximum;
                else if (req.resource == "max_dynamic_compiles")
                    child_limits.max_dynamic_compiles = static_cast<std::uint32_t>(req.maximum);
                else if (req.resource == "max_child_depth")
                    child_limits.max_child_depth = static_cast<std::uint32_t>(req.maximum);
                else if (req.resource == "max_total_children")
                    child_limits.max_total_children = req.maximum;
            }
            module_data.children.push_back(
                ChildProgramDescriptor{name,
                                       version.id(),
                                       {ModulePort{"input", bundle->input_contract()}},
                                       {ModulePort{"output", bundle->output_contract()}},
                                       bundle->capability_effect_closure().capabilities,
                                       bundle->capability_effect_closure().effects,
                                       child_limits,
                                       ExecutionGuarantee::Unmanaged});
            for (const auto& capability : bundle->capability_effect_closure().capabilities) {
                if (std::find(module_data.allowed_capabilities.begin(),
                              module_data.allowed_capabilities.end(),
                              capability) == module_data.allowed_capabilities.end())
                    module_data.allowed_capabilities.push_back(capability);
            }
            for (const auto& effect : bundle->capability_effect_closure().effects) {
                if (std::find(module_data.declared_effects.begin(),
                              module_data.declared_effects.end(),
                              effect) == module_data.declared_effects.end())
                    module_data.declared_effects.push_back(effect);
            }
        }
        const auto       parent_module = ProgramModule::create(std::move(module_data));
        ModuleResolution resolution;
        resolution.root = parent_module.coordinate();
        resolution.modules.push_back(parent_module);
        std::lock_guard lock(bindings_mutex);
        for (std::size_t i = 0; i < children.size(); ++i) {
            auto receipt = link_module_child(resolution, parent_module, children[i].first,
                                             bundles[i], children[i].second);
            bindings.insert_or_assign(
                {parent.id(), children[i].first},
                ChildEntry{ProgramRuntimeChildBinding{std::move(receipt), children[i].second}});
        }
    }
};

RunBudget make_budget(std::uint32_t max_concurrency = 8,
                      std::uint64_t ops             = 256,
                      std::uint64_t steps           = 256,
                      std::uint32_t child_depth     = 1,
                      std::uint64_t total_children  = 16) {
    return RunBudget{120000, 50000, 500000, max_concurrency, ops, steps, 0, child_depth, total_children};
}

ProgramResume make_resume(const ProgramResult& paused, json decision, std::string trace) {
    const auto intr = paused.interrupt();
    if (!intr) throw std::invalid_argument("expected interrupted result");
    std::string call_id;
    if (intr->pending_input) call_id = intr->pending_input->call_id();
    else if (intr->pending_effect) call_id = intr->pending_effect->call_id();
    return ProgramResume{json{{"decision", std::move(decision)}}, std::move(trace), {}, call_id};
}

struct ScopedSimulatedClock {
    neograph::async::detail::SimulatedClock clock{
        std::chrono::steady_clock::time_point(std::chrono::hours(1)),
        std::chrono::system_clock::time_point(std::chrono::milliseconds(1700000000000LL))};
    ScopedSimulatedClock() { neograph::async::detail::set_simulated_clock_for_testing(&clock); }
    ~ScopedSimulatedClock() { neograph::async::detail::set_simulated_clock_for_testing(nullptr); }
    ScopedSimulatedClock(const ScopedSimulatedClock&)            = delete;
    ScopedSimulatedClock& operator=(const ScopedSimulatedClock&) = delete;
};

#if NEOGRAPH_BUILD_THREADS

TEST(ProgramJsJoinConcurrencyTest, JavaScriptJoinMembersExecuteInParallelOnMultiThreadPool) {
    if constexpr (!NATIVE_CONTROLS_AVAILABLE) {
        GTEST_SKIP() << "Native host capabilities are unavailable on this platform";
    }
    JoinTestHarness harness;
    auto            barrier = std::make_shared<BarrierGroup>(4, std::chrono::milliseconds(3000));
    harness.node_state->reset(barrier);

    auto runtime = harness.make_runtime(4);
    const auto version = harness.admit_js(R"JS(
        const rs = yield ng.all([
            ng.hostCapability(42, {id: "0"}, "hc0"),
            ng.hostCapability(42, {id: "1"}, "hc1"),
            ng.hostCapability(42, {id: "2"}, "hc2"),
            ng.hostCapability(42, {id: "3"}, "hc3")
        ], {max_in_flight: 4}, "join:parallel-host");
        return {values: rs.map((r) => r.value)};
    )JS");

    const auto result = runtime->run(
        JoinTestHarness::kOwner, version,
        ProgramInvocation{json::object(), make_budget(4, 128, 128, 0, 0), "trace-par-host", {}});

    ASSERT_EQ(result.status(), ProgramTerminalStatus::Completed)
        << (result.failure() ? result.failure()->message : "");
    EXPECT_FALSE(barrier->timed_out);
    EXPECT_EQ(barrier->peak, 4U);
    EXPECT_EQ(harness.node_state->count("barrier-timeout"), 0U);
    EXPECT_EQ(result.output(),
              (json{{"values", json::array({"ok:0", "ok:1", "ok:2", "ok:3"})}}));
}

TEST(ProgramJsJoinConcurrencyTest, JavaScriptJoinSpawnedChildrenExecuteInParallelOnMultiThreadPool) {
    for (const bool js_child : {true, false}) {
        if (js_child && !NATIVE_CONTROLS_AVAILABLE) continue;
        SCOPED_TRACE(js_child ? "javascript host-capability children" : "plan-only core children");
        JoinTestHarness harness;
        auto            barrier = std::make_shared<BarrierGroup>(4, std::chrono::milliseconds(3000));
        harness.node_state->reset(barrier);

        auto runtime = harness.make_runtime(4);
        const auto child_version =
            js_child ? harness.admit_js(R"JS(
                           const out = yield ng.hostCapability(42, {id: input.id}, "child:hc");
                           return {value: out.value};
                       )JS",
                                        RunBudget{30000, 1000, 1000, 1, 8, 8, 0, 0, 0})
                     : harness.admit_core_only_child();
        const auto parent_version = harness.admit_js(
            js_child ? R"JS(
                const rs = yield ng.all([
                    ng.await(ng.spawn("c0", {id: "0"}, "s0"), 30000, "a0"),
                    ng.await(ng.spawn("c1", {id: "1"}, "s1"), 30000, "a1"),
                    ng.await(ng.spawn("c2", {id: "2"}, "s2"), 30000, "a2"),
                    ng.await(ng.spawn("c3", {id: "3"}, "s3"), 30000, "a3")
                ], {max_in_flight: 4}, "join:parallel-spawn-js");
                return {values: rs.map((r) => r.value)};
            )JS"
                     : R"JS(
                const rs = yield ng.all([
                    ng.await(ng.spawn("c0", {marker: "barrier:0"}, "s0"), 30000, "a0"),
                    ng.await(ng.spawn("c1", {marker: "barrier:1"}, "s1"), 30000, "a1"),
                    ng.await(ng.spawn("c2", {marker: "barrier:2"}, "s2"), 30000, "a2"),
                    ng.await(ng.spawn("c3", {marker: "barrier:3"}, "s3"), 30000, "a3")
                ], {max_in_flight: 4}, "join:parallel-spawn-core");
                return {values: rs.map((r) => r.channels.value.value)};
            )JS");

        harness.link_children_to(parent_version, {{"c0", child_version},
                                                  {"c1", child_version},
                                                  {"c2", child_version},
                                                  {"c3", child_version}});

        const auto result = runtime->run(
            JoinTestHarness::kOwner, parent_version,
            ProgramInvocation{json::object(), make_budget(8, 256, 256, 1, 4),
                              js_child ? "trace-par-spawn-js" : "trace-par-spawn-core", {}});

        ASSERT_EQ(result.status(), ProgramTerminalStatus::Completed)
            << (result.failure() ? result.failure()->message : "");
        EXPECT_FALSE(barrier->timed_out);
        EXPECT_EQ(barrier->peak, 4U);
        EXPECT_EQ(harness.node_state->count("barrier-timeout"), 0U);
        EXPECT_EQ(result.output(),
                  (json{{"values", json::array({"ok:0", "ok:1", "ok:2", "ok:3"})}}));
    }
}

TEST(ProgramJsJoinConcurrencyTest, JavaScriptJoinNestedResumeAndConcurrentReplayedMembersAreRaceFree) {
    // Nested join pauses for reconciliation beside both a settled sibling nested join and a
    // failed member; resuming on a 4-thread pool replays settled branches concurrently while
    // settling the answered member before the replayed failure ends the join.
    for (int round = 0; round < 3; ++round) {
        JoinTestHarness harness;
        harness.node_state->reset();
        auto runtime = harness.make_runtime(4);
        const auto version = harness.admit_js(R"JS(
            const out = yield ng.all([
                ng.all([
                    ng.callCore("main", {marker: "reconcile:r0"}, "inner:rec"),
                    ng.callCore("main", {marker: "fail-slow:f0"}, "inner:fail")
                ], {max_in_flight: 2}, "inner:0"),
                ng.all([
                    ng.callCore("main", {marker: "fast:a"}, "inner:a"),
                    ng.callCore("main", {marker: "fast:b"}, "inner:b")
                ], {max_in_flight: 2}, "inner:1"),
                ng.all([
                    ng.callCore("main", {marker: "fast:c"}, "inner:c"),
                    ng.callCore("main", {marker: "fast:d"}, "inner:d")
                ], {max_in_flight: 2}, "inner:2")
            ], {max_in_flight: 3, collect: true}, "outer:all");
            return out;
        )JS");

        const auto paused = runtime->run(
            JoinTestHarness::kOwner, version,
            ProgramInvocation{json::object(), make_budget(8, 256, 256, 0, 0),
                              "trace-nested-pause-" + std::to_string(round), {}});
        ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted)
            << (paused.failure() ? paused.failure()->message : "");

        const auto resumed = runtime
                                 ->resume(JoinTestHarness::kOwner, paused.run_id(),
                                          make_resume(paused, "approved",
                                                      "trace-nested-resume-" + std::to_string(round)))
                                 .wait();
        ASSERT_EQ(resumed.status(), ProgramTerminalStatus::Failed)
            << (resumed.failure() ? resumed.failure()->message : "");
        ASSERT_TRUE(resumed.failure().has_value());
        EXPECT_NE(resumed.failure()->message.find("join concurrency failure sentinel:f0"),
                  std::string::npos)
            << resumed.failure()->message;
        EXPECT_EQ(harness.node_state->count("reconcile-settled:r0"), 1U);
        EXPECT_EQ(harness.node_state->count("fail-slow:f0"), 1U);
        EXPECT_EQ(harness.node_state->count("fast:a"), 1U);
        EXPECT_EQ(harness.node_state->count("fast:b"), 1U);
        EXPECT_EQ(harness.node_state->count("fast:c"), 1U);
        EXPECT_EQ(harness.node_state->count("fast:d"), 1U);
    }
}

TEST(ProgramJsJoinConcurrencyTest, JavaScriptJoinRaceFailFastQuorumCancelMidLaunchNeverHangs) {
    JoinTestHarness harness;
    auto            runtime = harness.make_runtime(4);

    const auto race_version = harness.admit_js(R"JS(
        const r = yield ng.race([
            ng.callCore("main", {marker: "fast:0"}, "r0"),
            ng.callCore("main", {marker: "wait:1"}, "r1"),
            ng.callCore("main", {marker: "wait:2"}, "r2"),
            ng.callCore("main", {marker: "wait:3"}, "r3"),
            ng.callCore("main", {marker: "wait:4"}, "r4"),
            ng.callCore("main", {marker: "wait:5"}, "r5"),
            ng.callCore("main", {marker: "wait:6"}, "r6"),
            ng.callCore("main", {marker: "wait:7"}, "r7")
        ], {max_in_flight: 8}, "race:8");
        return r;
    )JS");

    const auto ff_version = harness.admit_js(R"JS(
        const r = yield ng.all([
            ng.callCore("main", {marker: "fail:0"}, "f0"),
            ng.callCore("main", {marker: "wait:1"}, "f1"),
            ng.callCore("main", {marker: "wait:2"}, "f2"),
            ng.callCore("main", {marker: "wait:3"}, "f3"),
            ng.callCore("main", {marker: "wait:4"}, "f4"),
            ng.callCore("main", {marker: "wait:5"}, "f5"),
            ng.callCore("main", {marker: "wait:6"}, "f6"),
            ng.callCore("main", {marker: "wait:7"}, "f7")
        ], {max_in_flight: 8}, "all-ff:8");
        return r;
    )JS");

    const auto quorum_version = harness.admit_js(R"JS(
        const r = yield ng.quorum([
            ng.callCore("main", {marker: "fast:0"}, "q0"),
            ng.callCore("main", {marker: "fast:1"}, "q1"),
            ng.callCore("main", {marker: "wait:2"}, "q2"),
            ng.callCore("main", {marker: "wait:3"}, "q3"),
            ng.callCore("main", {marker: "wait:4"}, "q4"),
            ng.callCore("main", {marker: "wait:5"}, "q5"),
            ng.callCore("main", {marker: "wait:6"}, "q6"),
            ng.callCore("main", {marker: "wait:7"}, "q7")
        ], {required_successes: 2, max_in_flight: 8}, "quorum:2of8");
        return r;
    )JS");

    for (int i = 0; i < 20; ++i) {
        const auto start = std::chrono::steady_clock::now();
        const auto r     = runtime->run(
            JoinTestHarness::kOwner, race_version,
            ProgramInvocation{json::object(), make_budget(8, 256, 256, 0, 0),
                              "trace-race-" + std::to_string(i), {}});
        ASSERT_EQ(r.status(), ProgramTerminalStatus::Completed);
        EXPECT_EQ(r.output().at("value"), json("ok:0"));
        EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));

        const auto f_start = std::chrono::steady_clock::now();
        const auto f       = runtime->run(
            JoinTestHarness::kOwner, ff_version,
            ProgramInvocation{json::object(), make_budget(8, 256, 256, 0, 0),
                              "trace-ff-" + std::to_string(i), {}});
        ASSERT_EQ(f.status(), ProgramTerminalStatus::Failed);
        ASSERT_TRUE(f.failure().has_value());
        EXPECT_NE(f.failure()->message.find("join concurrency failure sentinel:0"), std::string::npos);
        EXPECT_LT(std::chrono::steady_clock::now() - f_start, std::chrono::seconds(5));

        const auto q_start = std::chrono::steady_clock::now();
        const auto q       = runtime->run(
            JoinTestHarness::kOwner, quorum_version,
            ProgramInvocation{json::object(), make_budget(8, 256, 256, 0, 0),
                              "trace-quorum-" + std::to_string(i), {}});
        ASSERT_EQ(q.status(), ProgramTerminalStatus::Completed);
        ASSERT_TRUE(q.output().is_array());
        ASSERT_EQ(q.output().size(), 2U);
        EXPECT_EQ(q.output()[0].at("value"), json("ok:0"));
        EXPECT_EQ(q.output()[1].at("value"), json("ok:1"));
        EXPECT_LT(std::chrono::steady_clock::now() - q_start, std::chrono::seconds(5));
    }

    // Sliding-window cap check: max_in_flight = 2 over 8 trackable members never exceeds 2.
    auto tracker = std::make_shared<ConcurrencyTracker>();
    harness.node_state->reset({}, tracker);
    const auto window_version = harness.admit_js(R"JS(
        const rs = yield ng.all([
            ng.callCore("main", {marker: "track:0"}, "w0"),
            ng.callCore("main", {marker: "track:1"}, "w1"),
            ng.callCore("main", {marker: "track:2"}, "w2"),
            ng.callCore("main", {marker: "track:3"}, "w3"),
            ng.callCore("main", {marker: "track:4"}, "w4"),
            ng.callCore("main", {marker: "track:5"}, "w5"),
            ng.callCore("main", {marker: "track:6"}, "w6"),
            ng.callCore("main", {marker: "track:7"}, "w7")
        ], {max_in_flight: 2}, "window:2of8");
        return {values: rs.map((r) => r.value)};
    )JS");
    const auto windowed = runtime->run(
        JoinTestHarness::kOwner, window_version,
        ProgramInvocation{json::object(), make_budget(8, 256, 256, 0, 0), "trace-window-2of8", {}});
    ASSERT_EQ(windowed.status(), ProgramTerminalStatus::Completed)
        << (windowed.failure() ? windowed.failure()->message : "");
    EXPECT_LE(tracker->peak.load(), 2U);
    EXPECT_EQ(windowed.output(),
              (json{{"values", json::array({"ok:0", "ok:1", "ok:2", "ok:3",
                                            "ok:4", "ok:5", "ok:6", "ok:7"})}}));
}

#endif  // NEOGRAPH_BUILD_THREADS

TEST(ProgramJsJoinConcurrencyTest, JavaScriptJoinOnHostLoopDeterministicSchedules) {
    ScopedSimulatedClock simulated;
    JoinTestHarness      harness;
    HostedRuntime        hosted;
    const neograph::test::ThreadCensus census;
    auto                 runtime = harness.make_runtime(1, hosted.loop.executor());

    const auto pump_idle = [&]() {
        for (int guard = 0; guard < 100000 && hosted.host->step(); ++guard) {}
    };

    const auto run_on_host = [&](const ProgramVersion& version, std::string trace,
                                 std::chrono::milliseconds step_advance = std::chrono::milliseconds(0),
                                 int max_advances = 0) -> ProgramResult {
        bool                         done = false;
        std::exception_ptr           error;
        std::optional<ProgramResult> result;
        hosted.loop.spawn(
            runtime->run_async(JoinTestHarness::kOwner, version,
                               ProgramInvocation{json::object(), make_budget(4, 256, 256, 1, 8),
                                                 std::move(trace), {}}),
            [&](std::exception_ptr e, ProgramResult value) {
                error = e;
                if (!e) result = std::move(value);
                done = true;
            });
        pump_idle();
        for (int i = 0; i < max_advances && !done; ++i) {
            simulated.clock.advance(step_advance);
            pump_idle();
        }
        if (error) std::rethrow_exception(error);
        EXPECT_TRUE(done);
        if (!done || !result) throw std::runtime_error("HostLoop timed out before completion");
        return *result;
    };

    // 1) ng.all, ng.race, ng.quorum sequentially inside one JS run on single-threaded HostLoop.
    const auto modes_version = harness.admit_js(R"JS(
        const all_res = yield ng.all([
            ng.callCore("main", {marker: "fast:a"}, "ha0"),
            ng.callCore("main", {marker: "fast:b"}, "ha1")
        ], {max_in_flight: 2}, "host:all");
        const race_res = yield ng.race([
            ng.callCore("main", {marker: "fast:w"}, "hr0"),
            ng.callCore("main", {marker: "wait:l"}, "hr1")
        ], {max_in_flight: 2}, "host:race");
        const quorum_res = yield ng.quorum([
            ng.callCore("main", {marker: "fast:q0"}, "hq0"),
            ng.callCore("main", {marker: "fail:q1"}, "hq1"),
            ng.callCore("main", {marker: "fast:q2"}, "hq2")
        ], {required_successes: 2, max_in_flight: 3}, "host:quorum");
        return {
            all: all_res.map((r) => r.value),
            race: race_res.value,
            quorum: quorum_res.map((r) => r.value)
        };
    )JS");
    const auto modes_res = run_on_host(modes_version, "trace-host-modes");
    ASSERT_EQ(modes_res.status(), ProgramTerminalStatus::Completed)
        << (modes_res.failure() ? modes_res.failure()->message : "");
    EXPECT_EQ(modes_res.output(),
              (json{{"all", json::array({"ok:a", "ok:b"})},
                    {"race", "ok:w"},
                    {"quorum", json::array({"ok:q0", "ok:q2"})}}));

    // 2) Timed ng.await(ng.spawn) inside ng.all driven deterministically by SimulatedClock.
    const auto child_version = harness.admit_core_only_child();
    const auto timeout_parent = harness.admit_js(R"JS(
        return yield ng.all([
            ng.await(ng.spawn("c0", {marker: "fast:done"}, "hs0"), 5000, "haw0"),
            ng.await(ng.spawn("c1", {marker: "wait:slow"}, "hs1"), 5000, "haw1")
        ], {max_in_flight: 2}, "host:await-timeout");
    )JS");
    harness.link_children_to(timeout_parent, {{"c0", child_version}, {"c1", child_version}});
    const auto timeout_res =
        run_on_host(timeout_parent, "trace-host-timeout", std::chrono::seconds(6), 1);
    ASSERT_EQ(timeout_res.status(), ProgramTerminalStatus::TimedOut);
    ASSERT_TRUE(timeout_res.failure().has_value());
    EXPECT_EQ(timeout_res.failure()->code, "P_AWAIT_TIMEOUT");

    // 3) Paused reconcile + replayed failure on HostLoop: answered member settles before failure ends join.
    harness.node_state->reset();
    const auto reconcile_version = harness.admit_js(R"JS(
        yield ng.all([
            ng.callCore("main", {marker: "reconcile:h0"}, "hrec:0"),
            ng.callCore("main", {marker: "fail-slow:h1"}, "hrec:1")
        ], {max_in_flight: 2}, "host:reconcile");
        return {unreachable: true};
    )JS");
    const auto paused = run_on_host(reconcile_version, "trace-host-reconcile-pause",
                                    std::chrono::milliseconds(50), 20);
    ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted)
        << (paused.failure() ? paused.failure()->message : "");

    bool                         resumed_done = false;
    std::exception_ptr           resumed_error;
    std::optional<ProgramResult> resumed_res;
    hosted.loop.spawn(
        [&]() -> asio::awaitable<ProgramResult> {
            co_return co_await runtime->resume_async(
                JoinTestHarness::kOwner, paused.run_id(),
                make_resume(paused, "ok", "trace-host-reconcile-resume"));
        }(),
        [&](std::exception_ptr e, ProgramResult value) {
            resumed_error = e;
            if (!e) resumed_res = std::move(value);
            resumed_done = true;
        });
    // Advance virtual time in small increments until the 150ms reconcile timer completes.
    for (int step = 0; step < 50 && !resumed_done; ++step) {
        pump_idle();
        if (!resumed_done) simulated.clock.advance(std::chrono::milliseconds(50));
    }
    pump_idle();
    if (resumed_error) std::rethrow_exception(resumed_error);
    ASSERT_TRUE(resumed_done);
    ASSERT_TRUE(resumed_res.has_value());
    EXPECT_EQ(resumed_res->status(), ProgramTerminalStatus::Failed);
    EXPECT_EQ(harness.node_state->count("reconcile-settled:h0"), 1U);
    EXPECT_EQ(harness.node_state->count("fail-slow:h1"), 1U);

    if (census.available()) {
        EXPECT_TRUE(census.started().empty());
    }
}

#endif  // NEOGRAPH_PROGRAM_TESTS_HAVE_QUICKJS

}  // namespace

// Tests that decide review claims about the one-transaction step commit of the
// SQLite checkpoint store and the engine's deferral of a single task's pending
// write. Each test states the behaviour a resumed run must have.

#include "../src/core/loop_handoff.h"
#include "fixtures/manual_executor.h"
#include "fixtures/unique_temp_dir.h"

#include <neograph/async/host_loop.h>
#include <neograph/async/run_sync.h>
#include <neograph/graph/cancel.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/node.h>
#include <neograph/graph/registry.h>
#include <neograph/graph/run_context.h>
#include <neograph/graph/sqlite_checkpoint.h>
#include <neograph/graph/types.h>
#include <neograph/hook_runtime.h>

#include <asio/post.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace neograph;
using namespace neograph::graph;

namespace {

class Recorder {
public:
    void note(const std::string& node) {
        std::lock_guard lock(mutex_);
        ++counts_[node];
    }
    std::size_t count_of(const std::string& node) const {
        std::lock_guard lock(mutex_);
        const auto      it = counts_.find(node);
        return it == counts_.end() ? std::size_t{0} : it->second;
    }
    void reset() {
        std::lock_guard lock(mutex_);
        counts_.clear();
    }

private:
    mutable std::mutex                 mutex_;
    std::map<std::string, std::size_t> counts_;
};

// Appends its label to the "log" channel and counts its executions.
class LabelNode final : public GraphNode {
public:
    LabelNode(std::string name, std::shared_ptr<Recorder> recorder)
        : name_(std::move(name)), recorder_(std::move(recorder)) {}

    asio::awaitable<NodeOutput> run(NodeInput) override {
        recorder_->note(name_);
        NodeOutput out;
        out.writes.push_back(ChannelWrite{"log", json::array({name_})});
        co_return out;
    }
    std::string get_name() const override { return name_; }

private:
    std::string               name_;
    std::shared_ptr<Recorder> recorder_;
};

GraphRegistry make_registry(std::shared_ptr<Recorder> recorder) {
    GraphRegistry registry(GraphRegistry::Fallback::BuiltinsOnly);
    registry.register_type(
        "review.label",
        [recorder](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<LabelNode>(name, recorder);
        },
        json{{"type", "object"}});
    return registry;
}

std::unique_ptr<GraphEngine> build_engine(const json& definition,
                                          std::shared_ptr<CheckpointStore> store,
                                          const GraphRegistry& registry) {
    EngineConfig config;
    config.checkpoint_store = std::move(store);
    config.stderr_notices   = false;
    return GraphEngine::build(definition, std::move(config),
                              EngineResources{{}, registry.snapshot()});
}

json label_node(const std::string& label) {
    return json{{"type", "review.label"}, {"label", label}};
}

json log_channel() {
    return json{{"log", json{{"reducer", "append"}, {"initial", json::array()}}}};
}

// START -> entry -> middle -> exit -> END.
json three_node_chain() {
    return json{
        {"schema_version", 1},
        {"name", "review_chain"},
        {"channels", log_channel()},
        {"nodes",
         json{{"entry", label_node("entry")},
              {"middle", label_node("middle")},
              {"exit", label_node("exit")}}},
        {"edges",
         json::array({json{{"from", "__start__"}, {"to", "entry"}},
                      json{{"from", "entry"}, {"to", "middle"}},
                      json{{"from", "middle"}, {"to", "exit"}},
                      json{{"from", "exit"}, {"to", "__end__"}}})},
    };
}

// The same chain, with a routing condition after "middle" (so that code runs
// between the finished node and the step's commit).
json routed_chain() {
    json def = three_node_chain();
    def["edges"] = json::array({json{{"from", "__start__"}, {"to", "entry"}},
                                json{{"from", "entry"}, {"to", "middle"}},
                                json{{"from", "exit"}, {"to", "__end__"}}});
    def["conditional_edges"] = json::array(
        {json{{"from", "middle"},
              {"condition", "review.route_after_middle"},
              {"routes", json{{"proceed", "exit"}, {"stop", "__end__"}}}}});
    return def;
}

std::string describe(std::exception_ptr error) {
    if (!error) return "none";
    try {
        std::rethrow_exception(error);
    } catch (const std::exception& e) {
        return e.what();
    } catch (...) {
        return "non-standard exception";
    }
}

std::string kind_of(std::exception_ptr error) {
    if (!error) return "none";
    try {
        std::rethrow_exception(error);
    } catch (const CancelledException&) {
        return "cancelled";
    } catch (const CheckpointWriteFenceError&) {
        return "fence";
    } catch (...) {
        return "other";
    }
}

// Pending writes under a checkpoint, as "node" names.
std::vector<std::string> pending_nodes(SqliteCheckpointStore& store, const std::string& thread_id,
                                       const std::string& checkpoint_id) {
    std::vector<std::string> names;
    for (const auto& pw : store.get_writes(thread_id, checkpoint_id)) names.push_back(pw.node_name);
    return names;
}

}  // namespace

// ---------------------------------------------------------------------------
// A run cancelled after the single task of a step finished and before the
// step's commit returned: the finished node must not run again on resume.
// ---------------------------------------------------------------------------

namespace {

struct CancelledRunFacts {
    std::string              run_error;
    std::string              error_kind;  // "cancelled", "fence", "other" or "none"
    bool                     node_result_durable = false;
    std::size_t              middle_runs_in_first_run = 0;
    std::string              latest_node;
    int                      latest_step = -1;
    std::vector<std::string> pending_under_latest;
    std::size_t              middle_runs_on_resume = 0;
    bool                     resumed               = false;
};

// Runs `definition` on a SQLite file through the async entry. `arm` is given the
// run's cancel token and the registry (to install a trigger) and returns the
// stream callback.
using StorePreparer = std::function<void(SqliteCheckpointStore&, const std::shared_ptr<CancelToken>&)>;

template <typename Arm>
CancelledRunFacts run_cancelled_then_resume(const json& definition, const std::string& db_path,
                                            const std::string& thread_id, Arm arm,
                                            StorePreparer prepare_store = {}) {
    CancelledRunFacts facts;
    auto              recorder = std::make_shared<Recorder>();
    auto              registry = make_registry(recorder);
    auto              token    = std::make_shared<CancelToken>();
    GraphStreamCallback cb     = arm(token, registry);
    {
        auto      store  = std::make_shared<SqliteCheckpointStore>(db_path);
        if (prepare_store) prepare_store(*store, token);
        auto      engine = build_engine(definition, store, registry);
        RunConfig cfg;
        cfg.thread_id    = thread_id;
        cfg.cancel_token = token;
        std::exception_ptr error;
        try {
            (void)neograph::async::run_sync(engine->run_stream_async(cfg, cb));
        } catch (...) {
            error = std::current_exception();
        }
        facts.run_error                = describe(error);
        facts.error_kind               = kind_of(error);
        facts.middle_runs_in_first_run = recorder->count_of("middle");
    }
    auto reopened = std::make_shared<SqliteCheckpointStore>(db_path);
    if (const auto latest = reopened->load_latest(thread_id)) {
        facts.latest_node          = latest->current_node;
        facts.latest_step          = latest->step;
        facts.pending_under_latest = pending_nodes(*reopened, thread_id, latest->id);
        // The finished node's result is durable when its step committed, or when it is
        // recorded as a pending write under the checkpoint the run stopped at.
        facts.node_result_durable =
            latest->current_node == "middle" ||
            std::find(facts.pending_under_latest.begin(), facts.pending_under_latest.end(),
                      "middle") != facts.pending_under_latest.end();
    }
    recorder->reset();
    auto resumed_engine = build_engine(definition, reopened, registry);
    try {
        (void)resumed_engine->resume(thread_id);
        facts.resumed = true;
    } catch (...) {
        facts.run_error += " | resume: " + describe(std::current_exception());
    }
    facts.middle_runs_on_resume = recorder->count_of("middle");
    return facts;
}

}  // namespace

TEST(StepCommitReviewCancel, ACancelAtTheEndEventOfTheSingleTaskKeepsTheFinishedNodeForResume) {
    const test_support::UniqueTempDir dir("neograph-review-cancel-end-");
    const auto facts = run_cancelled_then_resume(
        three_node_chain(), dir.file("end_event.sqlite"), "cancel-end-thread",
        [](const std::shared_ptr<CancelToken>& token, GraphRegistry&) -> GraphStreamCallback {
            return [token](const GraphEvent& event) {
                if (event.type == GraphEvent::Type::NODE_END && event.node_name == "middle") {
                    token->cancel();
                }
            };
        });
    SCOPED_TRACE("run: " + facts.run_error + " | latest " + facts.latest_node + " step " +
                 std::to_string(facts.latest_step));
    EXPECT_EQ(facts.middle_runs_in_first_run, 1u);
    EXPECT_TRUE(facts.node_result_durable);
    EXPECT_TRUE(facts.resumed);
    EXPECT_EQ(facts.middle_runs_on_resume, 0u);
}

TEST(StepCommitReviewCancel, ACancelWhileTheStepIsRoutedKeepsTheFinishedNodeForResume) {
    const test_support::UniqueTempDir dir("neograph-review-cancel-route-");
    const auto facts = run_cancelled_then_resume(
        routed_chain(), dir.file("routing.sqlite"), "cancel-route-thread",
        [](const std::shared_ptr<CancelToken>& token, GraphRegistry& registry) -> GraphStreamCallback {
            // The node has finished and been applied; the step's commit has not started.
            registry.register_condition(
                "review.route_after_middle",
                [token](const GraphState&) -> std::string {
                    token->cancel();
                    return "proceed";
                },
                ConditionSpec{{"proceed", "stop"}, false});
            return {};
        });
    SCOPED_TRACE("run: " + facts.run_error + " | latest " + facts.latest_node + " step " +
                 std::to_string(facts.latest_step));
    EXPECT_EQ(facts.middle_runs_in_first_run, 1u);
    EXPECT_TRUE(facts.node_result_durable);
    EXPECT_TRUE(facts.resumed);
    EXPECT_EQ(facts.middle_runs_on_resume, 0u);
}

// The step's commit fails while the run is being cancelled: the cancellation reaches
// the run's coroutine while it waits for the store, then the commit throws. The
// finished node's result must still be recorded for the resume.
TEST(StepCommitReviewCancel, ACancelThatArrivesWhileTheStepCommitFailsKeepsTheFinishedNodeForResume) {
    const test_support::UniqueTempDir dir("neograph-review-cancel-fail-");
    const std::string                 thread_id = "cancel-fail-thread";
    const auto                        facts     = run_cancelled_then_resume(
        three_node_chain(), dir.file("cancel_fail.sqlite"), thread_id,
        [](const std::shared_ptr<CancelToken>&, GraphRegistry&) -> GraphStreamCallback { return {}; },
        [thread_id](SqliteCheckpointStore& store, const std::shared_ptr<CancelToken>& token) {
            // The first write of the thread is step 0's commit. The second is the commit of the
            // middle node's step: the run is cancelled and that commit is refused before it is
            // durable. Later writes are accepted, so the fallback write of the finished node's
            // result can succeed if the engine still makes it.
            auto writes = std::make_shared<std::atomic<std::size_t>>(0);
            store.set_before_write_hook(
                [writes, token, thread_id](const std::string& thread, const CheckpointWriteFence&) {
                    if (thread != thread_id) return;
                    if (writes->fetch_add(1) + 1u == 2u) {
                        token->cancel();
                        throw std::runtime_error("store refused the step commit");
                    }
                });
        });
    SCOPED_TRACE("run: " + facts.run_error + " | latest " + facts.latest_node + " step " +
                 std::to_string(facts.latest_step));
    EXPECT_EQ(facts.middle_runs_in_first_run, 1u);
    EXPECT_TRUE(facts.node_result_durable);
    EXPECT_TRUE(facts.resumed);
    EXPECT_EQ(facts.middle_runs_on_resume, 0u);
}

// ---------------------------------------------------------------------------
// A step whose single task is a stateless subgraph, when the step's commit
// fails and the process then restarts.
// ---------------------------------------------------------------------------

namespace {

// START -> entry -> work (a stateless subgraph of n0..n3) -> exit -> END.
json stateless_subgraph_outer() {
    json inner_nodes = json::object();
    json inner_edges = json::array();
    for (int i = 0; i < 4; ++i) {
        const std::string name = "n" + std::to_string(i);
        inner_nodes[name]      = label_node(name);
        inner_edges.push_back(json{{"from", i == 0 ? "__start__" : "n" + std::to_string(i - 1)},
                                   {"to", name}});
    }
    inner_edges.push_back(json{{"from", "n3"}, {"to", "__end__"}});
    json inner = {{"schema_version", 1},
                  {"name", "review_inner"},
                  {"channels", log_channel()},
                  {"nodes", std::move(inner_nodes)},
                  {"edges", std::move(inner_edges)}};
    return json{
        {"schema_version", 1},
        {"name", "review_outer"},
        {"channels", log_channel()},
        {"nodes",
         json{{"entry", label_node("entry")},
              {"work", json{{"type", "subgraph"},
                            {"definition", std::move(inner)},
                            {"persistence", "stateless"}}},
              {"exit", label_node("exit")}}},
        {"edges",
         json::array({json{{"from", "__start__"}, {"to", "entry"}},
                      json{{"from", "entry"}, {"to", "work"}},
                      json{{"from", "work"}, {"to", "exit"}},
                      json{{"from", "exit"}, {"to", "__end__"}}})},
    };
}

}  // namespace

namespace {

// Runs the stateless-subgraph outer graph on a fresh file with the store refusing every
// write after `limit` committed write transactions, then reports the node the latest
// checkpoint belongs to ("" when none) and whether the subgraph's last node ran.
struct CrashedOuterRun {
    std::string latest_node;
    bool        threw = false;
};

CrashedOuterRun crash_outer_after(const json& outer, const std::string& db_path,
                                  const std::string& thread_id, std::uint64_t limit,
                                  const GraphRegistry& registry) {
    CrashedOuterRun crashed;
    {
        auto store = std::make_shared<SqliteCheckpointStore>(db_path);
        test_access::SqliteCheckpointStoreTestAccess::stop_after_committed_transactions(*store, limit);
        RunConfig cfg;
        cfg.thread_id = thread_id;
        try {
            (void)build_engine(outer, store, registry)->run(cfg);
        } catch (const std::exception&) {
            crashed.threw = true;
        }
    }
    SqliteCheckpointStore reopened(db_path);
    if (const auto latest = reopened.load_latest(thread_id)) crashed.latest_node = latest->current_node;
    return crashed;
}

}  // namespace

// The window between the end of the subgraph node and the commit of its step: the node's
// result must already be on disk, so a restart replays it instead of running the
// subgraph again (a stateless subgraph cannot be entered by a resumed run).
TEST(StepCommitReviewStateless, AStatelessSubgraphStepIsRecordedBeforeItsCommitSoARestartReplaysIt) {
    const test_support::UniqueTempDir dir("neograph-review-stateless-");
    const std::string                 thread_id = "stateless-thread";
    auto                              recorder  = std::make_shared<Recorder>();
    const auto                        registry  = make_registry(recorder);
    const json                        outer     = stateless_subgraph_outer();

    // Which write is the commit of the subgraph's step is read off the store, not assumed:
    // it is the first write whose allowance leaves a checkpoint of "work" behind.
    std::uint64_t commit_limit = 0;
    for (std::uint64_t limit = 1; limit <= 16 && commit_limit == 0; ++limit) {
        const auto crashed = crash_outer_after(
            outer, dir.file("probe_" + std::to_string(limit) + ".sqlite"),
            "probe-" + std::to_string(limit), limit, registry);
        if (crashed.latest_node == "work") commit_limit = limit;
    }
    ASSERT_GE(commit_limit, 2u) << "no allowance of writes ever committed the subgraph's step";

    // The process dies at the commit: every earlier write of the run is durable, the commit is not.
    recorder->reset();
    const std::string db_path  = dir.file("window.sqlite");
    const auto        crashed  = crash_outer_after(outer, db_path, thread_id, commit_limit - 1, registry);
    EXPECT_TRUE(crashed.threw);
    EXPECT_EQ(crashed.latest_node, "entry");
    EXPECT_EQ(recorder->count_of("n3"), 1u) << "the subgraph ran to its end once";

    // A restart: a fresh store object on the same file and a fresh engine.
    recorder->reset();
    auto reopened = std::make_shared<SqliteCheckpointStore>(db_path);
    const auto latest = reopened->load_latest(thread_id);
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(pending_nodes(*reopened, thread_id, latest->id), (std::vector<std::string>{"work"}));

    auto        engine = build_engine(outer, reopened, registry);
    RunResult   resumed;
    std::string error;
    try {
        resumed = engine->resume(thread_id);
    } catch (...) {
        error = describe(std::current_exception());
    }
    EXPECT_EQ(error, "");
    EXPECT_EQ(recorder->count_of("n0"), 0u) << "the subgraph's recorded result is replayed";
    EXPECT_EQ(recorder->count_of("exit"), 1u) << "the run goes on after the subgraph";
    EXPECT_FALSE(resumed.interrupted);
}

// An ordinary single-task step is still recorded by its commit alone.
TEST(StepCommitReviewStateless, AnOrdinarySingleTaskStepStillCommitsInOneWriteTransaction) {
    const test_support::UniqueTempDir dir("neograph-review-ordinary-");
    auto                              recorder = std::make_shared<Recorder>();
    const auto                        registry = make_registry(recorder);
    auto store = std::make_shared<SqliteCheckpointStore>(dir.file("ordinary.sqlite"));
    RunConfig cfg;
    cfg.thread_id = "ordinary-thread";
    (void)build_engine(three_node_chain(), store, registry)->run(cfg);
    // Three steps, one write transaction each.
    EXPECT_EQ(test_access::SqliteCheckpointStoreTestAccess::committed_write_transactions(*store), 3u);
}

// Not part of the claim: where a stateless subgraph step runs in a run that was
// resumed from a pause earlier in the graph, with no crash and no failed commit.
TEST(StepCommitReviewStateless, DISABLED_AStatelessSubgraphStepAfterAPauseRunsOnResume) {
    const test_support::UniqueTempDir dir("neograph-review-stateless-pause-");
    auto                              recorder = std::make_shared<Recorder>();
    const auto                        registry = make_registry(recorder);
    json                              outer    = stateless_subgraph_outer();
    outer["interrupt_after"]                   = json::array({"entry"});

    auto      store = std::make_shared<SqliteCheckpointStore>(dir.file("pause.sqlite"));
    auto      engine = build_engine(outer, store, registry);
    RunConfig cfg;
    cfg.thread_id = "stateless-pause-thread";
    ASSERT_TRUE(engine->run(cfg).interrupted);
    EXPECT_EQ(recorder->count_of("n0"), 0u);

    std::string error;
    RunResult   resumed;
    try {
        resumed = engine->resume(cfg.thread_id);
    } catch (...) {
        error = describe(std::current_exception());
    }
    EXPECT_EQ(error, "");
    EXPECT_FALSE(resumed.interrupted);
    EXPECT_EQ(recorder->count_of("n3"), 1u);
}

// ---------------------------------------------------------------------------
// A store that does not override commit_step: the calls it receives.
// ---------------------------------------------------------------------------

namespace {

struct CallLog {
    std::mutex               mutex;
    std::vector<std::string> ops;
    void add(std::string op) {
        std::lock_guard lock(mutex);
        ops.push_back(std::move(op));
    }
    std::vector<std::string> snapshot() {
        std::lock_guard lock(mutex);
        return ops;
    }
    std::size_t count_prefix(const std::string& prefix) {
        std::lock_guard lock(mutex);
        std::size_t     n = 0;
        for (const auto& op : ops)
            if (op.rfind(prefix, 0) == 0) ++n;
        return n;
    }
};

// Forwards to the in-memory store, records its calls, overrides no commit_step.
class RecordingStore final : public InMemoryCheckpointStore {
public:
    explicit RecordingStore(std::shared_ptr<CallLog> log) : log_(std::move(log)) {}
    using InMemoryCheckpointStore::clear_writes;
    using InMemoryCheckpointStore::put_writes;
    using InMemoryCheckpointStore::save;

    void save(const Checkpoint& cp) override {
        log_->add("save:step" + std::to_string(cp.step) + ":" + to_string(cp.interrupt_phase));
        InMemoryCheckpointStore::save(cp);
    }
    void save(const Checkpoint& cp, const CheckpointWriteFence& fence) override {
        log_->add("save:step" + std::to_string(cp.step) + ":" + to_string(cp.interrupt_phase));
        InMemoryCheckpointStore::save(cp, fence);
    }
    void put_writes(const std::string& thread_id, const std::string& parent,
                    const PendingWrite& write) override {
        log_->add("put_writes:" + write.node_name);
        InMemoryCheckpointStore::put_writes(thread_id, parent, write);
    }
    void put_writes(const std::string& thread_id, const std::string& parent,
                    const PendingWrite& write, const CheckpointWriteFence& fence) override {
        log_->add("put_writes:" + write.node_name);
        InMemoryCheckpointStore::put_writes(thread_id, parent, write, fence);
    }
    void clear_writes(const std::string& thread_id, const std::string& parent) override {
        log_->add("clear_writes");
        InMemoryCheckpointStore::clear_writes(thread_id, parent);
    }
    void clear_writes(const std::string& thread_id, const std::string& parent,
                      const CheckpointWriteFence& fence) override {
        log_->add("clear_writes");
        InMemoryCheckpointStore::clear_writes(thread_id, parent, fence);
    }

private:
    std::shared_ptr<CallLog> log_;
};

class AuditTool final : public Tool {
public:
    ChatTool    get_definition() const override { return {"review-audit", "", json::object()}; }
    std::string get_name() const override { return "review-audit"; }
    std::string execute(const json&) override { return "ok"; }
};

std::shared_ptr<::neograph::HookRuntime> make_publication_hook(
    AuditTool& tool, std::function<void(const json&)> on_event) {
    HookTargetResolver resolver = [&tool](std::string_view target)
        -> std::optional<HookTargetContract> {
        if (target != "review-audit") return std::nullopt;
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    auto registry = std::make_shared<HookRegistry>(resolver, std::set<std::string>{"capture"});
    HookDefinitionData definition;
    definition.priority              = 1;
    definition.phase                 = HookPhase::CheckpointPublished;
    definition.target_id             = "review-audit";
    definition.required_capabilities = {"audit"};
    definition.effect                = ToolEffectClass::ReadOnly;
    definition.input_mapper          = {HookInputMapperKind::HostMapper, {}, json(), "capture"};
    registry->admit(HookDefinition::create(std::move(definition)));
    auto adapter = std::make_shared<NativeHookExecutionAdapter>(
        resolver, std::make_shared<ToolExecutionController>(),
        [on_event](std::string_view, const RuntimeEvent& event) {
            on_event(event.data());
            return json::object();
        },
        std::set<std::string>{"capture"});
    return std::make_shared<::neograph::HookRuntime>(std::make_shared<MandatoryHookRunner>(
        std::make_shared<InMemoryHookJournal>(), std::move(registry), std::move(adapter)));
}

json two_node_chain(bool pause_after_first) {
    json def = {
        {"schema_version", 1},
        {"name", "review_two"},
        {"channels", log_channel()},
        {"nodes", json{{"first", label_node("first")}, {"second", label_node("second")}}},
        {"edges",
         json::array({json{{"from", "__start__"}, {"to", "first"}},
                      json{{"from", "first"}, {"to", "second"}},
                      json{{"from", "second"}, {"to", "__end__"}}})},
    };
    if (pause_after_first) def["interrupt_after"] = json::array({"first"});
    return def;
}

}  // namespace

TEST(StepCommitReviewDefaultStore, APauseAfterANodeClearsTheParentsWritesThroughTheStoresOwnCall) {
    auto log      = std::make_shared<CallLog>();
    auto store    = std::make_shared<RecordingStore>(log);
    auto recorder = std::make_shared<Recorder>();
    const auto registry = make_registry(recorder);
    // entry -> middle (paused after) -> exit
    json def = three_node_chain();
    def["interrupt_after"] = json::array({"middle"});
    auto      engine = build_engine(def, store, registry);
    RunConfig cfg;
    cfg.thread_id = "default-store-pause";
    const auto paused = engine->run(cfg);
    ASSERT_TRUE(paused.interrupted);
    std::string joined;
    for (const auto& op : log->snapshot()) joined += op + " ";
    SCOPED_TRACE("calls: " + joined);
    // The recorded facts: a pause used to save the checkpoint and nothing else; it now
    // also clears the parent's pending writes. The test pins what this tree does.
    EXPECT_EQ(log->count_prefix("clear_writes"), 1u);
    // The whole sequence a store without commit_step sees: step 0 is saved (no parent, nothing to
    // clear), the paused node's result is recorded, the paused step is saved, and its parent's
    // writes are cleared. On the previous commit the last call did not exist.
    const auto completed = std::string(to_string(CheckpointPhase::Completed));
    const auto after     = std::string(to_string(CheckpointPhase::After));
    EXPECT_EQ(log->snapshot(),
              (std::vector<std::string>{"save:step0:" + completed, "put_writes:middle",
                                        "save:step1:" + after, "clear_writes"}));
}

TEST(StepCommitReviewDefaultStore, ACompletedStepClearsTheParentsWritesBeforeThePublicationHook) {
    auto log      = std::make_shared<CallLog>();
    auto store    = std::make_shared<RecordingStore>(log);
    auto recorder = std::make_shared<Recorder>();
    const auto registry = make_registry(recorder);
    AuditTool  tool;
    auto       hook_runtime = make_publication_hook(tool, [log](const json& data) {
        log->add("hook:step" + std::to_string(data.at("checkpoint_step").get<int>()));
    });
    EngineConfig config;
    config.checkpoint_store = store;
    config.hook_runtime     = hook_runtime;
    config.stderr_notices   = false;
    auto engine = GraphEngine::build(two_node_chain(false), std::move(config),
                                     EngineResources{{}, registry.snapshot()});
    RunConfig cfg;
    cfg.thread_id = "default-store-order";
    RunMetadata meta;
    meta.owner_scope = "review-scope";
    meta.run_id      = "review-run";
    meta.trace_id    = "review-trace";
    ASSERT_FALSE(neograph::async::run_sync(engine->run_async(cfg, meta)).interrupted);
    const auto ops = log->snapshot();
    std::string joined;
    for (const auto& op : ops) joined += op + " ";
    SCOPED_TRACE("calls: " + joined);
    // Step 1 (second node): save, then the clear of the parent's writes, then the hook.
    // The previous order was save, hook, clear.
    const auto position = [&](const std::string& op) -> std::ptrdiff_t {
        for (std::size_t i = 0; i < ops.size(); ++i)
            if (ops[i] == op) return static_cast<std::ptrdiff_t>(i);
        return -1;
    };
    const auto save1 = position("save:step1:" + std::string(to_string(CheckpointPhase::Completed)));
    const auto hook1 = position("hook:step1");
    ASSERT_GE(save1, 0);
    ASSERT_GE(hook1, 0);
    std::ptrdiff_t clear_after_save1 = -1;
    for (std::size_t i = static_cast<std::size_t>(save1); i < ops.size(); ++i)
        if (ops[i] == "clear_writes") { clear_after_save1 = static_cast<std::ptrdiff_t>(i); break; }
    ASSERT_GE(clear_after_save1, 0);
    EXPECT_LT(save1, clear_after_save1);
    EXPECT_LT(clear_after_save1, hook1);
}

// ---------------------------------------------------------------------------
// The order of the log after a recovery, at every crash point of a run.
// ---------------------------------------------------------------------------

namespace {

// A node that fans out `count` sends to the "review.worker" node.
class SenderNode final : public GraphNode {
public:
    SenderNode(std::string name, int count, std::shared_ptr<Recorder> recorder)
        : name_(std::move(name)), count_(count), recorder_(std::move(recorder)) {}
    asio::awaitable<NodeOutput> run(NodeInput) override {
        recorder_->note(name_);
        NodeOutput out;
        out.writes.push_back(ChannelWrite{"log", json::array({name_})});
        for (int i = 0; i < count_; ++i) {
            out.sends.push_back(Send{"worker", json{{"item", "send_" + std::to_string(i)}}});
        }
        co_return out;
    }
    std::string get_name() const override { return name_; }

private:
    std::string               name_;
    int                       count_;
    std::shared_ptr<Recorder> recorder_;
};

class WorkerNode final : public GraphNode {
public:
    WorkerNode(std::string name, std::shared_ptr<Recorder> recorder)
        : name_(std::move(name)), recorder_(std::move(recorder)) {}
    asio::awaitable<NodeOutput> run(NodeInput in) override {
        const auto item = in.state.get("item").get<std::string>();
        recorder_->note(item);
        NodeOutput out;
        out.writes.push_back(ChannelWrite{"log", json::array({item})});
        co_return out;
    }
    std::string get_name() const override { return name_; }

private:
    std::string               name_;
    std::shared_ptr<Recorder> recorder_;
};

GraphRegistry make_order_registry(std::shared_ptr<Recorder> recorder) {
    GraphRegistry registry = make_registry(recorder);
    registry.register_type(
        "review.sender",
        [recorder](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<SenderNode>(name, 3, recorder);
        },
        json{{"type", "object"}});
    registry.register_type(
        "review.worker",
        [recorder](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<WorkerNode>(name, recorder);
        },
        json{{"type", "object"}});
    return registry;
}

// START -> entry -> sender (three sends to worker) -> exit -> END.
json send_graph() {
    return json{
        {"schema_version", 1},
        {"name", "review_sends"},
        {"channels",
         json{{"log", json{{"reducer", "append"}, {"initial", json::array()}}},
              {"item", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
        {"nodes",
         json{{"entry", label_node("entry")},
              {"sender", json{{"type", "review.sender"}}},
              {"worker", json{{"type", "review.worker"}}},
              {"exit", label_node("exit")}}},
        {"edges",
         json::array({json{{"from", "__start__"}, {"to", "entry"}},
                      json{{"from", "entry"}, {"to", "sender"}},
                      json{{"from", "sender"}, {"to", "exit"}},
                      json{{"from", "exit"}, {"to", "__end__"}}})},
    };
}

std::vector<std::string> log_in_order(const json& output) {
    std::vector<std::string> entries;
    for (const auto& item : output.at("channels").at("log").at("value"))
        entries.push_back(item.get<std::string>());
    return entries;
}

// Crashes a run after `limit` committed write transactions, reopens the file, recovers to
// the end and returns the log in the order the channel holds it.
std::vector<std::string> recovered_log(const json& definition, const std::string& db_path,
                                       const std::string& thread_id, std::uint64_t limit) {
    auto recorder = std::make_shared<Recorder>();
    auto registry = make_order_registry(recorder);
    {
        auto store = std::make_shared<SqliteCheckpointStore>(db_path);
        test_access::SqliteCheckpointStoreTestAccess::stop_after_committed_transactions(*store, limit);
        RunConfig cfg;
        cfg.thread_id = thread_id;
        try {
            (void)build_engine(definition, store, registry)->run(cfg);
        } catch (const std::exception&) {
        }
    }
    auto      reopened = std::make_shared<SqliteCheckpointStore>(db_path);
    auto      engine   = build_engine(definition, reopened, registry);
    RunResult res;
    if (!reopened->load_latest(thread_id).has_value()) {
        RunConfig cfg;
        cfg.thread_id = thread_id;
        res           = engine->run(cfg);
    } else {
        res = engine->resume(thread_id);
    }
    return log_in_order(res.output);
}

}  // namespace

TEST(StepCommitReviewOrder, ARecoveredRunKeepsTheLogOrderOfAnUninterruptedRunAtEveryCrashPoint) {
    const test_support::UniqueTempDir dir("neograph-review-order-");
    const std::vector<std::pair<std::string, json>> workloads = {
        {"chain", three_node_chain()},
        {"sends", send_graph()},
    };
    for (const auto& [name, definition] : workloads) {
        SCOPED_TRACE("workload " + name);
        // The uninterrupted run: its log and the number of write transactions it takes.
        std::vector<std::string> reference;
        std::uint64_t            transactions = 0;
        {
            auto recorder = std::make_shared<Recorder>();
            auto registry = make_order_registry(recorder);
            auto store    = std::make_shared<SqliteCheckpointStore>(dir.file(name + "_ref.sqlite"));
            RunConfig cfg;
            cfg.thread_id = name + "-ref";
            reference = log_in_order(build_engine(definition, store, registry)->run(cfg).output);
            transactions =
                test_access::SqliteCheckpointStoreTestAccess::committed_write_transactions(*store);
        }
        ASSERT_GE(reference.size(), 3u);
        ASSERT_GE(transactions, 3u);
        for (std::uint64_t limit = 0; limit < transactions; ++limit) {
            SCOPED_TRACE("crash after " + std::to_string(limit) + " committed write transactions");
            const auto recovered = recovered_log(
                definition, dir.file(name + "_" + std::to_string(limit) + ".sqlite"),
                name + "-" + std::to_string(limit), limit);
            EXPECT_EQ(recovered, reference);
        }
    }
}

// ---------------------------------------------------------------------------
// The failure branch of a step: what the caller sees while the node's result is recorded.
// ---------------------------------------------------------------------------

namespace {

// Cancels the run, then yields once so that the cancellation reaches the run's coroutine
// before the node returns: the step's commit is then refused at once by the cancellation.
class CancelThenYieldNode final : public GraphNode {
public:
    CancelThenYieldNode(std::string name, std::shared_ptr<CancelToken> token,
                        std::shared_ptr<Recorder> recorder)
        : name_(std::move(name)), token_(std::move(token)), recorder_(std::move(recorder)) {}
    asio::awaitable<NodeOutput> run(NodeInput) override {
        recorder_->note(name_);
        token_->cancel();
        co_await asio::post(co_await asio::this_coro::executor, asio::use_awaitable);
        NodeOutput out;
        out.writes.push_back(ChannelWrite{"log", json::array({name_})});
        co_return out;
    }
    std::string get_name() const override { return name_; }

private:
    std::string                name_;
    std::shared_ptr<CancelToken> token_;
    std::shared_ptr<Recorder>  recorder_;
};

}  // namespace

TEST(StepCommitReviewCancel, ARunCancelledByItsNodeReportsTheCancellationAndKeepsTheNodeForResume) {
    const test_support::UniqueTempDir dir("neograph-review-cancel-node-");
    json definition = three_node_chain();
    definition["nodes"]["middle"] = json{{"type", "review.cancelling"}};
    const auto facts = run_cancelled_then_resume(
        definition, dir.file("cancel_node.sqlite"), "cancel-node-thread",
        [](const std::shared_ptr<CancelToken>& token, GraphRegistry& registry) -> GraphStreamCallback {
            registry.register_type(
                "review.cancelling",
                [token](const std::string& name, const json&, const NodeContext&) {
                    return std::make_unique<CancelThenYieldNode>(name, token,
                                                                 std::make_shared<Recorder>());
                },
                json{{"type", "object"}});
            return {};
        });
    SCOPED_TRACE("run: " + facts.run_error);
    // The caller still sees the cancellation as the run's failure ...
    EXPECT_EQ(facts.error_kind, "cancelled");
    // ... and the node that already ran is not run again by the resume: its result is durable.
    EXPECT_TRUE(facts.node_result_durable);
    EXPECT_TRUE(facts.resumed);
}

TEST(StepCommitReviewCancel, AFenceRefusalOfTheRecordingWriteIsStillTheFenceErrorOfACancelledRun) {
    const test_support::UniqueTempDir dir("neograph-review-cancel-fence-");
    const std::string                 db_path   = dir.file("fence.sqlite");
    const std::string                 thread_id = "cancel-fence-thread";
    const std::string                 owner     = "scope-review-fence";
    const std::string                 run_id    = "run-review-fence";
    auto                              recorder  = std::make_shared<Recorder>();
    const auto                        registry  = make_registry(recorder);

    auto inner = std::make_shared<SqliteCheckpointStore>(db_path);
    auto other = std::make_shared<SqliteCheckpointStore>(db_path);
    ASSERT_EQ(other->raise_fence(owner, run_id, 1), 1u);
    auto fenced = std::make_shared<FencedCheckpointStore>(inner, CheckpointWriteFence{owner, run_id, 1});
    auto token  = std::make_shared<CancelToken>();

    // Write 1 is step 0's commit. Write 2 is the commit of the middle node's step: the run is
    // cancelled and the commit is refused. Write 3 is the write that records the finished
    // node's result: a newer run has raised the fence by then, so that write is stale.
    auto writes = std::make_shared<std::atomic<std::size_t>>(0);
    inner->set_before_write_hook(
        [writes, token, other, owner, run_id, thread_id](const std::string& thread,
                                                        const CheckpointWriteFence&) {
            if (thread != thread_id) return;
            const auto n = writes->fetch_add(1) + 1u;
            if (n == 2u) {
                token->cancel();
                throw std::runtime_error("store refused the step commit");
            }
            if (n == 3u) (void)other->raise_fence(owner, run_id, 2);
        });
    auto      engine = build_engine(three_node_chain(), fenced, registry);
    RunConfig cfg;
    cfg.thread_id    = thread_id;
    cfg.cancel_token = token;
    std::exception_ptr error;
    try {
        (void)neograph::async::run_sync(engine->run_stream_async(cfg, {}));
    } catch (...) {
        error = std::current_exception();
    }
    SCOPED_TRACE("run: " + describe(error));
    EXPECT_EQ(kind_of(error), "fence");
}

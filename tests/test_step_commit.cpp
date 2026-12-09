// Tests for SQLite checkpoint store transaction counting, crash-boundary
// enumeration, and step-commit recovery behaviour.

#include "fixtures/unique_temp_dir.h"

#include <neograph/async/run_sync.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/node.h>
#include <neograph/graph/registry.h>
#include <neograph/graph/run_context.h>
#include <neograph/graph/sqlite_checkpoint.h>
#include <neograph/graph/types.h>
#include <neograph/hook_runtime.h>
#include <neograph/tenant.h>
#include <neograph/provider_outcome_codec.h>

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace neograph;
using namespace neograph::graph;

namespace {

using StoreTestAccess = test_access::SqliteCheckpointStoreTestAccess;
using test_access::SqliteCommitQueueTestHooks;
using test_access::SqliteQueuedWriteKind;

struct StepStructure {
    std::size_t ready_tasks       = 0;
    std::size_t emitted_sends     = 0;
    std::size_t retry_attempts    = 0;
    bool        has_parent        = false;
    bool        pauses_after_node = false;
};

bool step_writes_anchor(const StepStructure& step) {
    return !step.has_parent &&
           (step.ready_tasks > std::size_t{1} || step.emitted_sends > std::size_t{0});
}

// The pending writes a step records: one per task attempt and Send, unless it is a single unretried task.
std::size_t step_pending_writes(const StepStructure& step) {
    const bool single_unretried_task =
        step.ready_tasks == std::size_t{1} &&
        step.emitted_sends == std::size_t{0} &&
        step.retry_attempts == std::size_t{0};
    const bool has_write_parent = step.has_parent || step_writes_anchor(step);
    return (has_write_parent && !single_unretried_task)
               ? (step.retry_attempts + step.ready_tasks + step.emitted_sends)
               : std::size_t{0};
}

std::size_t expected_step_commits(const StepStructure& step) {
    const std::size_t anchor_commits   = step_writes_anchor(step) ? std::size_t{1} : std::size_t{0};
    const std::size_t pending_write_commits = step_pending_writes(step);
    const std::size_t checkpoint_and_clear_commits = std::size_t{1};
    return anchor_commits + pending_write_commits + checkpoint_and_clear_commits;
}

// The same step when its pending writes reach the store's commit queue together: they commit in
// `write_batches` transactions instead of one each.
std::size_t expected_queued_step_commits(const StepStructure& step, std::size_t write_batches) {
    const std::size_t anchor_commits = step_writes_anchor(step) ? std::size_t{1} : std::size_t{0};
    const std::size_t pending_write_commits =
        step_pending_writes(step) > std::size_t{0} ? write_batches : std::size_t{0};
    const std::size_t checkpoint_and_clear_commits = std::size_t{1};
    return anchor_commits + pending_write_commits + checkpoint_and_clear_commits;
}

Checkpoint make_test_checkpoint(const std::string& thread_id, int step, int value,
                                std::string parent_id = {}) {
    Checkpoint cp;
    cp.id              = Checkpoint::generate_id();
    cp.thread_id       = thread_id;
    cp.parent_id       = std::move(parent_id);
    cp.current_node    = "node_" + std::to_string(step);
    cp.next_nodes      = {"__end__"};
    cp.interrupt_phase = CheckpointPhase::Completed;
    cp.step            = step;
    cp.timestamp       = static_cast<std::int64_t>(step) * 100 + 1;
    cp.channel_values  = json{
        {"channels", json{{"value", json{{"value", value}, {"version", step + 1}}}}},
        {"global_version", static_cast<std::uint64_t>(step + 1)}};
    return cp;
}

PendingWrite make_test_pending_write(const std::string& task_id, const std::string& node_name,
                                     int step, int value) {
    PendingWrite pw;
    pw.task_id   = task_id;
    pw.task_path = task_id;
    pw.node_name = node_name;
    pw.writes    = json::array({json{{"channel", "log"}, {"value", json::array({value})}}});
    pw.command   = nullptr;
    pw.sends     = json::array();
    pw.step      = step;
    pw.timestamp = static_cast<std::int64_t>(step) * 100 + 2;
    return pw;
}

std::size_t expected_store_step_commits_merged(std::size_t pending_write_count) {
    return pending_write_count + std::size_t{1};
}

Checkpoint make_multi_channel_checkpoint(const std::string& thread_id,
                                         int                step,
                                         int                alpha_val,
                                         int                beta_val,
                                         std::string        parent_id = {}) {
    Checkpoint cp;
    cp.id              = Checkpoint::generate_id();
    cp.thread_id       = thread_id;
    cp.parent_id       = std::move(parent_id);
    cp.current_node    = "node_" + std::to_string(step);
    cp.next_nodes      = {"__end__"};
    cp.interrupt_phase = CheckpointPhase::Completed;
    cp.step            = step;
    cp.timestamp       = static_cast<std::int64_t>(step) * 100 + 1;
    const auto ver     = static_cast<std::uint64_t>(step + 1);
    cp.channel_values  = json{
        {"channels",
         json{
             {"alpha", json{{"value", alpha_val}, {"version", ver}}},
             {"beta", json{{"value", beta_val}, {"version", ver}}},
         }},
        {"global_version", ver},
    };
    return cp;
}

Checkpoint make_managed_budget_test_checkpoint(const ManagedBudgetLeaseScope& scope,
                                             int                            step,
                                             int                            alpha_val,
                                             int                            beta_val,
                                             std::string                    parent_id = {}) {
    Checkpoint cp = make_multi_channel_checkpoint(
        scope.thread_id, step, alpha_val, beta_val, std::move(parent_id));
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

struct RecordedStoreCall {
    std::string          op;
    std::string          thread_id;
    std::string          checkpoint_id;
    std::string          parent_id;
    CheckpointWriteFence fence;
    bool                 has_lease = false;
};

class CountingCheckpointStore final : public CheckpointStore {
public:
    explicit CountingCheckpointStore(bool supports_fence) : supports_fence_(supports_fence) {}

    bool supports_write_fence() const override { return supports_fence_; }

    void save(const Checkpoint& cp) override {
        record("save", cp.thread_id, cp.id, "", {}, false);
    }
    void save(const Checkpoint& cp, const CheckpointWriteFence& fence) override {
        const auto resolved = resolve_store_write_fence(supports_fence_, fence);
        if (!resolved.active()) {
            save(cp);
            return;
        }
        record("save_fenced", cp.thread_id, cp.id, "", resolved, false);
    }
    asio::awaitable<void> save_async(const Checkpoint& cp) override {
        record("save_async", cp.thread_id, cp.id, "", {}, false);
        co_return;
    }
    asio::awaitable<void> save_async(const Checkpoint& cp, CheckpointWriteFence fence) override {
        const auto resolved = resolve_store_write_fence(supports_fence_, fence);
        if (!resolved.active()) {
            co_await save_async(cp);
            co_return;
        }
        record("save_async_fenced", cp.thread_id, cp.id, "", resolved, false);
    }

    std::optional<Checkpoint> load_latest(const std::string&) override { return std::nullopt; }
    std::optional<Checkpoint> load_by_id(const std::string&) override { return std::nullopt; }
    std::vector<Checkpoint>   list(const std::string&, int) override { return {}; }
    void                      delete_thread(const std::string&) override {}

    bool requires_managed_budget(const std::string&) override { return false; }
    asio::awaitable<bool> requires_managed_budget_async(std::string) override { co_return false; }

    void put_writes(const std::string&  thread_id,
                    const std::string&  parent_checkpoint_id,
                    const PendingWrite&) override {
        record("put_writes", thread_id, "", parent_checkpoint_id, {}, false);
    }
    void put_writes(const std::string&          thread_id,
                    const std::string&          parent_checkpoint_id,
                    const PendingWrite&         write,
                    const CheckpointWriteFence& fence) override {
        const auto resolved = resolve_store_write_fence(supports_fence_, fence);
        if (!resolved.active()) {
            put_writes(thread_id, parent_checkpoint_id, write);
            return;
        }
        record("put_writes_fenced", thread_id, "", parent_checkpoint_id, resolved, false);
    }
    asio::awaitable<void> put_writes_async(const std::string&  thread_id,
                                           const std::string&  parent_checkpoint_id,
                                           const PendingWrite&) override {
        record("put_writes_async", thread_id, "", parent_checkpoint_id, {}, false);
        co_return;
    }
    asio::awaitable<void> put_writes_async(const std::string&   thread_id,
                                           const std::string&   parent_checkpoint_id,
                                           const PendingWrite&  write,
                                           CheckpointWriteFence fence) override {
        const auto resolved = resolve_store_write_fence(supports_fence_, fence);
        if (!resolved.active()) {
            co_await put_writes_async(thread_id, parent_checkpoint_id, write);
            co_return;
        }
        record("put_writes_async_fenced", thread_id, "", parent_checkpoint_id, resolved, false);
    }
    std::vector<PendingWrite> get_writes(const std::string&, const std::string&) override {
        return {};
    }

    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id) override {
        record("clear_writes", thread_id, "", parent_checkpoint_id, {}, false);
    }
    void clear_writes(const std::string&          thread_id,
                      const std::string&          parent_checkpoint_id,
                      const CheckpointWriteFence& fence) override {
        const auto resolved = resolve_store_write_fence(supports_fence_, fence);
        if (!resolved.active()) {
            clear_writes(thread_id, parent_checkpoint_id);
            return;
        }
        record("clear_writes_fenced", thread_id, "", parent_checkpoint_id, resolved, false);
    }
    asio::awaitable<void> clear_writes_async(const std::string& thread_id,
                                             const std::string& parent_checkpoint_id) override {
        record("clear_writes_async", thread_id, "", parent_checkpoint_id, {}, false);
        co_return;
    }
    asio::awaitable<void> clear_writes_async(const std::string&   thread_id,
                                             const std::string&   parent_checkpoint_id,
                                             CheckpointWriteFence fence) override {
        const auto resolved = resolve_store_write_fence(supports_fence_, fence);
        if (!resolved.active()) {
            co_await clear_writes_async(thread_id, parent_checkpoint_id);
            co_return;
        }
        record("clear_writes_async_fenced", thread_id, "", parent_checkpoint_id, resolved, false);
    }

    void publish_managed_budget_checkpoint(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
                                           const Checkpoint& checkpoint) override {
        record("publish_managed_budget", checkpoint.thread_id, checkpoint.id, "", {},
               static_cast<bool>(lease));
    }
    void publish_managed_budget_checkpoint(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
                                           const Checkpoint&           checkpoint,
                                           const CheckpointWriteFence& fence) override {
        const auto resolved = resolve_store_write_fence(supports_fence_, fence);
        if (!resolved.active()) {
            publish_managed_budget_checkpoint(lease, checkpoint);
            return;
        }
        record("publish_managed_budget_fenced", checkpoint.thread_id, checkpoint.id, "", resolved,
               static_cast<bool>(lease));
    }
    asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint) override {
        record("publish_managed_budget_async", checkpoint.thread_id, checkpoint.id, "", {},
               static_cast<bool>(lease));
        co_return;
    }
    asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease,
        Checkpoint                               checkpoint,
        CheckpointWriteFence                     fence) override {
        const auto resolved = resolve_store_write_fence(supports_fence_, fence);
        if (!resolved.active()) {
            co_await publish_managed_budget_checkpoint_async(
                std::move(lease), std::move(checkpoint));
            co_return;
        }
        record("publish_managed_budget_async_fenced", checkpoint.thread_id, checkpoint.id, "",
               resolved, static_cast<bool>(lease));
    }

    std::vector<RecordedStoreCall> take_calls() {
        std::lock_guard lock(mutex_);
        auto            out = std::move(calls_);
        calls_.clear();
        return out;
    }

private:
    void record(std::string          op,
                std::string          thread_id,
                std::string          checkpoint_id,
                std::string          parent_id,
                CheckpointWriteFence fence,
                bool                 has_lease) {
        std::lock_guard lock(mutex_);
        calls_.push_back(RecordedStoreCall{
            std::move(op),
            std::move(thread_id),
            std::move(checkpoint_id),
            std::move(parent_id),
            std::move(fence),
            has_lease,
        });
    }

    bool                           supports_fence_ = false;
    std::mutex                     mutex_;
    std::vector<RecordedStoreCall> calls_;
};

std::string query_managed_budget_head_checkpoint_id(const std::string& db_path,
                                                    const std::string& thread_id) {
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        throw std::runtime_error("failed to open sqlite db for managed budget inspection");
    }
    std::string head_cp;
    sqlite3_stmt* stmt = nullptr;
    const char*   sql =
        "SELECT json_extract(head_json, '$.head_checkpoint_id') "
        "FROM neograph_checkpoint_managed_budget_heads WHERE thread_id = ?1";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, thread_id.c_str(), static_cast<int>(thread_id.size()),
                          SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_text(stmt, 0) != nullptr) {
            head_cp = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return head_cp;
}

class RunRecorder {
public:
    void set_store_for_step_sampling(const SqliteCheckpointStore* store) {
        std::lock_guard lock(mutex_);
        sampled_store_ = store;
        step_entry_commits_.clear();
        counts_.clear();
    }

    void record_invocation(int step, const std::string& node_name) {
        std::function<void(int, const std::string&)> hook;
        {
            std::lock_guard lock(mutex_);
            if (sampled_store_ != nullptr && !step_entry_commits_.count(step)) {
                step_entry_commits_[step] =
                    StoreTestAccess::committed_write_transactions(*sampled_store_);
            }
            ++counts_[node_name];
            hook = invocation_hook_;
        }
        if (hook) hook(step, node_name);
    }

    // Runs, outside the recorder's lock, at the start of every node invocation.
    void set_invocation_hook(std::function<void(int, const std::string&)> hook) {
        std::lock_guard lock(mutex_);
        invocation_hook_ = std::move(hook);
    }

    std::size_t count_of(const std::string& node_name) const {
        std::lock_guard lock(mutex_);
        const auto      it = counts_.find(node_name);
        return it == counts_.end() ? std::size_t{0} : it->second;
    }

    std::map<std::string, std::size_t> snapshot_counts() const {
        std::lock_guard lock(mutex_);
        return counts_;
    }

    std::optional<std::uint64_t> step_entry_commits(int step) const {
        std::lock_guard lock(mutex_);
        const auto      it = step_entry_commits_.find(step);
        if (it == step_entry_commits_.end()) return std::nullopt;
        return it->second;
    }

    void reset_counts() {
        std::lock_guard lock(mutex_);
        counts_.clear();
        step_entry_commits_.clear();
    }

private:
    mutable std::mutex                 mutex_;
    std::function<void(int, const std::string&)> invocation_hook_;
    const SqliteCheckpointStore*       sampled_store_ = nullptr;
    std::map<int, std::uint64_t>       step_entry_commits_;
    std::map<std::string, std::size_t> counts_;
};

class StepAppendNode final : public GraphNode {
public:
    StepAppendNode(std::string name, json config, std::shared_ptr<RunRecorder> recorder)
        : name_(std::move(name)), config_(std::move(config)), recorder_(std::move(recorder)) {}

    asio::awaitable<NodeOutput> run(NodeInput in) override {
        recorder_->record_invocation(in.ctx.step, name_);
        NodeOutput out;
        if (config_.value("flaky", false)) {
            const std::string expected_attempt0 =
                "s" + std::to_string(in.ctx.step) + ":" + name_;
            if (make_tool_execution_context(in.ctx).effect_task_id == expected_attempt0) {
                throw std::runtime_error("transient failure on attempt 0 for " + name_);
            }
        }
        if (config_.value("ask_resume", false)) {
            if (!in.ctx.resume_value) {
                throw NodeInterrupt("approval requested", json{{"node", name_}});
            }
            out.writes.push_back(
                ChannelWrite{"log", json::array({name_ + ":" + in.ctx.resume_value->dump()})});
        } else if (config_.contains("label")) {
            out.writes.push_back(
                ChannelWrite{"log", json::array({config_.at("label").get<std::string>()})});
        }
        if (config_.contains("loop_until")) {
            const int next = in.state.get("counter").get<int>() + 1;
            Command   cmd;
            cmd.updates   = {ChannelWrite{"counter", next}};
            cmd.goto_node = (next < config_.at("loop_until").get<int>())
                                ? name_
                                : config_.at("done_goto").get<std::string>();
            out.command   = std::move(cmd);
        }
        const int send_count = config_.value("send_count", 0);
        for (int i = 0; i < send_count; ++i) {
            out.sends.push_back(Send{"worker", json{{"item", "send_" + std::to_string(i)}}});
        }
        co_return out;
    }

    std::string get_name() const override { return name_; }

private:
    std::string                  name_;
    json                         config_;
    std::shared_ptr<RunRecorder> recorder_;
};

class SendItemWorkerNode final : public GraphNode {
public:
    SendItemWorkerNode(std::string name, std::shared_ptr<RunRecorder> recorder)
        : name_(std::move(name)), recorder_(std::move(recorder)) {}

    asio::awaitable<NodeOutput> run(NodeInput in) override {
        const auto item = in.state.get("item").get<std::string>();
        recorder_->record_invocation(in.ctx.step, item);
        NodeOutput out;
        out.writes.push_back(ChannelWrite{"log", json::array({item})});
        co_return out;
    }

    std::string get_name() const override { return name_; }

private:
    std::string                  name_;
    std::shared_ptr<RunRecorder> recorder_;
};

GraphRegistry make_step_commit_registry(std::shared_ptr<RunRecorder> recorder) {
    GraphRegistry registry(GraphRegistry::Fallback::BuiltinsOnly);
    registry.register_type(
        "step_commit.node",
        [recorder](const std::string& name, const json& config, const NodeContext&) {
            return std::make_unique<StepAppendNode>(name, config, recorder);
        },
        json{{"type", "object"}});
    registry.register_type(
        "step_commit.worker",
        [recorder](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<SendItemWorkerNode>(name, recorder);
        },
        json{{"type", "object"}});
    return registry;
}

std::unique_ptr<GraphEngine> build_test_engine(
    const json& definition,
    std::shared_ptr<CheckpointStore> store,
    const GraphRegistry& registry,
    std::shared_ptr<::neograph::HookRuntime> hook_runtime = {}) {
    EngineConfig config;
    config.checkpoint_store = std::move(store);
    config.hook_runtime     = std::move(hook_runtime);
    config.stderr_notices   = false;
    if (definition.contains("nodes") && definition["nodes"].contains("middle") &&
        definition["nodes"]["middle"].value("flaky", false)) {
        config.node_retry_policies["middle"] = RetryPolicy{1, 0, 1.0f, 0, 0.0f};
    }
    return GraphEngine::build(definition, std::move(config), EngineResources{{}, registry.snapshot()});
}

json make_chain_graph(std::size_t length, bool pause_middle = false, bool flaky_middle = false) {
    json nodes = json::object();
    json edges = json::array();
    std::vector<std::string> names;
    if (length == 2) {
        names = {"entry", "exit"};
    } else if (length == 3) {
        names = {"entry", "middle", "exit"};
    } else {
        for (std::size_t i = 0; i < length; ++i) {
            names.push_back("n" + std::to_string(i));
        }
    }
    for (std::size_t i = 0; i < names.size(); ++i) {
        json node_cfg = json{{"type", "step_commit.node"}, {"label", names[i]}};
        if (flaky_middle && names[i] == "middle") {
            node_cfg["flaky"] = true;
        }
        nodes[names[i]] = std::move(node_cfg);
    }
    edges.push_back(json{{"from", "__start__"}, {"to", names.front()}});
    for (std::size_t i = 0; i + 1 < names.size(); ++i) {
        edges.push_back(json{{"from", names[i]}, {"to", names[i + 1]}});
    }
    edges.push_back(json{{"from", names.back()}, {"to", "__end__"}});

    json def = {
        {"schema_version", 1},
        {"name", "step_commit_chain"},
        {"channels", json{{"log", json{{"reducer", "append"}, {"initial", json::array()}}}}},
        {"nodes", std::move(nodes)},
        {"edges", std::move(edges)},
    };
    if (pause_middle) {
        def["interrupt_after"] = json::array({"middle"});
    }
    return def;
}

json make_parallel_graph(std::size_t fanout, bool with_entry_step) {
    json nodes = json::object();
    json edges = json::array();
    json wait_for = json::array();
    for (std::size_t i = 0; i < fanout; ++i) {
        const std::string branch = "branch_" + std::to_string(i);
        nodes[branch] = json{{"type", "step_commit.node"}, {"label", branch}};
        wait_for.push_back(branch);
        edges.push_back(json{{"from", with_entry_step ? "entry" : "__start__"}, {"to", branch}});
        edges.push_back(json{{"from", branch}, {"to", "exit"}});
    }
    if (with_entry_step) {
        nodes["entry"] = json{{"type", "step_commit.node"}, {"label", "entry"}};
        edges.push_back(json{{"from", "__start__"}, {"to", "entry"}});
    }
    nodes["exit"] = json{
        {"type", "step_commit.node"},
        {"label", "exit"},
        {"barrier", json{{"wait_for", wait_for}}},
    };
    edges.push_back(json{{"from", "exit"}, {"to", "__end__"}});
    return json{
        {"schema_version", 1},
        {"name", "step_commit_parallel"},
        {"channels", json{{"log", json{{"reducer", "append"}, {"initial", json::array()}}}}},
        {"nodes", std::move(nodes)},
        {"edges", std::move(edges)},
    };
}

json make_send_graph(std::size_t send_count, bool with_entry_step) {
    json nodes = json::object();
    json edges = json::array();
    if (with_entry_step) {
        nodes["entry"] = json{{"type", "step_commit.node"}, {"label", "entry"}};
        edges.push_back(json{{"from", "__start__"}, {"to", "entry"}});
        edges.push_back(json{{"from", "entry"}, {"to", "sender"}});
    } else {
        edges.push_back(json{{"from", "__start__"}, {"to", "sender"}});
    }
    nodes["sender"] = json{
        {"type", "step_commit.node"},
        {"label", "sender"},
        {"send_count", static_cast<int>(send_count)},
    };
    nodes["worker"] = json{{"type", "step_commit.worker"}};
    nodes["exit"]   = json{{"type", "step_commit.node"}, {"label", "exit"}};
    edges.push_back(json{{"from", "sender"}, {"to", "exit"}});
    edges.push_back(json{{"from", "exit"}, {"to", "__end__"}});
    return json{
        {"schema_version", 1},
        {"name", "step_commit_sends"},
        {"channels",
         json{{"log", json{{"reducer", "append"}, {"initial", json::array()}}},
              {"item", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
        {"nodes", std::move(nodes)},
        {"edges", std::move(edges)},
    };
}

std::vector<std::string> sorted_log_entries(const json& output) {
    std::vector<std::string> entries;
    for (const auto& item : output.at("channels").at("log").at("value")) {
        entries.push_back(item.get<std::string>());
    }
    std::sort(entries.begin(), entries.end());
    return entries;
}

std::vector<std::string> raw_log_entries(const json& output) {
    std::vector<std::string> entries;
    for (const auto& item : output.at("channels").at("log").at("value")) {
        entries.push_back(item.get<std::string>());
    }
    return entries;
}

bool is_retry_marker_task(std::string_view task_id) {
    return task_id.find("#a") != std::string_view::npos;
}

std::string task_invocation_key(const PendingWrite& pw) {
    if (pw.node_name == "worker") {
        // Send task_id is "s<step>:send[i]:worker:<hash>"; recover item from writes when available.
        if (pw.writes.is_array() && !pw.writes.empty() && pw.writes[0].contains("value") &&
            pw.writes[0]["value"].is_array() && !pw.writes[0]["value"].empty() &&
            pw.writes[0]["value"][0].is_string()) {
            return pw.writes[0]["value"][0].get<std::string>();
        }
    }
    return pw.node_name;
}

std::set<std::string> expected_keys_for_step(const std::string& workload_name, int step,
                                             std::size_t parallel_or_sends) {
    if (workload_name == "chain" || workload_name == "pause_after" || workload_name == "retry") {
        if (step == 0) return {"entry"};
        if (step == 1) return {"middle"};
        if (step == 2) return {"exit"};
    } else if (workload_name == "parallel") {
        if (step == 0) return {"entry"};
        if (step == 1) {
            std::set<std::string> out;
            for (std::size_t i = 0; i < parallel_or_sends; ++i) {
                out.insert("branch_" + std::to_string(i));
            }
            return out;
        }
        if (step == 2) return {"exit"};
    } else if (workload_name == "sends") {
        if (step == 0) return {"entry"};
        if (step == 1) {
            std::set<std::string> out{"sender"};
            for (std::size_t i = 0; i < parallel_or_sends; ++i) {
                out.insert("send_" + std::to_string(i));
            }
            return out;
        }
        if (step == 2) return {"exit"};
    }
    return {};
}

RunResult drive_to_completion(GraphEngine& engine, const std::string& thread_id) {
    RunConfig cfg;
    cfg.thread_id = thread_id;
    RunResult res = engine.run(cfg);
    while (res.interrupted) {
        res = engine.resume(thread_id);
    }
    return res;
}

RunResult recover_to_completion(GraphEngine& engine, SqliteCheckpointStore& store,
                                const std::string& thread_id) {
    RunResult res;
    if (!store.load_latest(thread_id).has_value()) {
        RunConfig cfg;
        cfg.thread_id = thread_id;
        res           = engine.run(cfg);
    } else {
        res = engine.resume(thread_id);
    }
    while (res.interrupted) {
        res = engine.resume(thread_id);
    }
    return res;
}

// ── The commit queue option of the SQLite store ──────────────────────

// Every wait below is for an event; one that does not come within this bound is a failure.
constexpr auto kQueueEventBound = std::chrono::seconds(60);
// The busy timeout the other constructors use.
constexpr auto kQueueBusyTimeout = std::chrono::seconds(5);

SqliteCheckpointStore::CommitQueueOptions roomy_queue_caps() {
    SqliteCheckpointStore::CommitQueueOptions caps;
    caps.max_batch_members = 64;
    caps.max_batch_bytes   = std::size_t{1} << 24;
    return caps;
}

std::shared_ptr<SqliteCheckpointStore> open_store_with_queue(
    const std::string& path,
    SqliteCheckpointStore::CommitQueueOptions caps = roomy_queue_caps(),
    SqliteCheckpointStore::WriteGuard guard = {}) {
    return std::make_shared<SqliteCheckpointStore>(path, kQueueBusyTimeout, std::move(guard),
                                                   SqliteCheckpointStore::RaiseGuard{}, caps);
}

class QueueEvents {
public:
    void note() {
        {
            std::lock_guard lock(mutex_);
            ++count_;
        }
        changed_.notify_all();
    }
    std::size_t count() const {
        std::lock_guard lock(mutex_);
        return count_;
    }
    bool wait_for(std::size_t at_least) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, kQueueEventBound, [&] { return count_ >= at_least; });
    }

private:
    mutable std::mutex      mutex_;
    std::condition_variable changed_;
    std::size_t             count_ = 0;
};

// The commits of step 1 of a run, sampled at the first invocations of steps 1 and 2.
std::uint64_t step_one_commits(const RunRecorder& recorder) {
    const auto s1 = recorder.step_entry_commits(1);
    const auto s2 = recorder.step_entry_commits(2);
    EXPECT_TRUE(s1.has_value());
    EXPECT_TRUE(s2.has_value());
    return (s1 && s2) ? *s2 - *s1 : std::uint64_t{0};
}

} // namespace

TEST(StepCommitStoreAccess, CountsCommittedWriteTransactionsPerInstanceAndExcludesRollbacks) {
    const test_support::UniqueTempDir dir("neograph-step-commit-counter-");
    const std::string               db_path = dir.file("counter.sqlite");

    bool            allow_guard_writes = true;
    SqliteCheckpointStore first(
        db_path, std::chrono::seconds(5),
        [&](sqlite3*, const std::string&) {
            if (!allow_guard_writes) {
                throw std::runtime_error("guard rejected write");
            }
        });
    SqliteCheckpointStore second(db_path);

    EXPECT_EQ(StoreTestAccess::committed_write_transactions(first), 0u);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(second), 0u);

    const auto cp0 = make_test_checkpoint("t-counter", 0, 10);
    first.save(cp0);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(first), 1u);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(second), 0u);

    first.put_writes("t-counter", cp0.id, make_test_pending_write("s1:n1", "n1", 1, 11));
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(first), 2u);

    const auto cp1 = make_test_checkpoint("t-counter", 1, 20, cp0.id);
    first.save(cp1);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(first), 3u);

    first.clear_writes("t-counter", cp0.id);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(first), 4u);

    EXPECT_EQ(first.raise_fence("scope-a", "run-a", 2), 2u);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(first), 5u);

    // Read operations do not advance the committed write transaction counter.
    EXPECT_TRUE(first.load_latest("t-counter").has_value());
    EXPECT_TRUE(first.load_by_id(cp1.id).has_value());
    EXPECT_EQ(first.list("t-counter").size(), 2u);
    EXPECT_TRUE(first.get_writes("t-counter", cp0.id).empty());
    EXPECT_EQ(first.load_fence("scope-a", "run-a"), 2u);
    EXPECT_EQ(first.blob_count(), 2u);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(first), 5u);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(second), 0u);

    // WriteGuard failure rolls back without incrementing committed count.
    allow_guard_writes = false;
    EXPECT_THROW(first.save(make_test_checkpoint("t-counter", 2, 30, cp1.id)), std::runtime_error);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(first), 5u);
    allow_guard_writes = true;

    // Stale fence refusal rolls back without incrementing committed count.
    EXPECT_THROW(first.save(make_test_checkpoint("t-counter", 2, 30, cp1.id),
                            CheckpointWriteFence{"scope-a", "run-a", 1}),
                 CheckpointWriteFenceError);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(first), 5u);

    // Fault injection at transaction boundary refuses write and leaves count unchanged.
    StoreTestAccess::stop_after_committed_transactions(first, 5u);
    EXPECT_THROW(first.put_writes("t-counter", cp1.id, make_test_pending_write("s2:n2", "n2", 2, 22)),
                 std::runtime_error);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(first), 5u);
    EXPECT_TRUE(first.get_writes("t-counter", cp1.id).empty());
    StoreTestAccess::clear_fault(first);

    // Fault injection at statement boundary rolls back the uncommitted transaction.
    const auto stmts_before = StoreTestAccess::executed_write_statements(first);
    StoreTestAccess::stop_after_write_statements(first, stmts_before + 1u);
    EXPECT_THROW(first.save(make_test_checkpoint("t-counter", 2, 40, cp1.id)), std::runtime_error);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(first), 5u);
    EXPECT_EQ(first.load_latest("t-counter")->id, cp1.id);
    StoreTestAccess::clear_fault(first);

    first.delete_thread("t-counter");
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(first), 6u);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(second), 0u);
}

TEST(StepCommitWorkloadCounts, CommitsPerStepMatchStepStructureAcrossWorkloads) {
    // The stores without their commit queue, whose transactions per step follow the step's structure alone (with
    // the queue, the default, branch writes that meet share a transaction: StepCommitCommitQueue).
    const test_support::UniqueTempDir dir("neograph-step-commit-counts-");
    auto                              recorder = std::make_shared<RunRecorder>();
    const auto                        registry = make_step_commit_registry(recorder);

    // 1. Single-task chains of length 2 and 4.
    for (const std::size_t chain_len : {std::size_t{2}, std::size_t{4}}) {
        SCOPED_TRACE("chain_" + std::to_string(chain_len));
        auto store = std::make_shared<SqliteCheckpointStore>(
            dir.file("chain_" + std::to_string(chain_len) + ".sqlite"), SqliteCheckpointStore::CommitQueueOptions::off());
        recorder->set_store_for_step_sampling(store.get());
        auto engine = build_test_engine(make_chain_graph(chain_len), store, registry);

        RunConfig cfg;
        cfg.thread_id   = "thread-chain-" + std::to_string(chain_len);
        const auto res  = engine->run(cfg);
        ASSERT_FALSE(res.interrupted);

        const auto end_commits = StoreTestAccess::committed_write_transactions(*store);
        std::size_t expected_total = 0;
        for (std::size_t s = 0; s < chain_len; ++s) {
            const StepStructure structure{1, 0, 0, s > 0, false};
            const auto          expected = expected_step_commits(structure);
            expected_total += expected;

            const auto start_c = (s == 0) ? std::uint64_t{0} : recorder->step_entry_commits(static_cast<int>(s));
            const auto next_c  = (s + 1 < chain_len)
                                     ? recorder->step_entry_commits(static_cast<int>(s + 1))
                                     : std::optional<std::uint64_t>(end_commits);
            ASSERT_TRUE(start_c.has_value());
            ASSERT_TRUE(next_c.has_value());
            EXPECT_EQ(*next_c - *start_c, expected) << "step=" << s;
        }
        EXPECT_EQ(end_commits, expected_total);
    }

    // 2. Parallel fan-out: steady-state K in {2, 4} and fresh step-0 K = 3.
    for (const std::size_t k : {std::size_t{2}, std::size_t{4}}) {
        SCOPED_TRACE("steady_parallel_" + std::to_string(k));
        auto store = std::make_shared<SqliteCheckpointStore>(
            dir.file("steady_parallel_" + std::to_string(k) + ".sqlite"), SqliteCheckpointStore::CommitQueueOptions::off());
        recorder->set_store_for_step_sampling(store.get());
        auto engine = build_test_engine(make_parallel_graph(k, true), store, registry);

        RunConfig cfg;
        cfg.thread_id = "thread-steady-parallel-" + std::to_string(k);
        ASSERT_FALSE(engine->run(cfg).interrupted);

        const auto end_commits = StoreTestAccess::committed_write_transactions(*store);
        const auto s1_entry    = recorder->step_entry_commits(1);
        const auto s2_entry    = recorder->step_entry_commits(2);
        ASSERT_TRUE(s1_entry.has_value());
        ASSERT_TRUE(s2_entry.has_value());
        EXPECT_EQ(*s1_entry, expected_step_commits(StepStructure{1, 0, 0, false, false}));
        EXPECT_EQ(*s2_entry - *s1_entry,
                  expected_step_commits(StepStructure{k, 0, 0, true, false}));
        EXPECT_EQ(end_commits - *s2_entry,
                  expected_step_commits(StepStructure{1, 0, 0, true, false}));
    }
    {
        constexpr std::size_t k = 3;
        auto store = std::make_shared<SqliteCheckpointStore>(dir.file("fresh_parallel_3.sqlite"), SqliteCheckpointStore::CommitQueueOptions::off());
        recorder->set_store_for_step_sampling(store.get());
        auto engine = build_test_engine(make_parallel_graph(k, false), store, registry);

        RunConfig cfg;
        cfg.thread_id = "thread-fresh-parallel-3";
        ASSERT_FALSE(engine->run(cfg).interrupted);

        const auto end_commits = StoreTestAccess::committed_write_transactions(*store);
        const auto s1_entry    = recorder->step_entry_commits(1);
        ASSERT_TRUE(s1_entry.has_value());
        EXPECT_EQ(*s1_entry, expected_step_commits(StepStructure{k, 0, 0, false, false}));
        EXPECT_EQ(end_commits - *s1_entry,
                  expected_step_commits(StepStructure{1, 0, 0, true, false}));
    }

    // 3. Dynamic Sends: steady-state K in {2, 3} and fresh step-0 K = 3.
    for (const std::size_t k : {std::size_t{2}, std::size_t{3}}) {
        SCOPED_TRACE("steady_sends_" + std::to_string(k));
        auto store = std::make_shared<SqliteCheckpointStore>(
            dir.file("steady_sends_" + std::to_string(k) + ".sqlite"), SqliteCheckpointStore::CommitQueueOptions::off());
        recorder->set_store_for_step_sampling(store.get());
        auto engine = build_test_engine(make_send_graph(k, true), store, registry);

        RunConfig cfg;
        cfg.thread_id = "thread-steady-sends-" + std::to_string(k);
        ASSERT_FALSE(engine->run(cfg).interrupted);

        const auto end_commits = StoreTestAccess::committed_write_transactions(*store);
        const auto s1_entry    = recorder->step_entry_commits(1);
        const auto s2_entry    = recorder->step_entry_commits(2);
        ASSERT_TRUE(s1_entry.has_value());
        ASSERT_TRUE(s2_entry.has_value());
        EXPECT_EQ(*s1_entry, expected_step_commits(StepStructure{1, 0, 0, false, false}));
        EXPECT_EQ(*s2_entry - *s1_entry,
                  expected_step_commits(StepStructure{1, k, 0, true, false}));
        EXPECT_EQ(end_commits - *s2_entry,
                  expected_step_commits(StepStructure{1, 0, 0, true, false}));
    }
    {
        constexpr std::size_t k = 3;
        auto store = std::make_shared<SqliteCheckpointStore>(dir.file("fresh_sends_3.sqlite"), SqliteCheckpointStore::CommitQueueOptions::off());
        recorder->set_store_for_step_sampling(store.get());
        auto engine = build_test_engine(make_send_graph(k, false), store, registry);

        RunConfig cfg;
        cfg.thread_id = "thread-fresh-sends-3";
        ASSERT_FALSE(engine->run(cfg).interrupted);

        const auto end_commits = StoreTestAccess::committed_write_transactions(*store);
        const auto s1_entry    = recorder->step_entry_commits(1);
        ASSERT_TRUE(s1_entry.has_value());
        EXPECT_EQ(*s1_entry, expected_step_commits(StepStructure{1, k, 0, false, false}));
        EXPECT_EQ(end_commits - *s1_entry,
                  expected_step_commits(StepStructure{1, 0, 0, true, false}));
    }

    // 4. Steady-state single task with 1 retry.
    {
        auto store = std::make_shared<SqliteCheckpointStore>(dir.file("retry.sqlite"), SqliteCheckpointStore::CommitQueueOptions::off());
        recorder->set_store_for_step_sampling(store.get());
        auto engine = build_test_engine(make_chain_graph(3, false, true), store, registry);

        RunConfig cfg;
        cfg.thread_id = "thread-retry";
        ASSERT_FALSE(engine->run(cfg).interrupted);

        const auto end_commits = StoreTestAccess::committed_write_transactions(*store);
        const auto s1_entry    = recorder->step_entry_commits(1);
        const auto s2_entry    = recorder->step_entry_commits(2);
        ASSERT_TRUE(s1_entry.has_value());
        ASSERT_TRUE(s2_entry.has_value());
        EXPECT_EQ(*s1_entry, expected_step_commits(StepStructure{1, 0, 0, false, false}));
        EXPECT_EQ(*s2_entry - *s1_entry,
                  expected_step_commits(StepStructure{1, 0, 1, true, false}));
        EXPECT_EQ(end_commits - *s2_entry,
                  expected_step_commits(StepStructure{1, 0, 0, true, false}));
    }

    // 5. Steady-state single task pausing on interrupt_after, followed by resume.
    {
        auto store = std::make_shared<SqliteCheckpointStore>(dir.file("pause_after.sqlite"), SqliteCheckpointStore::CommitQueueOptions::off());
        recorder->set_store_for_step_sampling(store.get());
        auto engine = build_test_engine(make_chain_graph(3, true, false), store, registry);

        RunConfig cfg;
        cfg.thread_id = "thread-pause-after";
        const auto paused = engine->run(cfg);
        ASSERT_TRUE(paused.interrupted);
        const auto pause_commits = StoreTestAccess::committed_write_transactions(*store);
        const auto s1_entry      = recorder->step_entry_commits(1);
        ASSERT_TRUE(s1_entry.has_value());
        EXPECT_EQ(*s1_entry, expected_step_commits(StepStructure{1, 0, 0, false, false}));
        EXPECT_EQ(pause_commits - *s1_entry,
                  expected_step_commits(StepStructure{1, 0, 0, true, true}));
        for (const auto& cp : store->list(cfg.thread_id)) {
            EXPECT_TRUE(store->get_writes(cfg.thread_id, cp.id).empty());
        }

        const auto resumed = engine->resume(cfg.thread_id);
        ASSERT_FALSE(resumed.interrupted);
        const auto resume_commits = StoreTestAccess::committed_write_transactions(*store) - pause_commits;
        EXPECT_EQ(resume_commits,
                  expected_step_commits(StepStructure{1, 0, 0, true, false}));
    }
}

TEST(StepCommitSteadyStateBoundaries, CrashBeforeFirstCommitLeavesParentOnlyAndRerunsNode) {
    const test_support::UniqueTempDir dir("neograph-step-commit-b01-");
    const std::string               db_path   = dir.file("b01.sqlite");
    const std::string               thread_id = "t-b01";
    const json                      graph     = make_chain_graph(3);
    auto                            recorder  = std::make_shared<RunRecorder>();
    const auto                      registry  = make_step_commit_registry(recorder);

    RunResult reference;
    {
        auto ref_store  = std::make_shared<SqliteCheckpointStore>(dir.file("ref.sqlite"));
        auto ref_engine = build_test_engine(graph, ref_store, registry);
        reference       = drive_to_completion(*ref_engine, "ref");
        recorder->reset_counts();
    }

    const std::uint64_t step0_commits =
        expected_step_commits(StepStructure{1, 0, 0, false, false});
    {
        auto store = std::make_shared<SqliteCheckpointStore>(db_path);
        StoreTestAccess::stop_after_committed_transactions(*store, step0_commits);
        auto engine = build_test_engine(graph, store, registry);
        RunConfig cfg;
        cfg.thread_id = thread_id;
        EXPECT_THROW((void)engine->run(cfg), std::runtime_error);
        EXPECT_EQ(recorder->count_of("entry"), 1u);
        EXPECT_EQ(recorder->count_of("middle"), 1u);
        EXPECT_EQ(recorder->count_of("exit"), 0u);
    }

    recorder->reset_counts();
    auto reopened_store = std::make_shared<SqliteCheckpointStore>(db_path);
    const auto latest   = reopened_store->load_latest(thread_id);
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->step, 0);
    EXPECT_EQ(latest->current_node, "entry");
    EXPECT_TRUE(reopened_store->get_writes(thread_id, latest->id).empty());

    auto reopened_engine = build_test_engine(graph, reopened_store, registry);
    const auto resumed   = reopened_engine->resume(thread_id);
    EXPECT_FALSE(resumed.interrupted);
    EXPECT_EQ(recorder->count_of("entry"), 0u);
    EXPECT_EQ(recorder->count_of("middle"), 1u);
    EXPECT_EQ(recorder->count_of("exit"), 1u);
    EXPECT_EQ(raw_log_entries(resumed.output), raw_log_entries(reference.output));
    for (const auto& cp : reopened_store->list(thread_id)) {
        EXPECT_TRUE(reopened_store->get_writes(thread_id, cp.id).empty());
    }
}

TEST(StepCommitSteadyStateBoundaries,
     CrashAfterFirstMultiTaskPendingWriteReplaysCompletedSiblingOrSender) {
    const test_support::UniqueTempDir dir("neograph-step-commit-b12-");
    auto                              recorder = std::make_shared<RunRecorder>();
    const auto                        registry = make_step_commit_registry(recorder);

    // 1. Two-task parallel step: crashing after 1 committed pending write replays that sibling.
    {
        const std::string db_path   = dir.file("parallel_b12.sqlite");
        const std::string thread_id = "t-parallel-b12";
        const json        graph     = make_parallel_graph(2, true);

        RunResult reference;
        {
            auto ref_store  = std::make_shared<SqliteCheckpointStore>(dir.file("parallel_ref.sqlite"));
            auto ref_engine = build_test_engine(graph, ref_store, registry);
            reference       = drive_to_completion(*ref_engine, "ref-parallel");
            recorder->reset_counts();
        }

        const std::uint64_t after_first_pending =
            expected_step_commits(StepStructure{1, 0, 0, false, false}) + 1u;
        {
            // Without the commit queue, each branch's pending write commits in a transaction of its own, which the
            // boundary counts (with the queue, the default, branch writes that meet share a transaction).
            auto store = std::make_shared<SqliteCheckpointStore>(db_path, SqliteCheckpointStore::CommitQueueOptions::off());
            StoreTestAccess::stop_after_committed_transactions(*store, after_first_pending);
            auto engine = build_test_engine(graph, store, registry);
            RunConfig cfg;
            cfg.thread_id = thread_id;
            EXPECT_THROW((void)engine->run(cfg), std::runtime_error);
        }

        recorder->reset_counts();
        auto reopened_store = std::make_shared<SqliteCheckpointStore>(db_path);
        const auto latest   = reopened_store->load_latest(thread_id);
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->step, 0);
        EXPECT_EQ(latest->current_node, "entry");
        const auto pending = reopened_store->get_writes(thread_id, latest->id);
        ASSERT_EQ(pending.size(), 1u);
        const std::string replayed_node = pending[0].node_name;
        EXPECT_TRUE(replayed_node == "branch_0" || replayed_node == "branch_1");
        const std::string unfinished_node =
            (replayed_node == "branch_0") ? "branch_1" : "branch_0";

        auto reopened_engine = build_test_engine(graph, reopened_store, registry);
        const auto resumed   = reopened_engine->resume(thread_id);
        EXPECT_FALSE(resumed.interrupted);
        EXPECT_EQ(recorder->count_of("entry"), 0u);
        EXPECT_EQ(recorder->count_of(replayed_node), 0u);
        EXPECT_EQ(recorder->count_of(unfinished_node), 1u);
        EXPECT_EQ(recorder->count_of("exit"), 1u);
        EXPECT_EQ(sorted_log_entries(resumed.output), sorted_log_entries(reference.output));
        for (const auto& cp : reopened_store->list(thread_id)) {
            EXPECT_TRUE(reopened_store->get_writes(thread_id, cp.id).empty());
        }
    }

    // 1b. The same crash on the default store, whose commit queue lets the two branch writes share a transaction
    //     when they meet: the boundary then leaves one branch write or both. Either way the resume runs, exactly
    //     once, each branch whose write was not stored, and none whose write was.
    {
        const std::string db_path   = dir.file("parallel_b12_queue.sqlite");
        const std::string thread_id = "t-parallel-b12-queue";
        const json        graph     = make_parallel_graph(2, true);

        RunResult reference;
        {
            auto ref_store  = std::make_shared<SqliteCheckpointStore>(dir.file("parallel_queue_ref.sqlite"));
            auto ref_engine = build_test_engine(graph, ref_store, registry);
            reference       = drive_to_completion(*ref_engine, "ref-parallel-queue");
            recorder->reset_counts();
        }

        const std::uint64_t after_first_pending =
            expected_step_commits(StepStructure{1, 0, 0, false, false}) + 1u;
        {
            auto store = std::make_shared<SqliteCheckpointStore>(db_path);
            StoreTestAccess::stop_after_committed_transactions(*store, after_first_pending);
            auto engine = build_test_engine(graph, store, registry);
            RunConfig cfg;
            cfg.thread_id = thread_id;
            EXPECT_THROW((void)engine->run(cfg), std::runtime_error);
        }

        recorder->reset_counts();
        auto reopened_store = std::make_shared<SqliteCheckpointStore>(db_path);
        const auto latest   = reopened_store->load_latest(thread_id);
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->step, 0);
        EXPECT_EQ(latest->current_node, "entry");
        const auto pending = reopened_store->get_writes(thread_id, latest->id);
        ASSERT_GE(pending.size(), 1u);
        ASSERT_LE(pending.size(), 2u);
        std::set<std::string> stored_branches;
        for (const auto& pw : pending) {
            EXPECT_TRUE(pw.node_name == "branch_0" || pw.node_name == "branch_1") << pw.node_name;
            EXPECT_TRUE(stored_branches.insert(pw.node_name).second) << "stored twice: " << pw.node_name;
        }
        // Which of the two states this run saw (both are correct).
        std::printf("the crash on the default store left %zu stored branch write(s)\n", pending.size());

        auto reopened_engine = build_test_engine(graph, reopened_store, registry);
        const auto resumed   = reopened_engine->resume(thread_id);
        EXPECT_FALSE(resumed.interrupted);
        EXPECT_EQ(recorder->count_of("entry"), 0u);
        for (const std::string branch : {"branch_0", "branch_1"}) {
            const std::size_t expected_runs = stored_branches.count(branch) != 0 ? 0u : 1u;
            EXPECT_EQ(recorder->count_of(branch), expected_runs) << branch;
        }
        EXPECT_EQ(recorder->count_of("exit"), 1u);
        EXPECT_EQ(sorted_log_entries(resumed.output), sorted_log_entries(reference.output));
        for (const auto& cp : reopened_store->list(thread_id)) {
            EXPECT_TRUE(reopened_store->get_writes(thread_id, cp.id).empty());
        }
    }

    // 2. Single-sender + Send step: crashing after sender's pending write replays sender only.
    {
        const std::string db_path   = dir.file("send_b12.sqlite");
        const std::string thread_id = "t-send-b12";
        const json        graph     = make_send_graph(1, true);

        RunResult reference;
        {
            auto ref_store  = std::make_shared<SqliteCheckpointStore>(dir.file("send_ref.sqlite"));
            auto ref_engine = build_test_engine(graph, ref_store, registry);
            reference       = drive_to_completion(*ref_engine, "ref-send");
            recorder->reset_counts();
        }

        const std::uint64_t after_sender_pending =
            expected_step_commits(StepStructure{1, 0, 0, false, false}) + 1u;
        {
            auto store = std::make_shared<SqliteCheckpointStore>(db_path);
            StoreTestAccess::stop_after_committed_transactions(*store, after_sender_pending);
            auto engine = build_test_engine(graph, store, registry);
            RunConfig cfg;
            cfg.thread_id = thread_id;
            EXPECT_THROW((void)engine->run(cfg), std::runtime_error);
        }

        recorder->reset_counts();
        auto reopened_store = std::make_shared<SqliteCheckpointStore>(db_path);
        const auto latest   = reopened_store->load_latest(thread_id);
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->step, 0);
        EXPECT_EQ(latest->current_node, "entry");
        const auto pending = reopened_store->get_writes(thread_id, latest->id);
        ASSERT_EQ(pending.size(), 1u);
        EXPECT_EQ(pending[0].node_name, "sender");

        auto reopened_engine = build_test_engine(graph, reopened_store, registry);
        const auto resumed   = reopened_engine->resume(thread_id);
        EXPECT_FALSE(resumed.interrupted);
        EXPECT_EQ(recorder->count_of("entry"), 0u);
        EXPECT_EQ(recorder->count_of("sender"), 0u);
        EXPECT_EQ(recorder->count_of("send_0"), 1u);
        EXPECT_EQ(recorder->count_of("exit"), 1u);
        EXPECT_EQ(sorted_log_entries(resumed.output), sorted_log_entries(reference.output));
        for (const auto& cp : reopened_store->list(thread_id)) {
            EXPECT_TRUE(reopened_store->get_writes(thread_id, cp.id).empty());
        }
    }
}

TEST(StepCommitSteadyStateBoundaries, CrashAfterStepCommitLeavesStepCheckpointWithCleanParentWrites) {
    const test_support::UniqueTempDir dir("neograph-step-commit-after-step-");
    const std::string               db_path   = dir.file("after_step.sqlite");
    const std::string               thread_id = "t-after-step";
    const json                      graph     = make_chain_graph(3);
    auto                            recorder  = std::make_shared<RunRecorder>();
    const auto                      registry  = make_step_commit_registry(recorder);

    RunResult reference;
    {
        auto ref_store  = std::make_shared<SqliteCheckpointStore>(dir.file("ref.sqlite"));
        auto ref_engine = build_test_engine(graph, ref_store, registry);
        reference       = drive_to_completion(*ref_engine, "ref");
        recorder->reset_counts();
    }

    const std::uint64_t after_step1 =
        expected_step_commits(StepStructure{1, 0, 0, false, false}) +
        expected_step_commits(StepStructure{1, 0, 0, true, false});
    {
        auto store = std::make_shared<SqliteCheckpointStore>(db_path);
        StoreTestAccess::stop_after_committed_transactions(*store, after_step1);
        auto engine = build_test_engine(graph, store, registry);
        RunConfig cfg;
        cfg.thread_id = thread_id;
        EXPECT_THROW((void)engine->run(cfg), std::runtime_error);
    }

    recorder->reset_counts();
    auto reopened_store = std::make_shared<SqliteCheckpointStore>(db_path);
    const auto latest   = reopened_store->load_latest(thread_id);
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->step, 1);
    EXPECT_EQ(latest->current_node, "middle");
    EXPECT_EQ(latest->interrupt_phase, CheckpointPhase::Completed);
    ASSERT_FALSE(latest->parent_id.empty());
    const std::string parent_id = latest->parent_id;
    EXPECT_TRUE(reopened_store->get_writes(thread_id, parent_id).empty());

    auto reopened_engine = build_test_engine(graph, reopened_store, registry);
    const auto resumed   = reopened_engine->resume(thread_id);
    EXPECT_FALSE(resumed.interrupted);
    EXPECT_EQ(recorder->count_of("middle"), 0u);
    EXPECT_EQ(recorder->count_of("exit"), 1u);
    EXPECT_EQ(raw_log_entries(resumed.output), raw_log_entries(reference.output));
    for (const auto& cp : reopened_store->list(thread_id)) {
        EXPECT_TRUE(reopened_store->get_writes(thread_id, cp.id).empty());
    }

    recorder->reset_counts();
    RunConfig time_travel_cfg;
    time_travel_cfg.thread_id = thread_id;
    const auto from_parent = reopened_engine->resume_from(time_travel_cfg, parent_id);
    EXPECT_FALSE(from_parent.interrupted);
    EXPECT_EQ(recorder->count_of("middle"), 1u);
    EXPECT_EQ(recorder->count_of("exit"), 1u);
}

TEST(StepCommitInterruptAfter, PauseAfterNodeCommitsAfterCheckpointAndClearsParentPendingWrites) {
    const test_support::UniqueTempDir dir("neograph-step-commit-after-pause-");
    const std::string               db_path   = dir.file("after_pause.sqlite");
    const std::string               thread_id = "t-after-pause";
    const json                      graph     = make_chain_graph(3, true, false);
    auto                            recorder  = std::make_shared<RunRecorder>();
    const auto                      registry  = make_step_commit_registry(recorder);

    {
        auto store  = std::make_shared<SqliteCheckpointStore>(db_path);
        auto engine = build_test_engine(graph, store, registry);
        RunConfig cfg;
        cfg.thread_id = thread_id;
        const auto paused = engine->run(cfg);
        EXPECT_TRUE(paused.interrupted);
        EXPECT_EQ(paused.interrupt_node, "middle");
    }

    recorder->reset_counts();
    auto reopened_store = std::make_shared<SqliteCheckpointStore>(db_path);
    const auto latest   = reopened_store->load_latest(thread_id);
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->interrupt_phase, CheckpointPhase::After);
    EXPECT_EQ(latest->step, 1);
    EXPECT_EQ(latest->current_node, "middle");
    ASSERT_FALSE(latest->parent_id.empty());
    const std::string parent_id = latest->parent_id;
    EXPECT_TRUE(reopened_store->get_writes(thread_id, parent_id).empty());

    auto reopened_engine = build_test_engine(graph, reopened_store, registry);
    const auto resumed   = reopened_engine->resume(thread_id);
    EXPECT_FALSE(resumed.interrupted);
    EXPECT_EQ(recorder->count_of("middle"), 0u);
    EXPECT_EQ(recorder->count_of("exit"), 1u);
    for (const auto& cp : reopened_store->list(thread_id)) {
        EXPECT_TRUE(reopened_store->get_writes(thread_id, cp.id).empty());
    }

    recorder->reset_counts();
    RunConfig time_travel_cfg;
    time_travel_cfg.thread_id = thread_id;
    const auto from_parent = reopened_engine->resume_from(time_travel_cfg, parent_id);
    EXPECT_TRUE(from_parent.interrupted);
    EXPECT_EQ(from_parent.interrupt_node, "middle");
    EXPECT_EQ(recorder->count_of("middle"), 1u);
    EXPECT_EQ(recorder->count_of("exit"), 0u);
    const auto after_rerun = reopened_engine->resume(thread_id);
    EXPECT_FALSE(after_rerun.interrupted);
    EXPECT_EQ(recorder->count_of("middle"), 1u);
    EXPECT_EQ(recorder->count_of("exit"), 1u);
    for (const auto& cp : reopened_store->list(thread_id)) {
        EXPECT_TRUE(reopened_store->get_writes(thread_id, cp.id).empty());
    }
}

namespace {
// Crash at every committed-transaction and every write-statement boundary of five workloads, then recover:
// the result is the reference run's and no committed node runs again. `queue`: the store's commit queue.
void sweep_crashes_across_workloads(const SqliteCheckpointStore::CommitQueueOptions& queue) {
    struct WorkloadSpec {
        std::string name;
        json        graph;
        std::size_t fanout_width;
        bool        has_pause_after;
        bool        has_retry;
    };

    const std::vector<WorkloadSpec> workloads{
        {"chain", make_chain_graph(3, false, false), 0, false, false},
        {"parallel", make_parallel_graph(3, true), 3, false, false},
        {"sends", make_send_graph(3, true), 3, false, false},
        {"pause_after", make_chain_graph(3, true, false), 0, true, false},
        {"retry", make_chain_graph(3, false, true), 0, false, true},
    };

    const test_support::UniqueTempDir dir("neograph-step-commit-enum-");
    auto                            recorder = std::make_shared<RunRecorder>();
    const auto                      registry = make_step_commit_registry(recorder);

    enum class SweepKind { Transactions, Statements };
    std::size_t total_boundary_checks = 0;

    for (const auto& w : workloads) {
        SCOPED_TRACE(w.name);
        std::uint64_t total_tx    = 0;
        std::uint64_t total_stmts = 0;
        RunResult     reference;
        {
            recorder->reset_counts();
            auto ref_store  = open_store_with_queue(dir.file(w.name + "_ref.sqlite"), queue);
            auto ref_engine = build_test_engine(w.graph, ref_store, registry);
            reference       = drive_to_completion(*ref_engine, "ref_" + w.name);
            total_tx        = StoreTestAccess::committed_write_transactions(*ref_store);
            total_stmts     = StoreTestAccess::executed_write_statements(*ref_store);
            ASSERT_GT(total_tx, 0u);
            ASSERT_GT(total_stmts, 0u);
        }

        for (const SweepKind sweep : {SweepKind::Transactions, SweepKind::Statements}) {
            const std::uint64_t max_k = (sweep == SweepKind::Transactions) ? total_tx : total_stmts;
            const std::uint64_t min_k = (sweep == SweepKind::Transactions) ? 0u : 1u;
            for (std::uint64_t k = min_k; k <= max_k; ++k) {
                ++total_boundary_checks;
                const std::string tag = w.name + "_" +
                                        (sweep == SweepKind::Transactions ? "tx_" : "stmt_") +
                                        std::to_string(k);
                SCOPED_TRACE(tag);
                const std::string db_path   = dir.file(tag + ".sqlite");
                const std::string thread_id = "tid_" + tag;

                recorder->reset_counts();
                {
                    auto store = open_store_with_queue(db_path, queue);
                    if (sweep == SweepKind::Transactions) {
                        StoreTestAccess::stop_after_committed_transactions(*store, k);
                    } else {
                        StoreTestAccess::stop_after_write_statements(*store, k);
                    }
                    auto engine = build_test_engine(w.graph, store, registry);
                    try {
                        (void)drive_to_completion(*engine, thread_id);
                    } catch (const std::exception& err) {
                        EXPECT_FALSE(std::string_view(err.what()).empty());
                    }
                }
                const auto pre_crash_counts = recorder->snapshot_counts();
                recorder->reset_counts();

                auto reopened_store = open_store_with_queue(db_path, queue);
                const auto cps_before_recovery = reopened_store->list(thread_id);
                std::set<int> committed_steps;
                for (const auto& cp : cps_before_recovery) {
                    if (cp.interrupt_phase == CheckpointPhase::Completed ||
                        cp.interrupt_phase == CheckpointPhase::After) {
                        committed_steps.insert(static_cast<int>(cp.step));
                    }
                }
                const auto latest_before_recovery = reopened_store->load_latest(thread_id);
                std::set<std::string> committed_pending_keys;
                bool                  flaky_retry_marker_committed = false;
                for (const auto& cp : cps_before_recovery) {
                    if ((cp.interrupt_phase == CheckpointPhase::Completed ||
                         cp.interrupt_phase == CheckpointPhase::After) &&
                        !cp.parent_id.empty()) {
                        EXPECT_TRUE(reopened_store->get_writes(thread_id, cp.parent_id).empty());
                    }
                }
                if (latest_before_recovery.has_value()) {
                    const auto pending =
                        reopened_store->get_writes(thread_id, latest_before_recovery->id);
                    for (const auto& pw : pending) {
                        if (is_retry_marker_task(pw.task_id)) {
                            flaky_retry_marker_committed = true;
                        } else {
                            committed_pending_keys.insert(task_invocation_key(pw));
                        }
                    }
                }

                auto reopened_engine = build_test_engine(w.graph, reopened_store, registry);
                const auto recovered =
                    recover_to_completion(*reopened_engine, *reopened_store, thread_id);
                EXPECT_FALSE(recovered.interrupted);
                EXPECT_EQ(sorted_log_entries(recovered.output), sorted_log_entries(reference.output));

                const auto recovery_counts = recorder->snapshot_counts();
                for (const int committed_step : committed_steps) {
                    for (const auto& key :
                         expected_keys_for_step(w.name, committed_step, w.fanout_width)) {
                        const auto rec_it = recovery_counts.find(key);
                        const std::size_t rec_runs =
                            rec_it == recovery_counts.end() ? std::size_t{0} : rec_it->second;
                        EXPECT_EQ(rec_runs, std::size_t{0}) << "committed node re-ran: " << key;
                    }
                }

                for (const auto& key : committed_pending_keys) {
                    const auto rec_it = recovery_counts.find(key);
                    const std::size_t rec_runs =
                        rec_it == recovery_counts.end() ? std::size_t{0} : rec_it->second;
                    EXPECT_EQ(rec_runs, std::size_t{0}) << "replayed sibling re-ran: " << key;
                    const auto pre_it = pre_crash_counts.find(key);
                    const std::size_t pre_runs =
                        pre_it == pre_crash_counts.end() ? std::size_t{0} : pre_it->second;
                    if (w.has_retry && key == "middle") {
                        EXPECT_EQ(pre_runs, std::size_t{2});
                    } else {
                        EXPECT_EQ(pre_runs, std::size_t{1});
                    }
                }

                if (w.has_retry && committed_steps.count(1) == 0 &&
                    committed_pending_keys.count("middle") == 0 && latest_before_recovery.has_value()) {
                    const auto rec_it = recovery_counts.find("middle");
                    const std::size_t rec_runs =
                        rec_it == recovery_counts.end() ? std::size_t{0} : rec_it->second;
                    if (flaky_retry_marker_committed) {
                        EXPECT_EQ(rec_runs, std::size_t{1});
                    } else {
                        EXPECT_EQ(rec_runs, std::size_t{2});
                    }
                }

                const auto final_cps = reopened_store->list(thread_id);
                for (const auto& cp : final_cps) {
                    EXPECT_TRUE(reopened_store->get_writes(thread_id, cp.id).empty())
                        << "unexpected leftover pending write on " << cp.id;
                }

                std::string step1_parent_id;
                for (const auto& cp : final_cps) {
                    if (cp.step == 1 && !cp.parent_id.empty()) {
                        step1_parent_id = cp.parent_id;
                        break;
                    }
                }
                ASSERT_FALSE(step1_parent_id.empty());
                recorder->reset_counts();
                RunConfig from_parent_cfg;
                from_parent_cfg.thread_id = thread_id;
                RunResult from_parent =
                    reopened_engine->resume_from(from_parent_cfg, step1_parent_id);
                while (from_parent.interrupted) {
                    from_parent = reopened_engine->resume(thread_id);
                }
                EXPECT_FALSE(from_parent.interrupted);
                EXPECT_EQ(sorted_log_entries(from_parent.output), sorted_log_entries(reference.output));
                for (const auto& key : expected_keys_for_step(w.name, 1, w.fanout_width)) {
                    EXPECT_GE(recorder->count_of(key), std::size_t{1})
                        << "expected clean parent resume_from to run " << key;
                }
            }
        }
    }
    EXPECT_GT(total_boundary_checks, 0u);
}
} // namespace

TEST(StepCommitCrashEnumeration, TransactionAndStatementSweepsAcrossWorkloads) {
    sweep_crashes_across_workloads(SqliteCheckpointStore::CommitQueueOptions::off());
}

TEST(StepCommitCommitQueue, CrashSweepsAcrossWorkloadsRecoverAsWithoutTheQueue) {
    sweep_crashes_across_workloads(roomy_queue_caps());
}

TEST(StepCommitDefaultStore, DelegatesToExistingCallsInOrderAndPreservesInlineAsyncExecution) {
    const std::string          thread_id = "default-delegate-thread";
    const std::string          parent_id = "parent-cp-0";
    const CheckpointWriteFence f1{"scope-a", "run-a", 1};
    const CheckpointWriteFence f2{"scope-a", "run-a", 2};

    SqliteCheckpointStore lease_issuer(":memory:");
    ManagedBudgetLeaseScope mb_scope;
    mb_scope.owner_scope      = "scope-a";
    mb_scope.thread_id        = thread_id;
    mb_scope.graph_identity   = "graph-delegate";
    mb_scope.original_ceiling = 100;
    auto lease = lease_issuer.acquire_managed_budget_lease(mb_scope, "", "");
    ASSERT_NE(lease, nullptr);

    const Checkpoint cp0 = make_test_checkpoint(thread_id, 0, 1);
    const Checkpoint cp1 = make_test_checkpoint(thread_id, 1, 2, parent_id);

    // Non-fenced store: unfenced sync/async delegation with and without parent/lease.
    {
        CountingCheckpointStore counting(false);
        const auto              hops_before = neograph::graph::detail::blocking_checkpoint_hops();

        counting.commit_step(cp0);
        auto c = counting.take_calls();
        ASSERT_EQ(c.size(), 1u);
        EXPECT_EQ(c[0].op, "save");
        EXPECT_EQ(c[0].checkpoint_id, cp0.id);

        counting.commit_step(cp1, {}, parent_id);
        c = counting.take_calls();
        ASSERT_EQ(c.size(), 2u);
        EXPECT_EQ(c[0].op, "save");
        EXPECT_EQ(c[0].checkpoint_id, cp1.id);
        EXPECT_EQ(c[1].op, "clear_writes");
        EXPECT_EQ(c[1].thread_id, thread_id);
        EXPECT_EQ(c[1].parent_id, parent_id);

        counting.commit_step(cp1, lease, parent_id);
        c = counting.take_calls();
        ASSERT_EQ(c.size(), 2u);
        EXPECT_EQ(c[0].op, "publish_managed_budget");
        EXPECT_TRUE(c[0].has_lease);
        EXPECT_EQ(c[1].op, "clear_writes");
        EXPECT_EQ(c[1].parent_id, parent_id);

        neograph::async::run_sync(counting.commit_step_async(cp0));
        c = counting.take_calls();
        ASSERT_EQ(c.size(), 1u);
        EXPECT_EQ(c[0].op, "save_async");

        neograph::async::run_sync(counting.commit_step_async(cp1, {}, parent_id));
        c = counting.take_calls();
        ASSERT_EQ(c.size(), 2u);
        EXPECT_EQ(c[0].op, "save_async");
        EXPECT_EQ(c[1].op, "clear_writes_async");
        EXPECT_EQ(c[1].parent_id, parent_id);

        neograph::async::run_sync(counting.commit_step_async(cp1, lease, parent_id));
        c = counting.take_calls();
        ASSERT_EQ(c.size(), 2u);
        EXPECT_EQ(c[0].op, "publish_managed_budget_async");
        EXPECT_TRUE(c[0].has_lease);
        EXPECT_EQ(c[1].op, "clear_writes_async");
        EXPECT_EQ(c[1].parent_id, parent_id);

        EXPECT_EQ(neograph::graph::detail::blocking_checkpoint_hops(), hops_before);
    }

    // FencedCheckpointStore wrapping a non-fenced inner store: fence 1 resolves to unfenced;
    // fence > 1 is refused before any inner call runs.
    {
        auto inner = std::make_shared<CountingCheckpointStore>(false);
        FencedCheckpointStore fenced_init(inner, f1);
        const auto            hops_before = neograph::graph::detail::blocking_checkpoint_hops();
        neograph::async::run_sync(fenced_init.commit_step_async(cp1, {}, parent_id));
        const auto c = inner->take_calls();
        ASSERT_EQ(c.size(), 2u);
        EXPECT_EQ(c[0].op, "save_async");
        EXPECT_EQ(c[1].op, "clear_writes_async");
        EXPECT_EQ(neograph::graph::detail::blocking_checkpoint_hops(), hops_before);

        FencedCheckpointStore fenced_elevated(inner, f2);
        EXPECT_THROW(fenced_elevated.commit_step(cp1, {}, parent_id), CheckpointException);
        EXPECT_THROW(neograph::async::run_sync(fenced_elevated.commit_step_async(cp1, {}, parent_id)),
                     CheckpointException);
        EXPECT_TRUE(inner->take_calls().empty());
    }

    // FencedCheckpointStore wrapping a fence-supporting inner store forwards active fence in order.
    {
        auto inner = std::make_shared<CountingCheckpointStore>(true);
        FencedCheckpointStore fenced(inner, f2);
        const auto            hops_before = neograph::graph::detail::blocking_checkpoint_hops();

        fenced.commit_step(cp1, {}, parent_id);
        auto c = inner->take_calls();
        ASSERT_EQ(c.size(), 2u);
        EXPECT_EQ(c[0].op, "save_fenced");
        EXPECT_EQ(c[0].fence, f2);
        EXPECT_EQ(c[1].op, "clear_writes_fenced");
        EXPECT_EQ(c[1].fence, f2);
        EXPECT_EQ(c[1].parent_id, parent_id);

        neograph::async::run_sync(fenced.commit_step_async(cp1, {}, parent_id));
        c = inner->take_calls();
        ASSERT_EQ(c.size(), 2u);
        EXPECT_EQ(c[0].op, "save_async_fenced");
        EXPECT_EQ(c[0].fence, f2);
        EXPECT_EQ(c[1].op, "clear_writes_async_fenced");
        EXPECT_EQ(c[1].fence, f2);

        neograph::async::run_sync(fenced.commit_step_async(cp1, lease, parent_id));
        c = inner->take_calls();
        ASSERT_EQ(c.size(), 2u);
        EXPECT_EQ(c[0].op, "publish_managed_budget_async_fenced");
        EXPECT_TRUE(c[0].has_lease);
        EXPECT_EQ(c[0].fence, f2);
        EXPECT_EQ(c[1].op, "clear_writes_async_fenced");
        EXPECT_EQ(c[1].fence, f2);

        EXPECT_EQ(neograph::graph::detail::blocking_checkpoint_hops(), hops_before);
    }

    // InMemoryCheckpointStore inherits inline delegation with zero blocking-pool hops.
    {
        InMemoryCheckpointStore mem;
        mem.save(cp0);
        mem.put_writes(thread_id, cp0.id, make_test_pending_write("t-1", "n", 1, 10));
        ASSERT_EQ(mem.get_writes(thread_id, cp0.id).size(), 1u);

        const auto hops_before = neograph::graph::detail::blocking_checkpoint_hops();
        neograph::async::run_sync(mem.commit_step_async(cp1, {}, cp0.id));
        EXPECT_EQ(neograph::graph::detail::blocking_checkpoint_hops(), hops_before);
        const auto latest = mem.load_latest(thread_id);
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->id, cp1.id);
        EXPECT_TRUE(mem.get_writes(thread_id, cp0.id).empty());
    }

    // Engine running on a custom store executes put_writes -> save -> clear_writes in order.
    {
        auto recorder = std::make_shared<RunRecorder>();
        const auto registry = make_step_commit_registry(recorder);
        auto inner = std::make_shared<CountingCheckpointStore>(true);
        auto fenced = std::make_shared<FencedCheckpointStore>(inner, f2);
        auto engine = build_test_engine(make_chain_graph(2), fenced, registry);

        RunConfig cfg;
        cfg.thread_id = "default-engine-chain";
        const auto res = engine->run(cfg);
        EXPECT_FALSE(res.interrupted);
        const auto c = inner->take_calls();
        ASSERT_EQ(c.size(), 4u);
        EXPECT_EQ(c[0].op, "save_async_fenced");
        EXPECT_EQ(c[0].fence, f2);
        EXPECT_EQ(c[1].op, "put_writes_async_fenced");
        EXPECT_EQ(c[1].parent_id, c[0].checkpoint_id);
        EXPECT_EQ(c[1].fence, f2);
        EXPECT_EQ(c[2].op, "save_async_fenced");
        EXPECT_EQ(c[2].fence, f2);
        EXPECT_EQ(c[3].op, "clear_writes_async_fenced");
        EXPECT_EQ(c[3].parent_id, c[0].checkpoint_id);
        EXPECT_EQ(c[3].fence, f2);
    }
}

// A store derived from the in-memory one keeps the default step commit: its own save and clear_writes are what a
// step commit calls, in that order, and they run through the base class's blocking-pool hop like any derived
// store's.
class DerivedMemoryStore final : public InMemoryCheckpointStore {
public:
    using InMemoryCheckpointStore::clear_writes;
    using InMemoryCheckpointStore::save;

    void save(const Checkpoint& cp) override {
        note("save");
        InMemoryCheckpointStore::save(cp);
    }
    void clear_writes(const std::string& thread_id, const std::string& parent_checkpoint_id) override {
        note("clear_writes");
        InMemoryCheckpointStore::clear_writes(thread_id, parent_checkpoint_id);
    }
    std::vector<std::string> calls() const {
        std::lock_guard lock(mutex_);
        return calls_;
    }

private:
    void note(std::string op) {
        std::lock_guard lock(mutex_);
        calls_.push_back(std::move(op));
    }
    mutable std::mutex       mutex_;
    std::vector<std::string> calls_;
};

TEST(StepCommitDefaultStore, ADerivedInMemoryStoreKeepsTheDefaultDelegationThroughItsOwnOperations) {
    const std::string thread_id = "derived-memory-thread";
    const Checkpoint  cp0       = make_test_checkpoint(thread_id, 0, 1);
    const Checkpoint  cp1       = make_test_checkpoint(thread_id, 1, 2, cp0.id);

    DerivedMemoryStore derived;
    derived.save(cp0);
    derived.put_writes(thread_id, cp0.id, make_test_pending_write("t-1", "n", 1, 10));
    // The setup's own save is the first recorded call; the step commit adds the other two.
    const auto hops_before = neograph::graph::detail::blocking_checkpoint_hops();
    neograph::async::run_sync(derived.commit_step_async(cp1, {}, cp0.id));
    EXPECT_EQ(derived.calls(), (std::vector<std::string>{"save", "save", "clear_writes"}));
    EXPECT_GT(neograph::graph::detail::blocking_checkpoint_hops(), hops_before);
    ASSERT_TRUE(derived.load_latest(thread_id).has_value());
    EXPECT_EQ(derived.load_latest(thread_id)->id, cp1.id);
    EXPECT_TRUE(derived.get_writes(thread_id, cp0.id).empty());

    // A fenced commit of the derived store takes the default delegation too, hops included.
    const Checkpoint cp2 = make_test_checkpoint(thread_id, 2, 3, cp1.id);
    derived.put_writes(thread_id, cp1.id, make_test_pending_write("t-2", "n", 2, 20));
    const auto fenced_hops_before = neograph::graph::detail::blocking_checkpoint_hops();
    neograph::async::run_sync(derived.commit_step_async(cp2, {}, cp1.id, CheckpointWriteFence{}));
    EXPECT_GT(neograph::graph::detail::blocking_checkpoint_hops(), fenced_hops_before);
    EXPECT_EQ(derived.load_latest(thread_id)->id, cp2.id);
    EXPECT_TRUE(derived.get_writes(thread_id, cp1.id).empty());
}

TEST(StepCommitDefaultStore, TheExactInMemoryStoreCommitsAFencedStepOnTheCallerAndAStaleFenceCommitsNothing) {
    const std::string thread_id = "exact-memory-fence-thread";
    const Checkpoint  cp0       = make_test_checkpoint(thread_id, 0, 1);
    const Checkpoint  cp1       = make_test_checkpoint(thread_id, 1, 2, cp0.id);
    const Checkpoint  cp2       = make_test_checkpoint(thread_id, 2, 3, cp1.id);

    InMemoryCheckpointStore mem;
    ASSERT_EQ(mem.raise_fence("scope-a", "run-a", 2), 2u);
    mem.save(cp0);
    mem.put_writes(thread_id, cp0.id, make_test_pending_write("t-1", "n", 1, 10));

    const auto hops_before = neograph::graph::detail::blocking_checkpoint_hops();
    neograph::async::run_sync(mem.commit_step_async(cp1, {}, cp0.id, CheckpointWriteFence{"scope-a", "run-a", 2}));
    EXPECT_EQ(neograph::graph::detail::blocking_checkpoint_hops(), hops_before);
    ASSERT_TRUE(mem.load_latest(thread_id).has_value());
    EXPECT_EQ(mem.load_latest(thread_id)->id, cp1.id);
    EXPECT_TRUE(mem.get_writes(thread_id, cp0.id).empty());

    mem.put_writes(thread_id, cp1.id, make_test_pending_write("t-2", "n", 2, 20));
    EXPECT_THROW(neograph::async::run_sync(
                     mem.commit_step_async(cp2, {}, cp1.id, CheckpointWriteFence{"scope-a", "run-a", 1})),
                 CheckpointException);
    EXPECT_EQ(mem.load_latest(thread_id)->id, cp1.id);
    EXPECT_EQ(mem.get_writes(thread_id, cp1.id).size(), 1u);
}

TEST(StepCommitSqliteStore, CommitsFenceCheckpointAndClearInOneTransactionAndOnePoolHop) {
    // The store without its commit queue: its asynchronous step commit takes the one hop to the checkpoint pool
    // counted here (with the queue, the default, the queue's thread commits it and nothing hops to the pool).
    const test_support::UniqueTempDir dir("neograph-step-commit-store-");

    // 1. Direct & Fenced commit_step and commit_step_async transaction and pool-hop counts.
    {
        auto               store     = std::make_shared<SqliteCheckpointStore>(dir.file("counts.sqlite"), SqliteCheckpointStore::CommitQueueOptions::off());
        const std::string  thread_id = "sqlite-step-counts";
        const std::string  owner     = "scope-sql-counts";
        const std::string  run_id    = "run-sql-counts";
        const CheckpointWriteFence f1{owner, run_id, 1};
        const CheckpointWriteFence f2{owner, run_id, 2};
        FencedCheckpointStore      fenced(store, f1);

        // First step with no parent and 0 pending writes: 1 tx total.
        const Checkpoint cp0    = make_multi_channel_checkpoint(thread_id, 0, 1, 10);
        const auto       tx_0   = StoreTestAccess::committed_write_transactions(*store);
        const auto       hops_0 = neograph::graph::detail::blocking_checkpoint_hops();
        neograph::async::run_sync(fenced.commit_step_async(cp0));
        EXPECT_EQ(neograph::graph::detail::blocking_checkpoint_hops() - hops_0, 1u);
        EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store) - tx_0,
                  expected_store_step_commits_merged(0));
        EXPECT_EQ(store->load_fence(owner, run_id), 1u);

        // Steady-state step with K pending writes via FencedCheckpointStore sync commit_step.
        constexpr std::size_t kPendingCount = 3;
        const auto            tx_1_start    = StoreTestAccess::committed_write_transactions(*store);
        for (std::size_t i = 0; i < kPendingCount; ++i) {
            store->put_writes(thread_id, cp0.id,
                              make_test_pending_write("t-" + std::to_string(i), "w", 1,
                                                      static_cast<int>(i)));
        }
        const auto       tx_before_commit1 = StoreTestAccess::committed_write_transactions(*store);
        const Checkpoint cp1               = make_multi_channel_checkpoint(thread_id, 1, 2, 20, cp0.id);
        fenced.commit_step(cp1, {}, cp0.id);
        const auto tx_1_end = StoreTestAccess::committed_write_transactions(*store);
        EXPECT_EQ(tx_1_end - tx_1_start, expected_store_step_commits_merged(kPendingCount));
        EXPECT_EQ(tx_1_end - tx_before_commit1,
                  expected_store_step_commits_merged(kPendingCount) - kPendingCount);
        EXPECT_TRUE(store->get_writes(thread_id, cp0.id).empty());

        // Async commit_step_async with explicit higher fence f2 and K pending writes: 1 pool hop, 1 tx.
        const auto tx_2_start = StoreTestAccess::committed_write_transactions(*store);
        for (std::size_t i = 0; i < kPendingCount; ++i) {
            store->put_writes(thread_id, cp1.id,
                              make_test_pending_write("t2-" + std::to_string(i), "w2", 2,
                                                      static_cast<int>(i)),
                              f2);
        }
        const auto       tx_before_commit2 = StoreTestAccess::committed_write_transactions(*store);
        const auto       hops_2            = neograph::graph::detail::blocking_checkpoint_hops();
        const Checkpoint cp2               = make_multi_channel_checkpoint(thread_id, 2, 3, 30, cp1.id);
        neograph::async::run_sync(store->commit_step_async(cp2, {}, cp1.id, f2));
        EXPECT_EQ(neograph::graph::detail::blocking_checkpoint_hops() - hops_2, 1u);
        const auto tx_2_end = StoreTestAccess::committed_write_transactions(*store);
        EXPECT_EQ(tx_2_end - tx_2_start, expected_store_step_commits_merged(kPendingCount));
        EXPECT_EQ(tx_2_end - tx_before_commit2,
                  expected_store_step_commits_merged(kPendingCount) - kPendingCount);
        EXPECT_EQ(store->load_fence(owner, run_id), 2u);
        EXPECT_TRUE(store->get_writes(thread_id, cp1.id).empty());
        const auto latest = store->load_latest(thread_id);
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->id, cp2.id);
    }

    // 2. Managed-budget lease commit_step_async: single tx, single hop, head refreshed and persistent.
    {
        const std::string db_path = dir.file("managed_counts.sqlite");
        ManagedBudgetLeaseScope mb_scope;
        mb_scope.owner_scope      = "scope-mb-counts";
        mb_scope.thread_id        = "mb-step-thread";
        mb_scope.graph_identity   = "mb-step-graph";
        mb_scope.original_ceiling = 500;
        const CheckpointWriteFence mb_fence{mb_scope.owner_scope, "run-mb-1", 1};

        Checkpoint mb_cp0 = make_managed_budget_test_checkpoint(mb_scope, 0, 5, 50);
        Checkpoint mb_cp1 = make_managed_budget_test_checkpoint(mb_scope, 1, 6, 60, mb_cp0.id);

        {
            auto store = std::make_shared<SqliteCheckpointStore>(db_path, SqliteCheckpointStore::CommitQueueOptions::off());
            auto lease = store->acquire_managed_budget_lease(mb_scope, "", "", mb_fence);
            ASSERT_NE(lease, nullptr);

            const auto tx_pub0 = StoreTestAccess::committed_write_transactions(*store);
            store->commit_step(mb_cp0, lease, "", mb_fence);
            EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store) - tx_pub0,
                      expected_store_step_commits_merged(0));
            EXPECT_EQ(lease->head_checkpoint_id(), mb_cp0.id);

            constexpr std::size_t kPendingCount = 3;
            const auto            tx_step_start = StoreTestAccess::committed_write_transactions(*store);
            for (std::size_t i = 0; i < kPendingCount; ++i) {
                store->put_writes(mb_scope.thread_id, mb_cp0.id,
                                  make_test_pending_write("mb-t-" + std::to_string(i), "mb_n", 1,
                                                          static_cast<int>(i)),
                                  mb_fence);
            }
            const auto tx_before_commit = StoreTestAccess::committed_write_transactions(*store);
            const auto hops_before      = neograph::graph::detail::blocking_checkpoint_hops();
            neograph::async::run_sync(
                store->commit_step_async(mb_cp1, lease, mb_cp0.id, mb_fence));
            EXPECT_EQ(neograph::graph::detail::blocking_checkpoint_hops() - hops_before, 1u);
            const auto tx_step_end = StoreTestAccess::committed_write_transactions(*store);
            EXPECT_EQ(tx_step_end - tx_step_start,
                      expected_store_step_commits_merged(kPendingCount));
            EXPECT_EQ(tx_step_end - tx_before_commit,
                      expected_store_step_commits_merged(kPendingCount) - kPendingCount);
            EXPECT_EQ(lease->head_checkpoint_id(), mb_cp1.id);
            EXPECT_TRUE(store->get_writes(mb_scope.thread_id, mb_cp0.id).empty());
            store->release_managed_budget_lease(lease, mb_fence);
        }

        SqliteCheckpointStore reopened(db_path);
        const auto            loaded = reopened.load_latest(mb_scope.thread_id);
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(loaded->id, mb_cp1.id);
        auto reacquired = reopened.acquire_managed_budget_lease(
            mb_scope, mb_cp1.id, managed_budget_checkpoint_commitment(*loaded), mb_fence);
        ASSERT_NE(reacquired, nullptr);
        EXPECT_EQ(reacquired->head_checkpoint_id(), mb_cp1.id);
    }

    // 3. Fence check and upsert execute inside the single WriteTransaction (and roll back on abort).
    {
        const std::string          db_path   = dir.file("fence_in_tx.sqlite");
        const std::string          thread_id = "fence-in-tx-thread";
        const std::string          owner     = "scope-tx-fence";
        const std::string          run_id    = "run-tx-fence";
        const CheckpointWriteFence f1{owner, run_id, 1};

        const Checkpoint parent  = make_multi_channel_checkpoint(thread_id, 0, 1, 2);
        const Checkpoint step_cp = make_multi_channel_checkpoint(thread_id, 1, 3, 4, parent.id);
        {
            SqliteCheckpointStore seed(db_path);
            seed.save(parent);
            seed.put_writes(thread_id, parent.id, make_test_pending_write("t-1", "m", 1, 9));
        }

        SqliteCheckpointStore reader(db_path);
        bool                  guard_invoked = false;
        int                   tx_state      = SQLITE_TXN_NONE;
        std::uint64_t         external_seen = 999;

        SqliteCheckpointStore guarded(
            db_path, std::chrono::seconds(5),
            [&](sqlite3* db, const std::string&) {
                guard_invoked = true;
                tx_state      = sqlite3_txn_state(db, "main");
                external_seen = reader.load_fence(owner, run_id);
                throw std::runtime_error("abort step commit inside transaction");
            });

        EXPECT_THROW(guarded.commit_step(step_cp, {}, parent.id, f1), std::runtime_error);
        ASSERT_TRUE(guard_invoked);
        EXPECT_EQ(tx_state, SQLITE_TXN_WRITE);
        EXPECT_EQ(external_seen, 0u);
        EXPECT_EQ(reader.load_fence(owner, run_id), 0u);
        const auto latest = reader.load_latest(thread_id);
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->id, parent.id);
        EXPECT_EQ(reader.get_writes(thread_id, parent.id).size(), 1u);
    }

    // 4. Stale fence raised via BeforeWriteHook or concurrently during RaiseGuard is refused.
    {
        const std::string          db_path   = dir.file("fence_race.sqlite");
        const std::string          thread_id = "fence-race-thread";
        const std::string          owner     = "scope-race";
        const std::string          run_id    = "run-race";
        const CheckpointWriteFence f1{owner, run_id, 1};

        const Checkpoint parent  = make_multi_channel_checkpoint(thread_id, 0, 1, 2);
        const Checkpoint step_cp = make_multi_channel_checkpoint(thread_id, 1, 3, 4, parent.id);

        auto conn1 = std::make_shared<SqliteCheckpointStore>(db_path);
        auto conn2 = std::make_shared<SqliteCheckpointStore>(db_path);
        ASSERT_EQ(conn1->raise_fence(owner, run_id, 1), 1u);
        conn1->save(parent, f1);
        conn1->put_writes(thread_id, parent.id, make_test_pending_write("t-1", "m", 1, 5), f1);

        // Synchronous raise from BeforeWriteHook.
        conn2->set_before_write_hook([&](const std::string&, const CheckpointWriteFence&) {
            conn1->raise_fence(owner, run_id, 2);
        });
        FencedCheckpointStore fenced2(conn2, f1);
        try {
            fenced2.commit_step(step_cp, {}, parent.id);
            FAIL() << "Expected CheckpointWriteFenceError from stale fenced commit_step";
        } catch (const CheckpointWriteFenceError& err) {
            EXPECT_EQ(err.refusal().writer_fence, 1u);
            EXPECT_EQ(err.refusal().stored_fence, 2u);
        }
        conn2->set_before_write_hook({});
        EXPECT_EQ(conn1->load_latest(thread_id)->id, parent.id);
        EXPECT_EQ(conn1->get_writes(thread_id, parent.id).size(), 1u);

        // Concurrent RaiseGuard holds conn1's writer transaction while conn2 enters commit_step
        // with fence 2 against a new run_id, proving lock wait + atomic refusal.
        const std::string          run_conc = "run-concurrent";
        const CheckpointWriteFence conc_f1{owner, run_conc, 1};
        ASSERT_EQ(conn1->raise_fence(owner, run_conc, 1), 1u);

        std::promise<void>        at_raise_guard;
        std::promise<void>        release_raise_promise;
        std::shared_future<void>  release_raise = release_raise_promise.get_future().share();
        conn1->set_raise_guard([&](const std::string&, const std::string&, std::uint64_t) {
            at_raise_guard.set_value();
            release_raise.wait();
        });

        std::promise<void> writer_entered_or_exited;
        std::atomic<bool>  writer_signalled{false};
        conn2->set_before_write_hook([&](const std::string&, const CheckpointWriteFence&) {
            if (!writer_signalled.exchange(true)) writer_entered_or_exited.set_value();
        });

        auto raiser_fut = std::async(std::launch::async, [&] {
            return conn1->raise_fence(owner, run_conc, 2);
        });
        at_raise_guard.get_future().wait();

        auto writer_fut = std::async(std::launch::async, [&] {
            struct ExitSignal {
                std::atomic<bool>& flag;
                std::promise<void>& promise;
                ~ExitSignal() {
                    if (!flag.exchange(true)) promise.set_value();
                }
            } signal{writer_signalled, writer_entered_or_exited};
            conn2->commit_step(step_cp, {}, parent.id, conc_f1);
        });

        writer_entered_or_exited.get_future().wait();
        release_raise_promise.set_value();

        EXPECT_EQ(raiser_fut.get(), 2u);
        try {
            writer_fut.get();
            FAIL() << "Expected CheckpointWriteFenceError on concurrent commit_step";
        } catch (const CheckpointWriteFenceError& err) {
            EXPECT_EQ(err.refusal().owner_scope, owner);
            EXPECT_EQ(err.refusal().run_id, run_conc);
            EXPECT_EQ(err.refusal().writer_fence, 1u);
            EXPECT_EQ(err.refusal().stored_fence, 2u);
        }
        conn1->set_raise_guard({});
        conn2->set_before_write_hook({});
        EXPECT_EQ(conn1->load_latest(thread_id)->id, parent.id);
        EXPECT_EQ(conn1->get_writes(thread_id, parent.id).size(), 1u);
    }
}

namespace {
// A fenced and a managed-budget step, crashed at every transaction and statement boundary: the reopened store
// holds the step whole or not at all. `queue`: the store's commit queue.
void sweep_step_crashes(const SqliteCheckpointStore::CommitQueueOptions& queue) {
    const test_support::UniqueTempDir dir("neograph-step-commit-crash-");

    // Case A: Fenced multi-channel checkpoint with K pending writes + commit_step.
    {
        constexpr std::size_t      kPendingCount = 3;
        const std::string          thread_id     = "crash-fenced-thread";
        const std::string          owner         = "scope-crash";
        const std::string          run_id        = "run-crash";
        const CheckpointWriteFence f1{owner, run_id, 1};
        const CheckpointWriteFence f2{owner, run_id, 2};
        const Checkpoint           parent  = make_multi_channel_checkpoint(thread_id, 0, 10, 20);
        const Checkpoint           step_cp = make_multi_channel_checkpoint(thread_id, 1, 11, 22, parent.id);

        auto seed_base = [&](SqliteCheckpointStore& store) {
            store.raise_fence(owner, run_id, 1);
            store.save(parent, f1);
        };
        auto run_step = [&](SqliteCheckpointStore& store) {
            auto store_ptr = std::shared_ptr<CheckpointStore>(&store, [](CheckpointStore*) {});
            for (std::size_t i = 0; i < kPendingCount; ++i) {
                store.put_writes(thread_id, parent.id,
                                 make_test_pending_write("t-" + std::to_string(i), "worker", 1,
                                                         static_cast<int>(i)),
                                 f1);
            }
            FencedCheckpointStore fenced(store_ptr, f2);
            fenced.commit_step(step_cp, {}, parent.id);
        };

        std::uint64_t step_tx_count   = 0;
        std::uint64_t step_stmt_count = 0;
        size_t        parent_blobs    = 0;
        size_t        final_blobs     = 0;
        {
            SqliteCheckpointStore ref_store(dir.file("fenced_ref.sqlite"), kQueueBusyTimeout, {}, {}, queue);
            seed_base(ref_store);
            parent_blobs            = ref_store.blob_count();
            const auto base_tx      = StoreTestAccess::committed_write_transactions(ref_store);
            const auto base_stmts   = StoreTestAccess::executed_write_statements(ref_store);
            run_step(ref_store);
            step_tx_count   = StoreTestAccess::committed_write_transactions(ref_store) - base_tx;
            step_stmt_count = StoreTestAccess::executed_write_statements(ref_store) - base_stmts;
            final_blobs     = ref_store.blob_count();
            EXPECT_EQ(step_tx_count, expected_store_step_commits_merged(kPendingCount));
            EXPECT_GT(final_blobs, parent_blobs);
        }

        auto check_fenced_invariant = [&](const std::string& db_path, std::uint64_t committed_in_step) {
            SqliteCheckpointStore reopened(db_path, kQueueBusyTimeout, {}, {}, queue);
            const auto            latest = reopened.load_latest(thread_id);
            ASSERT_TRUE(latest.has_value());
            if (committed_in_step == step_tx_count) {
                EXPECT_EQ(latest->id, step_cp.id);
                EXPECT_EQ(latest->channel_values.at("channels").at("alpha").at("value"), 11);
                EXPECT_EQ(latest->channel_values.at("channels").at("beta").at("value"), 22);
                EXPECT_TRUE(reopened.get_writes(thread_id, parent.id).empty());
                EXPECT_EQ(reopened.load_fence(owner, run_id), 2u);
                EXPECT_EQ(reopened.blob_count(), final_blobs);
            } else {
                EXPECT_EQ(latest->id, parent.id);
                const auto writes        = reopened.get_writes(thread_id, parent.id);
                const auto expected_keep = static_cast<std::size_t>(
                    std::min<std::uint64_t>(committed_in_step, kPendingCount));
                EXPECT_EQ(writes.size(), expected_keep);
                EXPECT_EQ(reopened.load_fence(owner, run_id), 1u);
                EXPECT_EQ(reopened.blob_count(), parent_blobs);
            }
        };

        for (std::uint64_t k = 0; k <= step_tx_count; ++k) {
            const std::string db_path = dir.file("fenced_tx_" + std::to_string(k) + ".sqlite");
            {
                SqliteCheckpointStore store(db_path, kQueueBusyTimeout, {}, {}, queue);
                seed_base(store);
                const auto base_tx = StoreTestAccess::committed_write_transactions(store);
                StoreTestAccess::stop_after_committed_transactions(store, base_tx + k);
                if (k < step_tx_count) {
                    EXPECT_THROW(run_step(store), std::runtime_error);
                } else {
                    EXPECT_NO_THROW(run_step(store));
                }
            }
            check_fenced_invariant(db_path, k);
        }

        for (std::uint64_t s = 1; s <= step_stmt_count; ++s) {
            const std::string db_path = dir.file("fenced_stmt_" + std::to_string(s) + ".sqlite");
            std::uint64_t     committed_in_step = 0;
            {
                SqliteCheckpointStore store(db_path, kQueueBusyTimeout, {}, {}, queue);
                seed_base(store);
                const auto base_tx    = StoreTestAccess::committed_write_transactions(store);
                const auto base_stmts = StoreTestAccess::executed_write_statements(store);
                StoreTestAccess::stop_after_write_statements(store, base_stmts + s);
                EXPECT_THROW(run_step(store), std::runtime_error);
                committed_in_step = StoreTestAccess::committed_write_transactions(store) - base_tx;
            }
            check_fenced_invariant(db_path, committed_in_step);
        }
    }

    // Case B: Managed-budget checkpoint + K pending writes + commit_step_async.
    {
        constexpr std::size_t   kPendingCount = 3;
        ManagedBudgetLeaseScope mb_scope;
        mb_scope.owner_scope      = "scope-mb-crash";
        mb_scope.thread_id        = "mb-crash-thread";
        mb_scope.graph_identity   = "mb-crash-graph";
        mb_scope.original_ceiling = 500;
        const CheckpointWriteFence mb_fence{mb_scope.owner_scope, "run-mb-crash", 1};

        const Checkpoint mb_cp0 = make_managed_budget_test_checkpoint(mb_scope, 0, 100, 200);
        const Checkpoint mb_cp1 =
            make_managed_budget_test_checkpoint(mb_scope, 1, 101, 202, mb_cp0.id);

        auto seed_mb = [&](SqliteCheckpointStore& store) {
            auto lease = store.acquire_managed_budget_lease(mb_scope, "", "", mb_fence);
            store.publish_managed_budget_checkpoint(lease, mb_cp0, mb_fence);
            return lease;
        };
        auto run_mb_step = [&](SqliteCheckpointStore&                   store,
                               std::shared_ptr<OwnedManagedBudgetLease> lease) {
            for (std::size_t i = 0; i < kPendingCount; ++i) {
                store.put_writes(mb_scope.thread_id, mb_cp0.id,
                                 make_test_pending_write("mb-" + std::to_string(i), "mb_n", 1,
                                                         static_cast<int>(i)),
                                 mb_fence);
            }
            neograph::async::run_sync(
                store.commit_step_async(mb_cp1, std::move(lease), mb_cp0.id, mb_fence));
        };

        std::uint64_t step_tx_count   = 0;
        std::uint64_t step_stmt_count = 0;
        size_t        parent_blobs    = 0;
        size_t        final_blobs     = 0;
        {
            SqliteCheckpointStore ref_store(dir.file("mb_ref.sqlite"), kQueueBusyTimeout, {}, {}, queue);
            auto                  lease = seed_mb(ref_store);
            parent_blobs                = ref_store.blob_count();
            const auto base_tx          = StoreTestAccess::committed_write_transactions(ref_store);
            const auto base_stmts       = StoreTestAccess::executed_write_statements(ref_store);
            run_mb_step(ref_store, lease);
            step_tx_count   = StoreTestAccess::committed_write_transactions(ref_store) - base_tx;
            step_stmt_count = StoreTestAccess::executed_write_statements(ref_store) - base_stmts;
            final_blobs     = ref_store.blob_count();
            EXPECT_EQ(step_tx_count, expected_store_step_commits_merged(kPendingCount));
            EXPECT_GT(final_blobs, parent_blobs);
        }

        auto check_mb_invariant = [&](const std::string& db_path, std::uint64_t committed_in_step) {
            SqliteCheckpointStore reopened(db_path, kQueueBusyTimeout, {}, {}, queue);
            const auto            latest = reopened.load_latest(mb_scope.thread_id);
            ASSERT_TRUE(latest.has_value());
            const std::string head_cp =
                query_managed_budget_head_checkpoint_id(db_path, mb_scope.thread_id);
            if (committed_in_step == step_tx_count) {
                EXPECT_EQ(latest->id, mb_cp1.id);
                EXPECT_EQ(head_cp, mb_cp1.id);
                EXPECT_TRUE(reopened.get_writes(mb_scope.thread_id, mb_cp0.id).empty());
                EXPECT_EQ(reopened.blob_count(), final_blobs);
            } else {
                EXPECT_EQ(latest->id, mb_cp0.id);
                EXPECT_EQ(head_cp, mb_cp0.id);
                const auto writes        = reopened.get_writes(mb_scope.thread_id, mb_cp0.id);
                const auto expected_keep = static_cast<std::size_t>(
                    std::min<std::uint64_t>(committed_in_step, kPendingCount));
                EXPECT_EQ(writes.size(), expected_keep);
                EXPECT_EQ(reopened.blob_count(), parent_blobs);
            }
        };

        for (std::uint64_t k = 0; k <= step_tx_count; ++k) {
            const std::string db_path = dir.file("mb_tx_" + std::to_string(k) + ".sqlite");
            {
                SqliteCheckpointStore store(db_path, kQueueBusyTimeout, {}, {}, queue);
                auto                  lease   = seed_mb(store);
                const auto            base_tx = StoreTestAccess::committed_write_transactions(store);
                StoreTestAccess::stop_after_committed_transactions(store, base_tx + k);
                if (k < step_tx_count) {
                    EXPECT_THROW(run_mb_step(store, lease), std::runtime_error);
                } else {
                    EXPECT_NO_THROW(run_mb_step(store, lease));
                }
            }
            check_mb_invariant(db_path, k);
        }

        for (std::uint64_t s = 1; s <= step_stmt_count; ++s) {
            const std::string db_path = dir.file("mb_stmt_" + std::to_string(s) + ".sqlite");
            std::uint64_t     committed_in_step = 0;
            {
                SqliteCheckpointStore store(db_path, kQueueBusyTimeout, {}, {}, queue);
                auto                  lease      = seed_mb(store);
                const auto            base_tx    = StoreTestAccess::committed_write_transactions(store);
                const auto            base_stmts = StoreTestAccess::executed_write_statements(store);
                StoreTestAccess::stop_after_write_statements(store, base_stmts + s);
                EXPECT_THROW(run_mb_step(store, lease), std::runtime_error);
                committed_in_step = StoreTestAccess::committed_write_transactions(store) - base_tx;
            }
            check_mb_invariant(db_path, committed_in_step);
        }
    }
}
} // namespace

TEST(StepCommitSqliteStore, CrashEnumerationAcrossTransactionsAndStatementsPreservesStepAtomicity) {
    sweep_step_crashes(SqliteCheckpointStore::CommitQueueOptions::off());
}

TEST(StepCommitCommitQueue, StepCrashSweepsKeepEachStepWholeWithTheQueue) {
    sweep_step_crashes(roomy_queue_caps());
}

namespace {

class StepCommitAuditTool final : public Tool {
public:
    ChatTool    get_definition() const override { return {"step-commit-audit", "", json::object()}; }
    std::string get_name() const override { return "step-commit-audit"; }
    std::string execute(const json&) override { return "ok"; }
};

struct HookObservation {
    int         step          = -1;
    std::string phase;
    bool        cp_exists     = false;
    std::size_t parent_writes = 0;
};

std::shared_ptr<::neograph::HookRuntime> make_checkpoint_hook_runtime(
    StepCommitAuditTool&          audit_tool,
    SqliteCheckpointStore&        reader_store,
    std::vector<HookObservation>& observations,
    std::function<void(const HookObservation&)> on_observation = {}) {
    HookTargetResolver resolver = [&audit_tool](std::string_view target)
        -> std::optional<HookTargetContract> {
        if (target != "step-commit-audit") return std::nullopt;
        return HookTargetContract{&audit_tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    auto registry = std::make_shared<HookRegistry>(resolver, std::set<std::string>{"capture"});
    HookDefinitionData definition;
    definition.priority              = 1;
    definition.phase                 = HookPhase::CheckpointPublished;
    definition.target_id             = "step-commit-audit";
    definition.required_capabilities = {"audit"};
    definition.effect                = ToolEffectClass::ReadOnly;
    definition.input_mapper          = {HookInputMapperKind::HostMapper, {}, json(), "capture"};
    registry->admit(HookDefinition::create(std::move(definition)));
    auto adapter = std::make_shared<NativeHookExecutionAdapter>(
        resolver,
        std::make_shared<ToolExecutionController>(),
        [&reader_store, &observations, on_observation](std::string_view, const RuntimeEvent& event) {
            const auto& d         = event.data();
            const auto  cp_id     = d.at("checkpoint_id").get<std::string>();
            const auto  tid       = d.at("thread_id").get<std::string>();
            const auto  parent_id = d.at("checkpoint_parent_id").get<std::string>();
            const auto  phase     = d.at("checkpoint_phase").get<std::string>();
            const int   step      = d.at("checkpoint_step").get<int>();
            const auto  loaded_cp = reader_store.load_by_id(cp_id);
            const std::size_t writes =
                parent_id.empty() ? std::size_t{0} : reader_store.get_writes(tid, parent_id).size();
            observations.push_back(HookObservation{step, phase, loaded_cp.has_value(), writes});
            if (on_observation) on_observation(observations.back());
            return json::object();
        },
        std::set<std::string>{"capture"});
    return std::make_shared<::neograph::HookRuntime>(std::make_shared<MandatoryHookRunner>(
        std::make_shared<InMemoryHookJournal>(), std::move(registry), std::move(adapter)));
}

void expect_checkpoint_histories_equivalent(const std::vector<Checkpoint>& sql_cps,
                                            const std::vector<Checkpoint>& mem_cps,
                                            const std::string&             extra_parent_sql = {},
                                            const std::string&             extra_parent_mem = {}) {
    ASSERT_EQ(sql_cps.size(), mem_cps.size());
    std::map<std::string, std::size_t> sql_index;
    std::map<std::string, std::size_t> mem_index;
    for (std::size_t i = 0; i < sql_cps.size(); ++i) {
        sql_index.emplace(sql_cps[i].id, i);
        mem_index.emplace(mem_cps[i].id, i);
    }
    for (std::size_t i = 0; i < sql_cps.size(); ++i) {
        SCOPED_TRACE("history index " + std::to_string(i));
        EXPECT_EQ(sql_cps[i].step, mem_cps[i].step);
        EXPECT_EQ(sql_cps[i].interrupt_phase, mem_cps[i].interrupt_phase);
        EXPECT_EQ(sql_cps[i].current_node, mem_cps[i].current_node);
        EXPECT_EQ(sql_cps[i].next_nodes, mem_cps[i].next_nodes);
        EXPECT_EQ(sql_cps[i].barrier_state, mem_cps[i].barrier_state);
        EXPECT_EQ(sql_cps[i].channel_values, mem_cps[i].channel_values);
        EXPECT_EQ(sql_cps[i].schema_version, mem_cps[i].schema_version);
        EXPECT_EQ(sql_cps[i].parent_id.empty(), mem_cps[i].parent_id.empty());
        if (!sql_cps[i].parent_id.empty()) {
            const bool sql_in_thread = sql_index.count(sql_cps[i].parent_id) > 0;
            const bool mem_in_thread = mem_index.count(mem_cps[i].parent_id) > 0;
            EXPECT_EQ(sql_in_thread, mem_in_thread);
            if (sql_in_thread && mem_in_thread) {
                EXPECT_EQ(sql_index.at(sql_cps[i].parent_id), mem_index.at(mem_cps[i].parent_id));
            } else if (!extra_parent_sql.empty() || !extra_parent_mem.empty()) {
                EXPECT_EQ(sql_cps[i].parent_id, extra_parent_sql);
                EXPECT_EQ(mem_cps[i].parent_id, extra_parent_mem);
            }
        }
    }
}

std::string read_binary_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read file: " + path.string());
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

CheckpointPhase parse_phase_name(const std::string& name) {
    if (name == "Before") return CheckpointPhase::Before;
    if (name == "After") return CheckpointPhase::After;
    if (name == "Completed") return CheckpointPhase::Completed;
    if (name == "NodeInterrupt") return CheckpointPhase::NodeInterrupt;
    if (name == "Updated") return CheckpointPhase::Updated;
    throw std::invalid_argument("unknown checkpoint phase name: " + name);
}

}  // namespace

TEST(StepCommitHookOrder, CheckpointPublishedHookRunsAfterStepCommitClearsParentWrites) {
    const test_support::UniqueTempDir dir("neograph-step-commit-hook-");
    auto                              recorder = std::make_shared<RunRecorder>();
    const auto                        registry = make_step_commit_registry(recorder);
    RunMetadata                       hook_meta;
    hook_meta.owner_scope = "scope-step-commit-hook";
    hook_meta.run_id      = "run-step-commit-hook";
    hook_meta.trace_id    = "trace-step-commit-hook";

    // 1. Normal Completed step commits both checkpoint and clear before CheckpointPublished fires.
    {
        const std::string            db_path = dir.file("hook_completed.sqlite");
        auto                         store   = std::make_shared<SqliteCheckpointStore>(db_path);
        SqliteCheckpointStore        reader(db_path);
        StepCommitAuditTool          audit_tool;
        std::vector<HookObservation> observations;
        auto hook_rt = make_checkpoint_hook_runtime(audit_tool, reader, observations);
        auto engine  = build_test_engine(make_chain_graph(2), store, registry, hook_rt);

        RunConfig cfg;
        cfg.thread_id = "hook-completed-thread";
        ASSERT_FALSE(neograph::async::run_sync(engine->run_async(cfg, hook_meta)).interrupted);

        ASSERT_EQ(observations.size(), 2u);
        for (const auto& obs : observations) {
            EXPECT_EQ(obs.phase, "completed");
            EXPECT_TRUE(obs.cp_exists);
            EXPECT_EQ(obs.parent_writes, std::size_t{0});
        }
    }

    // 2. interrupt_after step commits After checkpoint and clear before CheckpointPublished fires.
    {
        const std::string            db_path = dir.file("hook_after.sqlite");
        auto                         store   = std::make_shared<SqliteCheckpointStore>(db_path);
        SqliteCheckpointStore        reader(db_path);
        StepCommitAuditTool          audit_tool;
        std::vector<HookObservation> observations;
        auto hook_rt = make_checkpoint_hook_runtime(audit_tool, reader, observations);
        auto engine  = build_test_engine(make_chain_graph(3, true, false), store, registry, hook_rt);

        RunConfig cfg;
        cfg.thread_id = "hook-after-thread";
        const auto paused = neograph::async::run_sync(engine->run_async(cfg, hook_meta));
        ASSERT_TRUE(paused.interrupted);
        ASSERT_EQ(observations.size(), 2u);
        EXPECT_EQ(observations[0].phase, "completed");
        EXPECT_TRUE(observations[0].cp_exists);
        EXPECT_EQ(observations[0].parent_writes, std::size_t{0});
        EXPECT_EQ(observations[1].phase, "after");
        EXPECT_TRUE(observations[1].cp_exists);
        EXPECT_EQ(observations[1].parent_writes, std::size_t{0});
    }

    // 3. When step commit fails before committing, CheckpointPublished does not fire for that step.
    {
        const std::string            db_path = dir.file("hook_fail.sqlite");
        auto                         store   = std::make_shared<SqliteCheckpointStore>(db_path);
        SqliteCheckpointStore        reader(db_path);
        StepCommitAuditTool          audit_tool;
        std::vector<HookObservation> observations;
        auto hook_rt = make_checkpoint_hook_runtime(audit_tool, reader, observations);

        // Allow step 0 commit, fail on step 1 commit_step_async.
        const std::uint64_t step0_commits =
            expected_step_commits(StepStructure{1, 0, 0, false, false});
        StoreTestAccess::stop_after_committed_transactions(*store, step0_commits);
        auto engine = build_test_engine(make_chain_graph(2), store, registry, hook_rt);

        RunConfig cfg;
        cfg.thread_id = "hook-fail-thread";
        EXPECT_THROW((void)neograph::async::run_sync(engine->run_async(cfg, hook_meta)),
                     std::runtime_error);
        ASSERT_EQ(observations.size(), 1u);
        EXPECT_EQ(observations[0].step, 0);
    }
}

TEST(StepCommitEquivalence, GraphShapesMatchInMemoryStoreAndReleasedFixtureResumesUnchanged) {
    const test_support::UniqueTempDir dir("neograph-step-commit-equiv-");
    auto                              sql_rec  = std::make_shared<RunRecorder>();
    auto                              mem_rec  = std::make_shared<RunRecorder>();
    const auto                        sql_reg  = make_step_commit_registry(sql_rec);
    const auto                        mem_reg  = make_step_commit_registry(mem_rec);

    const json command_loop_graph = {
        {"schema_version", 1},
        {"name", "step_commit_command_loop"},
        {"channels",
         json{
             {"log", json{{"reducer", "append"}, {"initial", json::array()}}},
             {"counter", json{{"reducer", "overwrite"}, {"initial", 0}}},
         }},
        {"nodes",
         json{
             {"entry", json{{"type", "step_commit.node"}, {"label", "entry"}}},
             {"looper",
              json{{"type", "step_commit.node"},
                   {"label", "looper"},
                   {"loop_until", 3},
                   {"done_goto", "exit"}}},
             {"exit", json{{"type", "step_commit.node"}, {"label", "exit"}}},
         }},
        {"edges",
         json::array({
             json{{"from", "__start__"}, {"to", "entry"}},
             json{{"from", "entry"}, {"to", "looper"}},
             json{{"from", "looper"}, {"to", "exit"}},
             json{{"from", "exit"}, {"to", "__end__"}},
         })},
    };

    const std::vector<std::pair<std::string, json>> simple_shapes{
        {"chain4", make_chain_graph(4)},
        {"parallel3", make_parallel_graph(3, true)},
        {"sends3", make_send_graph(3, true)},
        {"command_loop", command_loop_graph},
    };

    for (const auto& [name, graph] : simple_shapes) {
        SCOPED_TRACE(name);
        auto sql_store = std::make_shared<SqliteCheckpointStore>(dir.file(name + ".sqlite"));
        auto mem_store = std::make_shared<InMemoryCheckpointStore>();
        auto sql_eng   = build_test_engine(graph, sql_store, sql_reg);
        auto mem_eng   = build_test_engine(graph, mem_store, mem_reg);

        const std::string tid     = "equiv-" + name;
        const auto        sql_res = drive_to_completion(*sql_eng, tid);
        const auto        mem_res = drive_to_completion(*mem_eng, tid);

        EXPECT_EQ(sql_res.output, mem_res.output);
        EXPECT_EQ(sql_res.execution_trace, mem_res.execution_trace);

        const auto sql_cps = sql_store->list(tid, 100);
        const auto mem_cps = mem_store->list(tid, 100);
        expect_checkpoint_histories_equivalent(sql_cps, mem_cps);
        for (const auto& cp : sql_cps) {
            EXPECT_TRUE(sql_store->get_writes(tid, cp.id).empty());
        }
        for (const auto& cp : mem_cps) {
            EXPECT_TRUE(mem_store->get_writes(tid, cp.id).empty());
        }
    }

    // Multi-interrupt shape (interrupt_before + NodeInterrupt + fork + interrupt_after + resume_from).
    {
        const json hitl_graph = {
            {"schema_version", 1},
            {"name", "step_commit_hitl_fork"},
            {"channels", json{{"log", json{{"reducer", "append"}, {"initial", json::array()}}}}},
            {"nodes",
             json{
                 {"entry", json{{"type", "step_commit.node"}, {"label", "entry"}}},
                 {"middle", json{{"type", "step_commit.node"}, {"ask_resume", true}}},
                 {"exit", json{{"type", "step_commit.node"}, {"label", "exit"}}},
             }},
            {"edges",
             json::array({
                 json{{"from", "__start__"}, {"to", "entry"}},
                 json{{"from", "entry"}, {"to", "middle"}},
                 json{{"from", "middle"}, {"to", "exit"}},
                 json{{"from", "exit"}, {"to", "__end__"}},
             })},
            {"interrupt_before", json::array({"middle"})},
            {"interrupt_after", json::array({"middle"})},
        };

        auto sql_store = std::make_shared<SqliteCheckpointStore>(dir.file("hitl_fork.sqlite"));
        auto mem_store = std::make_shared<InMemoryCheckpointStore>();
        auto sql_eng   = build_test_engine(hitl_graph, sql_store, sql_reg);
        auto mem_eng   = build_test_engine(hitl_graph, mem_store, mem_reg);

        const std::string main_tid   = "hitl-main";
        const std::string branch_tid = "hitl-branch";
        RunConfig         cfg;
        cfg.thread_id = main_tid;

        const auto sql_p1 = sql_eng->run(cfg);
        const auto mem_p1 = mem_eng->run(cfg);
        ASSERT_TRUE(sql_p1.interrupted);
        ASSERT_TRUE(mem_p1.interrupted);
        EXPECT_EQ(sql_p1.interrupt_node, "middle");
        EXPECT_EQ(mem_p1.interrupt_node, "middle");

        const auto sql_p2 = sql_eng->resume(main_tid);
        const auto mem_p2 = mem_eng->resume(main_tid);
        ASSERT_TRUE(sql_p2.interrupted);
        ASSERT_TRUE(mem_p2.interrupted);
        EXPECT_EQ(sql_p2.interrupt_node, "middle");
        EXPECT_EQ(mem_p2.interrupt_node, "middle");

        const std::string sql_fork_id = sql_eng->fork(main_tid, branch_tid, sql_p2.checkpoint_id);
        const std::string mem_fork_id = mem_eng->fork(main_tid, branch_tid, mem_p2.checkpoint_id);
        ASSERT_FALSE(sql_fork_id.empty());
        ASSERT_FALSE(mem_fork_id.empty());

        const auto sql_p3 = sql_eng->resume(main_tid, json("yes"));
        const auto mem_p3 = mem_eng->resume(main_tid, json("yes"));
        ASSERT_TRUE(sql_p3.interrupted);
        ASSERT_TRUE(mem_p3.interrupted);

        const auto sql_main_done = sql_eng->resume(main_tid);
        const auto mem_main_done = mem_eng->resume(main_tid);
        ASSERT_FALSE(sql_main_done.interrupted);
        ASSERT_FALSE(mem_main_done.interrupted);
        EXPECT_EQ(sql_main_done.output, mem_main_done.output);
        EXPECT_EQ(sql_main_done.execution_trace, mem_main_done.execution_trace);

        const auto sql_b_p3 = sql_eng->resume(branch_tid, json("no"));
        const auto mem_b_p3 = mem_eng->resume(branch_tid, json("no"));
        ASSERT_TRUE(sql_b_p3.interrupted);
        ASSERT_TRUE(mem_b_p3.interrupted);

        const auto sql_branch_done = sql_eng->resume(branch_tid);
        const auto mem_branch_done = mem_eng->resume(branch_tid);
        ASSERT_FALSE(sql_branch_done.interrupted);
        ASSERT_FALSE(mem_branch_done.interrupted);
        EXPECT_EQ(sql_branch_done.output, mem_branch_done.output);
        EXPECT_EQ(sql_branch_done.execution_trace, mem_branch_done.execution_trace);

        const auto sql_main_cps   = sql_store->list(main_tid, 100);
        const auto mem_main_cps   = mem_store->list(main_tid, 100);
        const auto sql_branch_cps = sql_store->list(branch_tid, 100);
        const auto mem_branch_cps = mem_store->list(branch_tid, 100);
        expect_checkpoint_histories_equivalent(sql_main_cps, mem_main_cps);
        expect_checkpoint_histories_equivalent(
            sql_branch_cps, mem_branch_cps, sql_p2.checkpoint_id, mem_p2.checkpoint_id);

        for (const auto& cp : sql_main_cps) EXPECT_TRUE(sql_store->get_writes(main_tid, cp.id).empty());
        for (const auto& cp : sql_branch_cps) {
            EXPECT_TRUE(sql_store->get_writes(branch_tid, cp.id).empty());
        }
    }

    // Released 0.16.0 SQLite fixture reads and resumes unchanged.
    {
        const auto fixture_dir    = std::filesystem::path(NEOGRAPH_RELEASED_FIXTURE_DIR) / "0.16.0";
        const auto fixture_sqlite = fixture_dir / "checkpoints.sqlite";
        const auto manifest_json  = json::parse(read_binary_file(fixture_dir / "manifest.json"));
        const std::string before_fixture_bytes = read_binary_file(fixture_sqlite);

        const std::string copied_path = dir.file("released_0_16_0_copy.sqlite");
        std::filesystem::copy_file(
            fixture_sqlite, copied_path, std::filesystem::copy_options::overwrite_existing);

        const auto&       expected         = manifest_json.at("checkpoints");
        const std::string released_thread  = expected.at("thread_id").get<std::string>();
        const auto&       released_graph   = expected.at("graph");
        const auto&       recorded_cps     = expected.at("checkpoints_newest_first");

        struct ReleasedCounts {
            std::atomic<int> prep{0}, approve_asked{0}, approve_answered{0}, finish{0};
        } counts;

        class ReleasedPrep final : public GraphNode {
        public:
            explicit ReleasedPrep(std::atomic<int>& counter) : counter_(counter) {}
            asio::awaitable<NodeOutput> run(NodeInput in) override {
                ++counter_;
                NodeOutput out;
                out.writes.push_back(
                    ChannelWrite{"note", json("prepared:" + in.state.get("seed").get<std::string>())});
                out.writes.push_back(ChannelWrite{"trace", json::array({"prep"})});
                co_return out;
            }
            std::string get_name() const override { return "prep"; }
        private:
            std::atomic<int>& counter_;
        };
        class ReleasedApprove final : public GraphNode {
        public:
            ReleasedApprove(std::atomic<int>& asked, std::atomic<int>& answered)
                : asked_(asked), answered_(answered) {}
            asio::awaitable<NodeOutput> run(NodeInput in) override {
                if (!in.ctx.resume_value) {
                    ++asked_;
                    throw NodeInterrupt("needs approval", json{{"question", "ship it?"}});
                }
                ++answered_;
                NodeOutput out;
                out.writes.push_back(ChannelWrite{"answer", *in.ctx.resume_value});
                out.writes.push_back(ChannelWrite{"trace", json::array({"approve"})});
                co_return out;
            }
            std::string get_name() const override { return "approve"; }
        private:
            std::atomic<int>& asked_;
            std::atomic<int>& answered_;
        };
        class ReleasedFinish final : public GraphNode {
        public:
            explicit ReleasedFinish(std::atomic<int>& counter) : counter_(counter) {}
            asio::awaitable<NodeOutput> run(NodeInput) override {
                ++counter_;
                NodeOutput out;
                out.writes.push_back(ChannelWrite{"result", json("done")});
                out.writes.push_back(ChannelWrite{"trace", json::array({"finish"})});
                co_return out;
            }
            std::string get_name() const override { return "finish"; }
        private:
            std::atomic<int>& counter_;
        };

        GraphRegistry released_registry(GraphRegistry::Fallback::BuiltinsOnly);
        released_registry.register_type(
            released_graph.at("nodes").at("prep").at("type").get<std::string>(),
            [&counts](const std::string&, const json&, const NodeContext&) {
                return std::make_unique<ReleasedPrep>(counts.prep);
            },
            json{{"type", "object"}});
        released_registry.register_type(
            released_graph.at("nodes").at("approve").at("type").get<std::string>(),
            [&counts](const std::string&, const json&, const NodeContext&) {
                return std::make_unique<ReleasedApprove>(counts.approve_asked, counts.approve_answered);
            },
            json{{"type", "object"}});
        released_registry.register_type(
            released_graph.at("nodes").at("finish").at("type").get<std::string>(),
            [&counts](const std::string&, const json&, const NodeContext&) {
                return std::make_unique<ReleasedFinish>(counts.finish);
            },
            json{{"type", "object"}});

        auto store = std::make_shared<SqliteCheckpointStore>(copied_path);
        const auto listed = store->list(released_thread, 100);
        ASSERT_EQ(listed.size(), recorded_cps.size());
        for (std::size_t i = 0; i < listed.size(); ++i) {
            EXPECT_EQ(listed[i].id, recorded_cps[i].at("id").get<std::string>());
            EXPECT_EQ(listed[i].parent_id, recorded_cps[i].at("parent_id").get<std::string>());
            EXPECT_EQ(listed[i].interrupt_phase,
                      parse_phase_name(recorded_cps[i].at("interrupt_phase").get<std::string>()));
            EXPECT_EQ(listed[i].step, recorded_cps[i].at("step").get<std::int64_t>());
            EXPECT_EQ(listed[i].current_node, recorded_cps[i].at("current_node").get<std::string>());
            EXPECT_EQ(listed[i].next_nodes,
                      recorded_cps[i].at("next_nodes").get<std::vector<std::string>>());
            EXPECT_EQ(listed[i].schema_version,
                      recorded_cps[i].at("schema_version").get<std::uint32_t>());
            EXPECT_EQ(listed[i].channel_values, recorded_cps[i].at("channel_values"));
        }

        EngineConfig engine_cfg;
        engine_cfg.checkpoint_store = store;
        engine_cfg.stderr_notices   = false;
        auto engine = GraphEngine::build(
            released_graph, std::move(engine_cfg), EngineResources{{}, released_registry.snapshot()});

        const auto done = engine->resume(released_thread, json{{"approved", true}});
        ASSERT_FALSE(done.interrupted);
        EXPECT_EQ(done.output.at("channels").at("answer").at("value"), (json{{"approved", true}}));
        EXPECT_EQ(done.output.at("channels").at("result").at("value"), json("done"));
        EXPECT_EQ(done.output.at("channels").at("note").at("value"), json("prepared:fixture"));
        EXPECT_EQ(done.output.at("channels").at("trace").at("value"),
                  (json::array({"prep", "approve", "finish"})));
        EXPECT_EQ(counts.prep.load(), 0);
        EXPECT_EQ(counts.approve_asked.load(), 0);
        EXPECT_EQ(counts.approve_answered.load(), 1);
        EXPECT_EQ(counts.finish.load(), 1);
        EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store),
                  2 * expected_step_commits(StepStructure{1, 0, 0, true, false}));
        for (const auto& cp : store->list(released_thread, 100)) {
            EXPECT_TRUE(store->get_writes(released_thread, cp.id).empty());
        }
        EXPECT_EQ(read_binary_file(fixture_sqlite), before_fixture_bytes);
    }
}

TEST(StepCommitFailureReplay, ProcessFailureAfterSingleTaskNodePreservesPendingWriteAndReplaysOnResume) {
    const test_support::UniqueTempDir dir("neograph-step-commit-fail-replay-");

    // 1. Routing condition throws once after single-task node finishes.
    {
        auto       recorder   = std::make_shared<RunRecorder>();
        auto       registry   = make_step_commit_registry(recorder);
        const auto throw_once = std::make_shared<std::atomic<bool>>(false);
        registry.register_condition(
            "step_commit.route_after_middle",
            [throw_once](const GraphState&) -> std::string {
                if (throw_once->exchange(false)) {
                    throw std::runtime_error("routing failure after middle");
                }
                return "proceed";
            },
            ConditionSpec{{"proceed", "stop"}, false});

        const json routed_chain = {
            {"schema_version", 1},
            {"name", "step_commit_routed_chain"},
            {"channels", json{{"log", json{{"reducer", "append"}, {"initial", json::array()}}}}},
            {"nodes",
             json{
                 {"entry", json{{"type", "step_commit.node"}, {"label", "entry"}}},
                 {"middle", json{{"type", "step_commit.node"}, {"label", "middle"}}},
                 {"exit", json{{"type", "step_commit.node"}, {"label", "exit"}}},
             }},
            {"edges",
             json::array({
                 json{{"from", "__start__"}, {"to", "entry"}},
                 json{{"from", "entry"}, {"to", "middle"}},
                 json{{"from", "exit"}, {"to", "__end__"}},
             })},
            {"conditional_edges",
             json::array({json{{"from", "middle"},
                               {"condition", "step_commit.route_after_middle"},
                               {"routes", json{{"proceed", "exit"}, {"stop", "__end__"}}}}})},
        };

        // Uninterrupted happy path takes 1 commit per step.
        {
            auto ref_store  = std::make_shared<SqliteCheckpointStore>(dir.file("route_ref.sqlite"));
            auto ref_engine = build_test_engine(routed_chain, ref_store, registry);
            RunConfig cfg;
            cfg.thread_id = "route-ref";
            const auto res = ref_engine->run(cfg);
            EXPECT_FALSE(res.interrupted);
            EXPECT_EQ(raw_log_entries(res.output),
                      (std::vector<std::string>{"entry", "middle", "exit"}));
            EXPECT_EQ(StoreTestAccess::committed_write_transactions(*ref_store),
                      expected_step_commits(StepStructure{1, 0, 0, false, false}) +
                          2 * expected_step_commits(StepStructure{1, 0, 0, true, false}));
        }

        const std::string db_path   = dir.file("route_fail.sqlite");
        const std::string thread_id = "route-fail";
        recorder->reset_counts();
        throw_once->store(true);
        {
            auto store  = std::make_shared<SqliteCheckpointStore>(db_path);
            auto engine = build_test_engine(routed_chain, store, registry);
            RunConfig cfg;
            cfg.thread_id = thread_id;
            EXPECT_THROW((void)engine->run(cfg), std::runtime_error);
            EXPECT_EQ(recorder->count_of("entry"), 1u);
            EXPECT_EQ(recorder->count_of("middle"), 1u);
            EXPECT_EQ(recorder->count_of("exit"), 0u);
            EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store),
                      expected_step_commits(StepStructure{1, 0, 0, false, false}) +
                          std::size_t{1});
        }

        recorder->reset_counts();
        auto       reopened = std::make_shared<SqliteCheckpointStore>(db_path);
        const auto latest   = reopened->load_latest(thread_id);
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->step, 0);
        EXPECT_EQ(latest->current_node, "entry");
        const auto pending = reopened->get_writes(thread_id, latest->id);
        ASSERT_EQ(pending.size(), 1u);
        EXPECT_EQ(pending[0].node_name, "middle");

        auto       resumed_engine = build_test_engine(routed_chain, reopened, registry);
        const auto resumed        = resumed_engine->resume(thread_id);
        EXPECT_FALSE(resumed.interrupted);
        EXPECT_EQ(recorder->count_of("entry"), 0u);
        EXPECT_EQ(recorder->count_of("middle"), 0u);
        EXPECT_EQ(recorder->count_of("exit"), 1u);
        EXPECT_EQ(raw_log_entries(resumed.output),
                  (std::vector<std::string>{"entry", "middle", "exit"}));
        EXPECT_EQ(StoreTestAccess::committed_write_transactions(*reopened),
                  2 * expected_step_commits(StepStructure{1, 0, 0, true, false}));
        for (const auto& cp : reopened->list(thread_id)) {
            EXPECT_TRUE(reopened->get_writes(thread_id, cp.id).empty());
        }
    }

    // 2a. SQLite step commit fails once via WriteGuard after single-task node finishes.
    {
        auto              recorder  = std::make_shared<RunRecorder>();
        const auto        registry  = make_step_commit_registry(recorder);
        const json        graph     = make_chain_graph(3);
        const std::string db_path   = dir.file("save_fail.sqlite");
        const std::string thread_id = "save-fail";

        {
            auto write_calls = std::make_shared<std::atomic<std::size_t>>(0);
            // The store without its commit queue, whose write transactions are counted below (with the queue, the
            // default, the transaction of a refused write commits without it and is counted too).
            auto sql_store   = std::make_shared<SqliteCheckpointStore>(
                db_path, std::chrono::seconds(5),
                [write_calls](sqlite3*, const std::string&) {
                    if (write_calls->fetch_add(1) + 1u == 2u) {
                        throw std::runtime_error("transient sqlite save failure");
                    }
                },
                SqliteCheckpointStore::RaiseGuard{}, SqliteCheckpointStore::CommitQueueOptions::off());
            auto engine = build_test_engine(graph, sql_store, registry);
            RunConfig cfg;
            cfg.thread_id = thread_id;
            EXPECT_THROW((void)engine->run(cfg), std::runtime_error);
            EXPECT_EQ(recorder->count_of("entry"), 1u);
            EXPECT_EQ(recorder->count_of("middle"), 1u);
            EXPECT_EQ(recorder->count_of("exit"), 0u);
            EXPECT_EQ(StoreTestAccess::committed_write_transactions(*sql_store),
                      expected_step_commits(StepStructure{1, 0, 0, false, false}) +
                          std::size_t{1});
        }

        recorder->reset_counts();
        auto       reopened = std::make_shared<SqliteCheckpointStore>(db_path);
        const auto latest   = reopened->load_latest(thread_id);
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->step, 0);
        EXPECT_EQ(latest->current_node, "entry");
        const auto pending = reopened->get_writes(thread_id, latest->id);
        ASSERT_EQ(pending.size(), 1u);
        EXPECT_EQ(pending[0].node_name, "middle");

        auto       resumed_engine = build_test_engine(graph, reopened, registry);
        const auto resumed        = resumed_engine->resume(thread_id);
        EXPECT_FALSE(resumed.interrupted);
        EXPECT_EQ(recorder->count_of("entry"), 0u);
        EXPECT_EQ(recorder->count_of("middle"), 0u);
        EXPECT_EQ(recorder->count_of("exit"), 1u);
        EXPECT_EQ(raw_log_entries(resumed.output),
                  (std::vector<std::string>{"entry", "middle", "exit"}));
        EXPECT_EQ(StoreTestAccess::committed_write_transactions(*reopened),
                  2 * expected_step_commits(StepStructure{1, 0, 0, true, false}));
        for (const auto& cp : reopened->list(thread_id)) {
            EXPECT_TRUE(reopened->get_writes(thread_id, cp.id).empty());
        }
    }

    // 2b. Fenced SQLite step commit fails once via BeforeWriteHook after single-task node finishes.
    {
        auto                       recorder  = std::make_shared<RunRecorder>();
        const auto                 registry  = make_step_commit_registry(recorder);
        const json                 graph     = make_chain_graph(3);
        const std::string          db_path   = dir.file("fenced_save_fail.sqlite");
        const std::string          thread_id = "fenced-save-fail";
        const CheckpointWriteFence fence{"scope-fail-replay", "run-1", 1};

        {
            auto sql_store = std::make_shared<SqliteCheckpointStore>(db_path);
            auto hook_calls = std::make_shared<std::atomic<std::size_t>>(0);
            sql_store->set_before_write_hook(
                [hook_calls](const std::string&, const CheckpointWriteFence&) {
                    if (hook_calls->fetch_add(1) + 1u == 2u) {
                        throw std::runtime_error("transient fenced step commit failure");
                    }
                });
            auto fenced = std::make_shared<FencedCheckpointStore>(sql_store, fence);
            auto engine = build_test_engine(graph, fenced, registry);
            RunConfig cfg;
            cfg.thread_id = thread_id;
            EXPECT_THROW((void)engine->run(cfg), std::runtime_error);
            EXPECT_EQ(recorder->count_of("entry"), 1u);
            EXPECT_EQ(recorder->count_of("middle"), 1u);
            EXPECT_EQ(recorder->count_of("exit"), 0u);
            EXPECT_EQ(StoreTestAccess::committed_write_transactions(*sql_store),
                      expected_step_commits(StepStructure{1, 0, 0, false, false}) +
                          std::size_t{1});
        }

        recorder->reset_counts();
        auto       reopened = std::make_shared<SqliteCheckpointStore>(db_path);
        const auto latest   = reopened->load_latest(thread_id);
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->step, 0);
        EXPECT_EQ(latest->current_node, "entry");
        const auto pending = reopened->get_writes(thread_id, latest->id);
        ASSERT_EQ(pending.size(), 1u);
        EXPECT_EQ(pending[0].node_name, "middle");

        auto       fenced_reopened = std::make_shared<FencedCheckpointStore>(reopened, fence);
        auto       resumed_engine  = build_test_engine(graph, fenced_reopened, registry);
        const auto resumed         = resumed_engine->resume(thread_id);
        EXPECT_FALSE(resumed.interrupted);
        EXPECT_EQ(recorder->count_of("entry"), 0u);
        EXPECT_EQ(recorder->count_of("middle"), 0u);
        EXPECT_EQ(recorder->count_of("exit"), 1u);
        EXPECT_EQ(raw_log_entries(resumed.output),
                  (std::vector<std::string>{"entry", "middle", "exit"}));
        EXPECT_EQ(StoreTestAccess::committed_write_transactions(*reopened),
                  2 * expected_step_commits(StepStructure{1, 0, 0, true, false}));
        for (const auto& cp : reopened->list(thread_id)) {
            EXPECT_TRUE(reopened->get_writes(thread_id, cp.id).empty());
        }
    }

    // 3. Stream callback (VALUES) throws after single-task node finishes.
    {
        auto              recorder  = std::make_shared<RunRecorder>();
        const auto        registry  = make_step_commit_registry(recorder);
        const json        graph     = make_chain_graph(3);
        const std::string db_path   = dir.file("stream_values_fail.sqlite");
        const std::string thread_id = "stream-values-fail";

        {
            auto store  = std::make_shared<SqliteCheckpointStore>(db_path);
            auto engine = build_test_engine(graph, store, registry);
            RunConfig cfg;
            cfg.thread_id   = thread_id;
            cfg.stream_mode = StreamMode::VALUES;
            std::size_t values_seen = 0;
            EXPECT_THROW(
                (void)engine->run_stream(cfg, [&](const GraphEvent& ev) {
                    if (ev.type == GraphEvent::Type::CHANNEL_WRITE && ++values_seen == 2u) {
                        throw std::runtime_error("stream values failure after middle");
                    }
                }),
                std::runtime_error);
            EXPECT_EQ(recorder->count_of("entry"), 1u);
            EXPECT_EQ(recorder->count_of("middle"), 1u);
            EXPECT_EQ(recorder->count_of("exit"), 0u);
            EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store),
                      expected_step_commits(StepStructure{1, 0, 0, false, false}) +
                          std::size_t{1});
        }

        recorder->reset_counts();
        auto       reopened = std::make_shared<SqliteCheckpointStore>(db_path);
        const auto latest   = reopened->load_latest(thread_id);
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->step, 0);
        const auto pending = reopened->get_writes(thread_id, latest->id);
        ASSERT_EQ(pending.size(), 1u);
        EXPECT_EQ(pending[0].node_name, "middle");

        auto       resumed_engine = build_test_engine(graph, reopened, registry);
        const auto resumed        = resumed_engine->resume(thread_id);
        EXPECT_FALSE(resumed.interrupted);
        EXPECT_EQ(recorder->count_of("entry"), 0u);
        EXPECT_EQ(recorder->count_of("middle"), 0u);
        EXPECT_EQ(recorder->count_of("exit"), 1u);
        EXPECT_EQ(raw_log_entries(resumed.output),
                  (std::vector<std::string>{"entry", "middle", "exit"}));
        for (const auto& cp : reopened->list(thread_id)) {
            EXPECT_TRUE(reopened->get_writes(thread_id, cp.id).empty());
        }
    }

    // 4. Stream callback (EVENTS / NODE_END) throws after single-task node finishes.
    {
        auto              recorder  = std::make_shared<RunRecorder>();
        const auto        registry  = make_step_commit_registry(recorder);
        const json        graph     = make_chain_graph(3);
        const std::string db_path   = dir.file("stream_events_fail.sqlite");
        const std::string thread_id = "stream-events-fail";

        {
            auto store  = std::make_shared<SqliteCheckpointStore>(db_path);
            auto engine = build_test_engine(graph, store, registry);
            RunConfig cfg;
            cfg.thread_id   = thread_id;
            cfg.stream_mode = StreamMode::EVENTS;
            EXPECT_THROW(
                (void)engine->run_stream(cfg, [&](const GraphEvent& ev) {
                    if (ev.type == GraphEvent::Type::NODE_END && ev.node_name == "middle") {
                        throw std::runtime_error("stream node_end failure after middle");
                    }
                }),
                std::runtime_error);
            EXPECT_EQ(recorder->count_of("entry"), 1u);
            EXPECT_EQ(recorder->count_of("middle"), 1u);
            EXPECT_EQ(recorder->count_of("exit"), 0u);
            EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store),
                      expected_step_commits(StepStructure{1, 0, 0, false, false}) +
                          std::size_t{1});
        }

        recorder->reset_counts();
        auto       reopened = std::make_shared<SqliteCheckpointStore>(db_path);
        const auto latest   = reopened->load_latest(thread_id);
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->step, 0);
        const auto pending = reopened->get_writes(thread_id, latest->id);
        ASSERT_EQ(pending.size(), 1u);
        EXPECT_EQ(pending[0].node_name, "middle");

        auto       resumed_engine = build_test_engine(graph, reopened, registry);
        const auto resumed        = resumed_engine->resume(thread_id);
        EXPECT_FALSE(resumed.interrupted);
        EXPECT_EQ(recorder->count_of("entry"), 0u);
        EXPECT_EQ(recorder->count_of("middle"), 0u);
        EXPECT_EQ(recorder->count_of("exit"), 1u);
        EXPECT_EQ(raw_log_entries(resumed.output),
                  (std::vector<std::string>{"entry", "middle", "exit"}));
        for (const auto& cp : reopened->list(thread_id)) {
            EXPECT_TRUE(reopened->get_writes(thread_id, cp.id).empty());
        }
    }
}

// ── The store's own capability decides the one-task shortcut ─────────────────

namespace {

// A host store that keeps its data in a private in-memory store and records the
// write operations the engine sends it. It does not override commit_step, so it
// gets the default sequence of save and clear_writes.
class RecordingHostStore : public CheckpointStore {
public:
    std::vector<std::string> calls() const {
        std::lock_guard lock(mutex_);
        return calls_;
    }

    void save(const Checkpoint& cp) override { inner_->save(cp); }
    asio::awaitable<void> save_async(const Checkpoint& cp) override {
        note("save_async");
        inner_->save(cp);
        co_return;
    }
    std::optional<Checkpoint> load_latest(const std::string& thread_id) override {
        return inner_->load_latest(thread_id);
    }
    std::optional<Checkpoint> load_by_id(const std::string& id) override {
        return inner_->load_by_id(id);
    }
    std::vector<Checkpoint> list(const std::string& thread_id, int limit) override {
        return inner_->list(thread_id, limit);
    }
    void delete_thread(const std::string& thread_id) override { inner_->delete_thread(thread_id); }
    bool requires_managed_budget(const std::string&) override { return false; }
    asio::awaitable<bool> requires_managed_budget_async(std::string) override { co_return false; }

    void put_writes(const std::string& thread_id, const std::string& parent_checkpoint_id,
                    const PendingWrite& write) override {
        inner_->put_writes(thread_id, parent_checkpoint_id, write);
    }
    asio::awaitable<void> put_writes_async(const std::string& thread_id,
                                           const std::string& parent_checkpoint_id,
                                           const PendingWrite& write) override {
        note("put_writes_async");
        inner_->put_writes(thread_id, parent_checkpoint_id, write);
        co_return;
    }
    std::vector<PendingWrite> get_writes(const std::string& thread_id,
                                         const std::string& parent_checkpoint_id) override {
        return inner_->get_writes(thread_id, parent_checkpoint_id);
    }
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id) override {
        inner_->clear_writes(thread_id, parent_checkpoint_id);
    }
    asio::awaitable<void> clear_writes_async(const std::string& thread_id,
                                             const std::string& parent_checkpoint_id) override {
        note("clear_writes_async");
        inner_->clear_writes(thread_id, parent_checkpoint_id);
        co_return;
    }

protected:
    void note(std::string op) {
        std::lock_guard lock(mutex_);
        calls_.push_back(std::move(op));
    }
    std::shared_ptr<InMemoryCheckpointStore> inner_ = std::make_shared<InMemoryCheckpointStore>();

private:
    mutable std::mutex       mutex_;
    std::vector<std::string> calls_;
};

// A host store that reports the capability and commits a step in one operation.
class AtomicHostStore final : public RecordingHostStore {
public:
    using CheckpointStore::commit_step;
    using CheckpointStore::commit_step_async;

    bool commits_step_atomically() const noexcept override { return true; }

    void commit_step(const Checkpoint& checkpoint,
                     const std::shared_ptr<OwnedManagedBudgetLease>& lease,
                     const std::string& clear_writes_parent_id) override {
        note("commit_step");
        inner_->commit_step(checkpoint, lease, clear_writes_parent_id);
    }
    asio::awaitable<void> commit_step_async(Checkpoint checkpoint,
                                            std::shared_ptr<OwnedManagedBudgetLease> lease,
                                            std::string clear_writes_parent_id) override {
        note("commit_step_async");
        co_await inner_->commit_step_async(std::move(checkpoint), std::move(lease),
                                           std::move(clear_writes_parent_id));
    }
};

}  // namespace

TEST(StepCommitCapability, HostStoreReportingTheCapabilityGetsTheOneTaskShortcutAndOthersKeepTheirCalls) {
    auto       recorder = std::make_shared<RunRecorder>();
    const auto registry = make_step_commit_registry(recorder);

    for (const std::size_t chain_len : {std::size_t{2}, std::size_t{4}}) {
        SCOPED_TRACE("chain_" + std::to_string(chain_len));
        const auto graph = make_chain_graph(chain_len);

        // A plain store keeps today's sequence: the first step saves; every later
        // step records its pending write, saves its checkpoint, then clears.
        auto plain = std::make_shared<RecordingHostStore>();
        RunConfig plain_cfg;
        plain_cfg.thread_id = "capability-plain";
        const auto plain_res = build_test_engine(graph, plain, registry)->run(plain_cfg);
        ASSERT_FALSE(plain_res.interrupted);
        std::vector<std::string> plain_expected{"save_async"};
        for (std::size_t s = 1; s < chain_len; ++s) {
            plain_expected.insert(plain_expected.end(),
                                  {"put_writes_async", "save_async", "clear_writes_async"});
        }
        EXPECT_EQ(plain->calls(), plain_expected);

        // A store that reports the capability gets one commit_step per step and no
        // pending write for a step of one task.
        auto atomic = std::make_shared<AtomicHostStore>();
        RunConfig atomic_cfg;
        atomic_cfg.thread_id = "capability-atomic";
        const auto atomic_res = build_test_engine(graph, atomic, registry)->run(atomic_cfg);
        ASSERT_FALSE(atomic_res.interrupted);
        EXPECT_EQ(atomic->calls(), std::vector<std::string>(chain_len, "commit_step_async"));

        EXPECT_EQ(raw_log_entries(atomic_res.output), raw_log_entries(plain_res.output));
        for (const auto& cp : atomic->list(atomic_cfg.thread_id, 100)) {
            EXPECT_TRUE(atomic->get_writes(atomic_cfg.thread_id, cp.id).empty());
        }
    }
}

TEST(StepCommitCapability, WrappersOverTheSqliteStoreCommitEachStepOnceLikeTheDirectStore) {
    const test_support::UniqueTempDir dir("neograph-step-commit-wrappers-");
    auto                              recorder = std::make_shared<RunRecorder>();
    const auto                        registry = make_step_commit_registry(recorder);

    for (const std::size_t chain_len : {std::size_t{2}, std::size_t{4}}) {
        SCOPED_TRACE("chain_" + std::to_string(chain_len));
        const auto graph = make_chain_graph(chain_len);

        std::size_t expected_total = expected_step_commits(StepStructure{1, 0, 0, false, false});
        for (std::size_t s = 1; s < chain_len; ++s) {
            expected_total += expected_step_commits(StepStructure{1, 0, 0, true, false});
        }

        auto direct = std::make_shared<SqliteCheckpointStore>(
            dir.file("direct_" + std::to_string(chain_len) + ".sqlite"));
        RunConfig direct_cfg;
        direct_cfg.thread_id = "wrapper-direct";
        const auto direct_res = build_test_engine(graph, direct, registry)->run(direct_cfg);
        ASSERT_FALSE(direct_res.interrupted);
        ASSERT_EQ(StoreTestAccess::committed_write_transactions(*direct), expected_total);

        // Behind the tenant wrapper.
        auto scoped_backend = std::make_shared<SqliteCheckpointStore>(
            dir.file("scoped_" + std::to_string(chain_len) + ".sqlite"));
        auto scoped = std::make_shared<tenant::ScopedCheckpointStore>(
            tenant::TenantScope{"tenant-a", "scope-a"}, scoped_backend);
        RunConfig scoped_cfg;
        scoped_cfg.thread_id = "wrapper-scoped";
        const auto scoped_res = build_test_engine(graph, scoped, registry)->run(scoped_cfg);
        ASSERT_FALSE(scoped_res.interrupted);
        EXPECT_EQ(StoreTestAccess::committed_write_transactions(*scoped_backend), expected_total);
        EXPECT_EQ(raw_log_entries(scoped_res.output), raw_log_entries(direct_res.output));
        EXPECT_EQ(scoped->list(scoped_cfg.thread_id).size(), chain_len);
        for (const auto& cp : scoped->list(scoped_cfg.thread_id)) {
            EXPECT_TRUE(scoped->get_writes(scoped_cfg.thread_id, cp.id).empty());
        }

        // Behind the fence wrapper.
        auto fenced_backend = std::make_shared<SqliteCheckpointStore>(
            dir.file("fenced_" + std::to_string(chain_len) + ".sqlite"));
        auto fenced = std::make_shared<FencedCheckpointStore>(
            fenced_backend, "scope-a", "run-a", std::uint64_t{1});
        RunConfig fenced_cfg;
        fenced_cfg.thread_id = "wrapper-fenced";
        const auto fenced_res = build_test_engine(graph, fenced, registry)->run(fenced_cfg);
        ASSERT_FALSE(fenced_res.interrupted);
        EXPECT_EQ(StoreTestAccess::committed_write_transactions(*fenced_backend), expected_total);
        EXPECT_EQ(raw_log_entries(fenced_res.output), raw_log_entries(direct_res.output));
    }
}

namespace {
class DerivedSqliteStore final : public SqliteCheckpointStore {
public:
    DerivedSqliteStore() : SqliteCheckpointStore(":memory:") {}
};
}  // namespace

TEST(StepCommitCapability, EachStoreAndWrapperReportsTheCapabilityOfTheStoreItCommitsThrough) {
    auto sqlite  = std::make_shared<SqliteCheckpointStore>(":memory:");
    auto derived = std::make_shared<DerivedSqliteStore>();
    auto memory  = std::make_shared<InMemoryCheckpointStore>();
    auto plain   = std::make_shared<RecordingHostStore>();
    auto atomic  = std::make_shared<AtomicHostStore>();
    const tenant::TenantScope scope{"tenant-a", "scope-a"};

    EXPECT_TRUE(sqlite->commits_step_atomically());
    EXPECT_FALSE(derived->commits_step_atomically());
    EXPECT_FALSE(memory->commits_step_atomically());
    EXPECT_FALSE(plain->commits_step_atomically());
    EXPECT_TRUE(atomic->commits_step_atomically());

    EXPECT_TRUE(tenant::ScopedCheckpointStore(scope, sqlite).commits_step_atomically());
    EXPECT_FALSE(tenant::ScopedCheckpointStore(scope, derived).commits_step_atomically());
    EXPECT_FALSE(tenant::ScopedCheckpointStore(scope, plain).commits_step_atomically());
    EXPECT_TRUE(tenant::ScopedCheckpointStore(scope, atomic).commits_step_atomically());

    EXPECT_TRUE(FencedCheckpointStore(sqlite, "scope-a", "run-a", 1).commits_step_atomically());
    EXPECT_FALSE(FencedCheckpointStore(derived, "scope-a", "run-a", 1).commits_step_atomically());
    EXPECT_FALSE(FencedCheckpointStore(plain, "scope-a", "run-a", 1).commits_step_atomically());
    auto scoped_sqlite = std::make_shared<tenant::ScopedCheckpointStore>(scope, sqlite);
    EXPECT_TRUE(
        FencedCheckpointStore(scoped_sqlite, "scope-a", "run-a", 1).commits_step_atomically());
}

// ── The engine knows whether the step's commit returned ──────────────────────

TEST(StepCommitFailureFact, ASiblingCommitOnTheSameParentDoesNotHideTheFinishedNodeOfAFailedCommit) {
    const test_support::UniqueTempDir dir("neograph-step-commit-sibling-");
    auto                              recorder  = std::make_shared<RunRecorder>();
    const auto                        registry  = make_step_commit_registry(recorder);
    const json                        graph     = make_chain_graph(3, true, false);
    const std::string                 db_path   = dir.file("sibling.sqlite");
    const std::string                 thread_id = "sibling-thread";

    auto store = std::make_shared<SqliteCheckpointStore>(db_path);
    RunConfig cfg;
    cfg.thread_id = thread_id;
    // The pause after the middle node leaves the parent both resumes start from.
    ASSERT_TRUE(build_test_engine(graph, store, registry)->run(cfg).interrupted);
    const auto parent = store->load_latest(thread_id);
    ASSERT_TRUE(parent.has_value());

    auto engine_a = build_test_engine(graph, store, registry);
    auto engine_b = build_test_engine(graph, store, registry);
    recorder->reset_counts();

    // While the second resume runs its node, the first resume from the same
    // parent commits a sibling with the same step, parent and phase. The second
    // resume's own commit is then refused before it is durable.
    std::atomic<bool> sibling_started{false};
    std::atomic<bool> refuse_next_write{false};
    recorder->set_invocation_hook([&](int, const std::string& node) {
        if (node != "exit" || sibling_started.exchange(true)) return;
        const auto sibling = engine_a->resume(thread_id);
        EXPECT_FALSE(sibling.interrupted);
        refuse_next_write.store(true);
    });
    store->set_before_write_hook([&](const std::string&, const CheckpointWriteFence&) {
        if (refuse_next_write.exchange(false)) {
            throw std::runtime_error("step commit refused before it was durable");
        }
    });
    EXPECT_THROW((void)engine_b->resume(thread_id), std::runtime_error);
    store->set_before_write_hook({});
    recorder->set_invocation_hook({});
    EXPECT_EQ(recorder->count_of("exit"), 2u);

    auto reopened = std::make_shared<SqliteCheckpointStore>(db_path);
    const auto pending = reopened->get_writes(thread_id, parent->id);
    ASSERT_EQ(pending.size(), 1u);
    EXPECT_EQ(pending[0].node_name, "exit");
    EXPECT_TRUE(pending[0].task_id.ends_with(":exit")) << pending[0].task_id;

    // A later resume continues after the sibling and does not enter the node.
    recorder->reset_counts();
    const auto third = build_test_engine(graph, reopened, registry)->resume(thread_id);
    EXPECT_FALSE(third.interrupted);
    EXPECT_EQ(recorder->count_of("exit"), 0u);
}

TEST(StepCommitFailureFact, AHookThatFailsAfterTheCommitLeavesTheStepCommittedWithoutPendingWrites) {
    const test_support::UniqueTempDir dir("neograph-step-commit-hook-fail-");
    auto                              recorder  = std::make_shared<RunRecorder>();
    const auto                        registry  = make_step_commit_registry(recorder);
    const json                        graph     = make_chain_graph(3);
    const std::string                 db_path   = dir.file("hook_fail.sqlite");
    const std::string                 thread_id = "hook-fail-thread";
    RunMetadata                       meta;
    meta.owner_scope = "scope-step-commit-hook-fail";
    meta.run_id      = "run-step-commit-hook-fail";
    meta.trace_id    = "trace-step-commit-hook-fail";

    {
        auto                         store = std::make_shared<SqliteCheckpointStore>(db_path);
        SqliteCheckpointStore        reader(db_path);
        StepCommitAuditTool          audit_tool;
        std::vector<HookObservation> observations;
        // The hook of the middle step fails after that step's commit returned.
        auto hook_rt = make_checkpoint_hook_runtime(
            audit_tool, reader, observations, [](const HookObservation& observed) {
                if (observed.step == 1) throw std::runtime_error("checkpoint hook failed");
            });
        auto engine = build_test_engine(graph, store, registry, hook_rt);
        RunConfig cfg;
        cfg.thread_id = thread_id;
        EXPECT_ANY_THROW((void)neograph::async::run_sync(engine->run_async(cfg, meta)));
        ASSERT_EQ(observations.size(), 2u);
        EXPECT_TRUE(observations[1].cp_exists);
        EXPECT_EQ(observations[1].parent_writes, std::size_t{0});
    }

    auto reopened = std::make_shared<SqliteCheckpointStore>(db_path);
    const auto latest = reopened->load_latest(thread_id);
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->step, 1);
    EXPECT_EQ(latest->current_node, "middle");
    for (const auto& cp : reopened->list(thread_id)) {
        EXPECT_TRUE(reopened->get_writes(thread_id, cp.id).empty()) << "step " << cp.step;
    }

    recorder->reset_counts();
    const auto resumed = build_test_engine(graph, reopened, registry)->resume(thread_id);
    EXPECT_FALSE(resumed.interrupted);
    EXPECT_EQ(recorder->count_of("middle"), 0u);
    EXPECT_EQ(recorder->count_of("exit"), 1u);
    EXPECT_EQ(raw_log_entries(resumed.output),
              (std::vector<std::string>{"entry", "middle", "exit"}));
}

TEST(StepCommitFailureFact, AFailedPendingWriteSaveIsReportedTogetherWithTheStepFailure) {
    const test_support::UniqueTempDir dir("neograph-step-commit-double-fail-");
    auto                              recorder = std::make_shared<RunRecorder>();
    const auto                        registry = make_step_commit_registry(recorder);
    auto                              store    = std::make_shared<SqliteCheckpointStore>(dir.file("double.sqlite"));
    auto                              calls    = std::make_shared<std::atomic<std::size_t>>(0);
    // Write 1 is the first step's commit; write 2 is the middle step's commit and
    // write 3 is the save of the finished node's result after that failure.
    store->set_before_write_hook([calls](const std::string&, const CheckpointWriteFence&) {
        const auto n = calls->fetch_add(1) + 1u;
        if (n == 2u) throw std::runtime_error("step commit failed");
        if (n == 3u) throw std::runtime_error("pending write save failed");
    });
    auto engine = build_test_engine(make_chain_graph(3), store, registry);
    RunConfig cfg;
    cfg.thread_id = "double-failure";
    try {
        (void)engine->run(cfg);
        FAIL() << "the run must fail";
    } catch (const std::exception& error) {
        EXPECT_NE(std::string(error.what()).find("pending write save failed"), std::string::npos);
        const auto* nested = dynamic_cast<const std::nested_exception*>(&error);
        ASSERT_NE(nested, nullptr);
        ASSERT_TRUE(nested->nested_ptr() != nullptr);
        try {
            std::rethrow_exception(nested->nested_ptr());
        } catch (const std::exception& original) {
            EXPECT_STREQ(original.what(), "step commit failed");
        }
    }
}

// ── One deferred slot per run, empty parent ids ──────────────────────────────

TEST(StepCommitNestedAttempt, ASubgraphNodeKeepsTheOuterTaskInThePendingWriteOfAFailedOuterCommit) {
    const test_support::UniqueTempDir dir("neograph-step-commit-subgraph-");
    auto                              recorder  = std::make_shared<RunRecorder>();
    const auto                        registry  = make_step_commit_registry(recorder);
    const std::string                 db_path   = dir.file("subgraph.sqlite");
    const std::string                 thread_id = "subgraph-thread";

    // The middle step has exactly one ready node: a subgraph with its own nodes.
    json outer = {
        {"schema_version", 1},
        {"name", "step_commit_outer"},
        {"channels", json{{"log", json{{"reducer", "append"}, {"initial", json::array()}}}}},
        {"nodes",
         json{
             {"entry", json{{"type", "step_commit.node"}, {"label", "entry"}}},
             {"work", json{{"type", "subgraph"}, {"definition", make_chain_graph(4)}}},
             {"exit", json{{"type", "step_commit.node"}, {"label", "exit"}}},
         }},
        {"edges",
         json::array({json{{"from", "__start__"}, {"to", "entry"}},
                      json{{"from", "entry"}, {"to", "work"}},
                      json{{"from", "work"}, {"to", "exit"}},
                      json{{"from", "exit"}, {"to", "__end__"}}})},
    };

    {
        auto store = std::make_shared<SqliteCheckpointStore>(db_path);
        // Refuse the second commit of the outer thread: the commit of the subgraph's step.
        auto outer_writes = std::make_shared<std::atomic<std::size_t>>(0);
        store->set_before_write_hook(
            [outer_writes, thread_id](const std::string& thread, const CheckpointWriteFence&) {
                if (thread != thread_id) return;
                if (outer_writes->fetch_add(1) + 1u == 2u) {
                    throw std::runtime_error("outer step commit refused before it was durable");
                }
            });
        auto engine = build_test_engine(outer, store, registry);
        RunConfig cfg;
        cfg.thread_id = thread_id;
        EXPECT_THROW((void)engine->run(cfg), std::runtime_error);
    }

    auto reopened = std::make_shared<SqliteCheckpointStore>(db_path);
    const auto latest = reopened->load_latest(thread_id);
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->current_node, "entry");
    const auto pending = reopened->get_writes(thread_id, latest->id);
    ASSERT_EQ(pending.size(), 1u);
    EXPECT_EQ(pending[0].node_name, "work");
    EXPECT_TRUE(pending[0].task_id.ends_with(":work")) << pending[0].task_id;
}

TEST(StepCommitEmptyParent, AFailedFirstCommitLeavesNoPendingWriteThatTheRetryCannotClear) {
    const test_support::UniqueTempDir dir("neograph-step-commit-empty-parent-");
    auto                              recorder  = std::make_shared<RunRecorder>();
    const auto                        registry  = make_step_commit_registry(recorder);
    const std::string                 db_path   = dir.file("empty_parent.sqlite");
    const std::string                 thread_id = "empty-parent-thread";
    const json                        graph     = make_chain_graph(1);

    {
        auto store = std::make_shared<SqliteCheckpointStore>(db_path);
        auto calls = std::make_shared<std::atomic<std::size_t>>(0);
        store->set_before_write_hook([calls](const std::string&, const CheckpointWriteFence&) {
            if (calls->fetch_add(1) + 1u == 1u) {
                throw std::runtime_error("first step commit refused before it was durable");
            }
        });
        RunConfig cfg;
        cfg.thread_id = thread_id;
        EXPECT_THROW((void)build_test_engine(graph, store, registry)->run(cfg), std::runtime_error);
    }
    {
        auto reopened = std::make_shared<SqliteCheckpointStore>(db_path);
        EXPECT_FALSE(reopened->load_latest(thread_id).has_value());
        EXPECT_TRUE(reopened->get_writes(thread_id, "").empty());

        RunConfig cfg;
        cfg.thread_id = thread_id;
        ASSERT_FALSE(build_test_engine(graph, reopened, registry)->run(cfg).interrupted);
        EXPECT_TRUE(reopened->get_writes(thread_id, "").empty());
        for (const auto& cp : reopened->list(thread_id)) {
            EXPECT_TRUE(reopened->get_writes(thread_id, cp.id).empty());
        }
    }
}

// ── A subclass of the SQLite store, and the statement counter ────────────────

namespace {

// A subclass that overrides save, clear_writes and their async peers and nothing else.
class OverridingSqliteStore final : public SqliteCheckpointStore {
public:
    using SqliteCheckpointStore::clear_writes;
    using SqliteCheckpointStore::clear_writes_async;
    using SqliteCheckpointStore::save;
    using SqliteCheckpointStore::save_async;

    OverridingSqliteStore() : SqliteCheckpointStore(":memory:") {}

    void save(const Checkpoint& cp) override {
        saves.fetch_add(1);
        SqliteCheckpointStore::save(cp);
    }
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id) override {
        clears.fetch_add(1);
        SqliteCheckpointStore::clear_writes(thread_id, parent_checkpoint_id);
    }

    asio::awaitable<void> save_async(const Checkpoint& cp) override {
        async_saves.fetch_add(1);
        co_await SqliteCheckpointStore::save_async(cp);
    }
    asio::awaitable<void> clear_writes_async(const std::string& thread_id,
                                             const std::string& parent_checkpoint_id) override {
        async_clears.fetch_add(1);
        co_await SqliteCheckpointStore::clear_writes_async(thread_id, parent_checkpoint_id);
    }

    std::atomic<std::size_t> saves{0};
    std::atomic<std::size_t> clears{0};
    std::atomic<std::size_t> async_saves{0};
    std::atomic<std::size_t> async_clears{0};
};

// Commits one step whose parent has one pending write and returns the number of
// committed write transactions that commit took.
std::uint64_t committed_transactions_of_one_step(SqliteCheckpointStore& store, bool use_async,
                                                 const std::string& thread_id, int step) {
    const Checkpoint parent = make_test_checkpoint(thread_id, step, step * 10);
    store.save(parent);
    store.put_writes(thread_id, parent.id, make_test_pending_write("s:n", "n", step, step));
    const Checkpoint child = make_test_checkpoint(thread_id, step + 1, step * 10 + 1, parent.id);
    const auto       before = StoreTestAccess::committed_write_transactions(store);
    if (use_async) {
        neograph::async::run_sync(store.commit_step_async(child, {}, parent.id));
    } else {
        store.commit_step(child, {}, parent.id);
    }
    const auto taken = StoreTestAccess::committed_write_transactions(store) - before;
    EXPECT_TRUE(store.get_writes(thread_id, parent.id).empty());
    const auto latest = store.load_latest(thread_id);
    EXPECT_TRUE(latest.has_value() && latest->id == child.id);
    return taken;
}

}  // namespace

TEST(StepCommitDerivedSqlite, SyncAndAsyncStepCommitsFollowTheSameRuleForASubclass) {
    // The exact type commits a step in one transaction on both calls.
    {
        SqliteCheckpointStore exact(":memory:");
        EXPECT_EQ(committed_transactions_of_one_step(exact, false, "exact-sync", 1), 1u);
        EXPECT_EQ(committed_transactions_of_one_step(exact, true, "exact-async", 1), 1u);
    }
    // A subclass gets the default (the save and the clear are its own calls) on both.
    {
        OverridingSqliteStore derived;
        EXPECT_EQ(committed_transactions_of_one_step(derived, false, "derived-sync", 1), 2u);
        const auto sync_saves  = derived.saves.load();
        const auto sync_clears = derived.clears.load();
        EXPECT_GE(sync_saves, 2u);  // the test's own parent save and the step's save
        EXPECT_EQ(sync_clears, 1u);
        EXPECT_EQ(committed_transactions_of_one_step(derived, true, "derived-async", 1), 2u);
        EXPECT_EQ(derived.saves.load(), sync_saves + 2u);
        EXPECT_EQ(derived.clears.load(), sync_clears + 1u);
        // The async call goes through the subclass's own async operations (one
        // for the step's checkpoint, one for the clear), not around them.
        EXPECT_EQ(derived.async_saves.load(), 1u);
        EXPECT_EQ(derived.async_clears.load(), 1u);
    }
}

TEST(StepCommitStoreAccess, StatementCounterCountsWriteStatementsOnly) {
    SqliteCheckpointStore      store(":memory:");
    const CheckpointWriteFence fence{"scope-count", "run-count", 1};
    const Checkpoint           first = make_test_checkpoint("t-stmt", 0, 1);
    store.save(first, fence);  // stores the fence

    // Same shape, one saved without a fence and one with the stored fence: the
    // fence check is a read inside the transaction and is not a write statement.
    const Checkpoint plain  = make_test_checkpoint("t-stmt", 1, 11, first.id);
    const auto       base_0 = StoreTestAccess::executed_write_statements(store);
    store.save(plain);
    const auto plain_writes = StoreTestAccess::executed_write_statements(store) - base_0;

    const Checkpoint fenced = make_test_checkpoint("t-stmt", 2, 22, plain.id);
    const auto       base_1 = StoreTestAccess::executed_write_statements(store);
    store.save(fenced, fence);
    const auto fenced_writes = StoreTestAccess::executed_write_statements(store) - base_1;

    EXPECT_GT(plain_writes, 0u);
    EXPECT_EQ(fenced_writes, plain_writes);

    // A read outside any write transaction counts nothing.
    const auto base_2 = StoreTestAccess::executed_write_statements(store);
    (void)store.load_latest("t-stmt");
    EXPECT_EQ(StoreTestAccess::executed_write_statements(store), base_2);
}

// ── The commit queue option of the SQLite store ──────────────────────


TEST(StepCommitCommitQueue, EightBranchWritesHeldAtTheDrainCommitInOneTransaction) {
    constexpr std::size_t kBranches = 8;
    const StepStructure   fan_out{kBranches, 0, 0, true, false};
    const test_support::UniqueTempDir dir("neograph-step-commit-queue-fanout-");
    auto       recorder = std::make_shared<RunRecorder>();
    const auto registry = make_step_commit_registry(recorder);
    const auto graph    = make_parallel_graph(kBranches, true);

    // Without the queue: one transaction per branch write, and the step commit.
    std::vector<std::string> unqueued_log;
    {
        auto store = std::make_shared<SqliteCheckpointStore>(dir.file("unqueued.sqlite"), SqliteCheckpointStore::CommitQueueOptions::off());
        recorder->set_store_for_step_sampling(store.get());
        auto      engine = build_test_engine(graph, store, registry);
        RunConfig cfg;
        cfg.thread_id = "thread-unqueued";
        const auto res = engine->run(cfg);
        ASSERT_FALSE(res.interrupted);
        unqueued_log = sorted_log_entries(res.output);
        EXPECT_EQ(step_one_commits(*recorder), expected_step_commits(fan_out));
    }

    // With the option, the drain held until the step's writes are all queued: one transaction for them. The
    // first batch after step 1 began is the one that holds its first write (the step-0 commit was answered before
    // step 1 began); a write is visible to the drain before its `enqueued` hook runs, so that hook cannot say it.
    auto                       store = open_store_with_queue(dir.file("queued.sqlite"));
    QueueEvents                writes_queued;
    std::atomic<bool>          step_one_began{false};
    std::atomic<bool>          held{false};
    std::atomic<bool>          all_arrived{true};
    recorder->set_invocation_hook([&](int step, const std::string&) {
        if (step == 1) step_one_began = true;
    });
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued = [&](SqliteQueuedWriteKind kind) {
        if (kind == SqliteQueuedWriteKind::PendingWrite) writes_queued.note();
    };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (!step_one_began.load() || held.exchange(true)) return;
        if (!writes_queued.wait_for(kBranches)) all_arrived = false;
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    recorder->set_store_for_step_sampling(store.get());
    auto      engine = build_test_engine(graph, store, registry);
    RunConfig cfg;
    cfg.thread_id  = "thread-queued";
    const auto res = engine->run(cfg);
    ASSERT_FALSE(res.interrupted);
    EXPECT_TRUE(held.load()) << "the step's writes never reached the queue";
    EXPECT_TRUE(all_arrived.load());
    EXPECT_EQ(writes_queued.count(), kBranches);
    EXPECT_EQ(step_one_commits(*recorder), expected_queued_step_commits(fan_out, 1));
    EXPECT_LT(expected_queued_step_commits(fan_out, 1), expected_step_commits(fan_out));
    EXPECT_EQ(sorted_log_entries(res.output), unqueued_log);
    for (const auto& cp : store->list(cfg.thread_id)) {
        EXPECT_TRUE(store->get_writes(cfg.thread_id, cp.id).empty());
    }
    recorder->set_invocation_hook({});
}

// A lone write is taken at once: a run whose writes never meet commits each step as it does without the queue.
TEST(StepCommitCommitQueue, AChainOfSingleTasksCommitsEachStepAsWithoutTheQueue) {
    const test_support::UniqueTempDir dir("neograph-step-commit-queue-chain-");
    auto        recorder = std::make_shared<RunRecorder>();
    const auto  registry = make_step_commit_registry(recorder);
    constexpr std::size_t kLength = 4;
    auto                       store = open_store_with_queue(dir.file("chain.sqlite"));
    QueueEvents                queued;
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued = [&](SqliteQueuedWriteKind) { queued.note(); };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    recorder->set_store_for_step_sampling(store.get());
    auto      engine = build_test_engine(make_chain_graph(kLength), store, registry);
    RunConfig cfg;
    cfg.thread_id = "thread-chain-queued";
    ASSERT_FALSE(engine->run(cfg).interrupted);

    std::size_t expected_total = 0;
    for (std::size_t s = 0; s < kLength; ++s) {
        expected_total += expected_step_commits(StepStructure{1, 0, 0, s > 0, false});
    }
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store), expected_total);
    EXPECT_EQ(queued.count(), kLength) << "each step commit goes through the queue";
}

// The engine issues a step's commit after its branch writes were answered, and the queue answers them only after
// their COMMIT: the step commit is never in the batch of its own writes.
TEST(StepCommitCommitQueue, AStepCommitIsIssuedOnlyAfterItsBranchWritesCommitted) {
    constexpr std::size_t kBranches = 3;
    const test_support::UniqueTempDir dir("neograph-step-commit-queue-order-");
    auto       recorder = std::make_shared<RunRecorder>();
    const auto registry = make_step_commit_registry(recorder);
    auto       store    = open_store_with_queue(dir.file("order.sqlite"));

    std::mutex                          log_mutex;
    std::vector<std::string>            log;
    std::vector<std::uint64_t>          answered_early;
    std::atomic<std::uint64_t>          answered_at_batch_start{0};
    SqliteCommitQueueTestHooks          hooks;
    hooks.enqueued = [&](SqliteQueuedWriteKind kind) {
        std::lock_guard lock(log_mutex);
        log.push_back(kind == SqliteQueuedWriteKind::PendingWrite ? "queue W" : "queue S");
    };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        answered_at_batch_start = StoreTestAccess::answered_queued_writes(*store);
    };
    hooks.before_commit = [&](const std::vector<SqliteQueuedWriteKind>& kinds) {
        std::string entry = "commit ";
        for (const auto kind : kinds) entry += kind == SqliteQueuedWriteKind::PendingWrite ? "W" : "S";
        const auto answered = StoreTestAccess::answered_queued_writes(*store);
        std::lock_guard lock(log_mutex);
        log.push_back(entry);
        if (answered != answered_at_batch_start.load()) answered_early.push_back(answered);
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);

    auto      engine = build_test_engine(make_parallel_graph(kBranches, true), store, registry);
    RunConfig cfg;
    cfg.thread_id = "thread-order";
    ASSERT_FALSE(engine->run(cfg).interrupted);

    std::lock_guard lock(log_mutex);
    EXPECT_TRUE(answered_early.empty()) << "a write was answered before its batch's COMMIT";
    std::size_t last_write_commit = log.size();
    std::size_t writes_queued     = 0;
    std::size_t step_commit_after_writes = log.size();
    for (std::size_t i = 0; i < log.size(); ++i) {
        const auto& entry = log[i];
        if (entry == "queue W") ++writes_queued;
        if (entry.rfind("commit ", 0) == 0) {
            const bool has_write = entry.find('W') != std::string::npos;
            const bool has_step  = entry.find('S') != std::string::npos;
            EXPECT_FALSE(has_write && has_step) << "a step commit rode the batch of branch writes: " << entry;
            if (has_write) last_write_commit = i;
        }
        if (entry == "queue S" && writes_queued == kBranches && step_commit_after_writes == log.size()) {
            step_commit_after_writes = i;
        }
    }
    EXPECT_EQ(writes_queued, kBranches);
    ASSERT_LT(last_write_commit, log.size());
    ASSERT_LT(step_commit_after_writes, log.size());
    EXPECT_GT(step_commit_after_writes, last_write_commit)
        << "the step commit was queued before its branch writes committed";
}

// Without the option the store runs exactly the statements it ran before the option existed, in the same order,
// with one transaction per write.
TEST(StepCommitCommitQueue, WithoutTheOptionAWorkloadRunsTheSameStatementsInTheSameOrder) {
    const test_support::UniqueTempDir dir("neograph-step-commit-queue-trace-");
    auto       recorder = std::make_shared<RunRecorder>();
    const auto registry = make_step_commit_registry(recorder);
    const auto graph    = make_parallel_graph(3, true);

    struct Trace {
        std::mutex               mutex;
        std::vector<std::string> statements;
    };
    const auto trace_run = [&](std::shared_ptr<SqliteCheckpointStore> store, const std::string& thread_id) {
        Trace trace;
        auto* const db = StoreTestAccess::connection(*store);
        sqlite3_trace_v2(
            db, SQLITE_TRACE_STMT,
            [](unsigned, void* context, void*, void* text) -> int {
                auto* sink = static_cast<Trace*>(context);
                std::lock_guard lock(sink->mutex);
                sink->statements.emplace_back(static_cast<const char*>(text));
                return 0;
            },
            &trace);
        recorder->set_store_for_step_sampling(store.get());
        auto      engine = build_test_engine(graph, store, registry);
        RunConfig cfg;
        cfg.thread_id = thread_id;
        EXPECT_FALSE(engine->run(cfg).interrupted);
        sqlite3_trace_v2(db, 0, nullptr, nullptr);
        EXPECT_EQ(step_one_commits(*recorder), expected_step_commits(StepStructure{3, 0, 0, true, false}));
        std::lock_guard lock(trace.mutex);
        return trace.statements;
    };

    const auto legacy = trace_run(std::make_shared<SqliteCheckpointStore>(dir.file("legacy.sqlite"), SqliteCheckpointStore::CommitQueueOptions::off()), "t-trace");
    const auto absent =
        trace_run(open_store_with_queue(dir.file("absent.sqlite"), SqliteCheckpointStore::CommitQueueOptions::off()),
                  "t-trace");

    // The statements of this workload as the store ran them before the option existed: the step-0 commit, the
    // three branch writes of step 1 (one transaction each), the step-1 commit and the step-2 commit. The blob
    // insert has since reported, in the same statement, a different value stored at its address.
    const std::map<std::string, std::string> sql{
        {"obligation_lookup", "SELECT 1 FROM neograph_checkpoint_managed_budget_obligations WHERE thread_id = ?"},
        {"begin", "BEGIN IMMEDIATE;"},
        {"commit", "COMMIT;"},
        {"save_seq_trigger", "-- TRIGGER neograph_checkpoints_save_seq"},
        {"blob_insert", "INSERT INTO neograph_checkpoint_blobs (thread_id, channel, version, blob_data) VALUES (?, ?, ?, ?) ON CONFLICT (thread_id, channel, version) DO UPDATE SET blob_data = neograph_checkpoint_blobs.blob_data WHERE neograph_checkpoint_blobs.blob_data IS NOT excluded.blob_data RETURNING blob_data"},
        {"checkpoint_upsert", "INSERT INTO neograph_checkpoints (thread_id, checkpoint_id, parent_id, current_node, next_nodes,  interrupt_phase, barrier_state, channel_versions, global_version,  metadata, step, timestamp_ms, schema_version, checkpoint_shape, save_seq) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14,         (SELECT COALESCE(MAX(save_seq), 0) + 1 FROM neograph_checkpoints           WHERE thread_id = ?1)) ON CONFLICT (thread_id, checkpoint_id) DO UPDATE SET   parent_id        = excluded.parent_id,   current_node     = excluded.current_node,   next_nodes       = excluded.next_nodes,   interrupt_phase  = excluded.interrupt_phase,   barrier_state    = excluded.barrier_state,   channel_versions = excluded.channel_versions,   global_version   = excluded.global_version,   metadata         = excluded.metadata,   step             = excluded.step,   timestamp_ms     = excluded.timestamp_ms,   schema_version   = excluded.schema_version,   checkpoint_shape = excluded.checkpoint_shape,   save_seq         = excluded.save_seq"},
        {"next_write_seq", "SELECT COALESCE(MAX(seq), -1) + 1 FROM neograph_checkpoint_writes WHERE thread_id = ? AND parent_checkpoint_id = ?"},
        {"write_insert", "INSERT INTO neograph_checkpoint_writes (thread_id, parent_checkpoint_id, seq, task_id, task_path,  node_name, writes_json, command_json, sends_json, step,  timestamp_ms) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"},
        {"writes_clear", "DELETE FROM neograph_checkpoint_writes WHERE thread_id = ? AND parent_checkpoint_id = ?"},
    };
    const std::vector<std::string> order{
        "obligation_lookup", "begin", "blob_insert", "checkpoint_upsert", "save_seq_trigger", "commit",
        "begin", "next_write_seq", "write_insert", "commit",
        "begin", "next_write_seq", "write_insert", "commit",
        "begin", "next_write_seq", "write_insert", "commit",
        "begin", "blob_insert", "checkpoint_upsert", "save_seq_trigger", "writes_clear", "commit",
        "begin", "blob_insert", "checkpoint_upsert", "save_seq_trigger", "writes_clear", "commit",
    };
    std::vector<std::string> expected;
    for (const auto& name : order) expected.push_back(sql.at(name));
    EXPECT_EQ(legacy, expected);
    EXPECT_EQ(absent, expected);
    if (::testing::Test::HasFailure()) {
        for (std::size_t i = 0; i < absent.size(); ++i) ADD_FAILURE() << "statement " << i << ": " << absent[i];
    }
}

// A COMMIT that fails (here a commit hook refuses it, so nothing reaches the log) answers every write of the batch
// with its error, keeps nothing on disk, and refreshes no lease; the exact writes asked again are then stored.
TEST(StepCommitCommitQueue, AFailedCommitAnswersEveryWriteWithItsErrorAndChangesNothingOnDiskOrInMemory) {
    const test_support::UniqueTempDir dir("neograph-step-commit-queue-commitfail-");
    const std::string                 path = dir.file("commitfail.sqlite");
    std::atomic<bool>                 refuse_commit{false};
    auto store = open_store_with_queue(path, roomy_queue_caps(), [&](sqlite3* db, const std::string&) {
        sqlite3_commit_hook(
            db, [](void* flag) -> int { return static_cast<std::atomic<bool>*>(flag)->load() ? 1 : 0; },
            &refuse_commit);
    });

    ManagedBudgetLeaseScope scope;
    scope.owner_scope      = "scope-commitfail";
    scope.thread_id        = "mb-commitfail";
    scope.graph_identity   = "mb-commitfail-graph";
    scope.original_ceiling = 500;
    const CheckpointWriteFence fence{scope.owner_scope, "run-commitfail", 1};
    const Checkpoint mb_cp0 = make_managed_budget_test_checkpoint(scope, 0, 5, 50);
    const Checkpoint mb_cp1 = make_managed_budget_test_checkpoint(scope, 1, 6, 60, mb_cp0.id);
    auto             lease  = store->acquire_managed_budget_lease(scope, "", "", fence);
    store->commit_step(mb_cp0, lease, "", fence);
    ASSERT_EQ(lease->head_checkpoint_id(), mb_cp0.id);
    const Checkpoint other = make_test_checkpoint("t-commitfail-other", 0, 1);
    store->save(other);

    QueueEvents                queued;
    std::atomic<std::size_t>   batches{0};
    std::promise<void>         release_promise;
    std::shared_future<void>   release = release_promise.get_future().share();
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { queued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) (void)release.wait_for(kQueueEventBound);
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);

    const auto run_batch = [&] {
        std::vector<std::future<void>> calls;
        calls.push_back(std::async(std::launch::async, [&] {
            neograph::async::run_sync(store->put_writes_async(
                "t-commitfail-other", other.id, make_test_pending_write("o-1", "n", 1, 1)));
        }));
        calls.push_back(std::async(std::launch::async, [&] {
            neograph::async::run_sync(store->commit_step_async(mb_cp1, lease, mb_cp0.id, fence));
        }));
        calls.push_back(std::async(std::launch::async, [&] {
            neograph::async::run_sync(store->put_writes_async(
                "t-commitfail-other", other.id, make_test_pending_write("o-2", "n", 1, 2)));
        }));
        return calls;
    };

    const auto commits_before = StoreTestAccess::committed_write_transactions(*store);
    refuse_commit = true;
    auto failed   = run_batch();
    ASSERT_TRUE(queued.wait_for(3));
    release_promise.set_value();
    for (auto& call : failed) {
        try {
            call.get();
            ADD_FAILURE() << "a write of the failed batch was answered as stored";
        } catch (const std::runtime_error& error) {
            EXPECT_NE(std::string_view(error.what()).find("commit failed"), std::string_view::npos) << error.what();
        }
    }
    EXPECT_EQ(batches.load(), 1u);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store), commits_before);
    EXPECT_EQ(lease->head_checkpoint_id(), mb_cp0.id) << "the lease was refreshed from a commit that failed";
    for (auto* reader : {store.get()}) {
        EXPECT_EQ(reader->load_latest(scope.thread_id)->id, mb_cp0.id);
        EXPECT_TRUE(reader->get_writes("t-commitfail-other", other.id).empty());
    }
    {
        SqliteCheckpointStore second(path);
        EXPECT_EQ(second.load_latest(scope.thread_id)->id, mb_cp0.id);
        EXPECT_TRUE(second.get_writes("t-commitfail-other", other.id).empty());
    }

    // The same writes asked again, with the COMMIT allowed: stored, and the lease follows.
    refuse_commit = false;
    for (auto& call : run_batch()) EXPECT_NO_THROW(call.get());
    EXPECT_EQ(lease->head_checkpoint_id(), mb_cp1.id);
    EXPECT_EQ(store->load_latest(scope.thread_id)->id, mb_cp1.id);
    EXPECT_EQ(store->get_writes("t-commitfail-other", other.id).size(), 2u);
    store.reset();
    SqliteCheckpointStore reopened(path);
    EXPECT_EQ(reopened.load_latest(scope.thread_id)->id, mb_cp1.id);
    EXPECT_EQ(reopened.get_writes("t-commitfail-other", other.id).size(), 2u);
}

// A typed refusal of one queued write is that write's own. A step commit that its managed-budget journal refuses
// (not a successor of the stored head) or that its lease refuses (the lease no longer owns the head) is rolled back
// to its savepoint and answered with its own error; the step commit of another thread in the same batch is stored
// and answered; nothing of the refused one is on disk, and its lease in memory still names the stored head.
TEST(StepCommitCommitQueue, AStepCommitRefusedByItsBudgetJournalOrLeaseFailsOnlyItself) {
    for (const std::string refusal : {"journal", "lease"}) {
        SCOPED_TRACE(refusal);
        const test_support::UniqueTempDir dir("neograph-step-commit-queue-refusal-");
        const std::string                 path  = dir.file("refusal.sqlite");
        auto                              store = open_store_with_queue(path);

        ManagedBudgetLeaseScope scope;
        scope.owner_scope      = "scope-refusal-" + refusal;
        scope.thread_id        = "mb-refused-" + refusal;
        scope.graph_identity   = "mb-refused-graph";
        scope.original_ceiling = 500;
        const CheckpointWriteFence fence{scope.owner_scope, "run-refusal", 1};
        const Checkpoint           mb_cp0 = make_managed_budget_test_checkpoint(scope, 0, 5, 50);
        auto                       lease  = store->acquire_managed_budget_lease(scope, "", "", fence);
        store->commit_step(mb_cp0, lease, "", fence);
        ASSERT_EQ(lease->head_checkpoint_id(), mb_cp0.id);
        // The refused commit: a checkpoint whose parent is not the stored head, or a valid successor under a lease
        // that was released.
        const Checkpoint refused = make_managed_budget_test_checkpoint(
            scope, 1, 6, 60, refusal == "journal" ? Checkpoint::generate_id() : mb_cp0.id);
        if (refusal == "lease") store->release_managed_budget_lease(lease, fence);

        const Checkpoint other_parent = make_test_checkpoint("t-refusal-other", 0, 1);
        store->save(other_parent);
        store->put_writes("t-refusal-other", other_parent.id, make_test_pending_write("o-1", "n", 1, 1));
        const Checkpoint other = make_test_checkpoint("t-refusal-other", 1, 2, other_parent.id);

        QueueEvents                queued;
        std::atomic<std::size_t>   batches{0};
        std::promise<void>         release_promise;
        std::shared_future<void>   release = release_promise.get_future().share();
        SqliteCommitQueueTestHooks hooks;
        hooks.enqueued     = [&](SqliteQueuedWriteKind) { queued.note(); };
        hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
            if (batches.fetch_add(1) == 0) (void)release.wait_for(kQueueEventBound);
        };
        StoreTestAccess::set_commit_queue_hooks(*store, hooks);

        const auto commits_before = StoreTestAccess::committed_write_transactions(*store);
        auto refused_call = std::async(std::launch::async, [&] {
            neograph::async::run_sync(store->commit_step_async(refused, lease, mb_cp0.id, fence));
        });
        ASSERT_TRUE(queued.wait_for(1));
        auto other_call = std::async(std::launch::async, [&] {
            neograph::async::run_sync(store->commit_step_async(other, {}, other_parent.id));
        });
        ASSERT_TRUE(queued.wait_for(2));
        release_promise.set_value();

        EXPECT_NO_THROW(other_call.get()) << "another run's step commit failed because of this refusal";
        try {
            refused_call.get();
            ADD_FAILURE() << "the refused step commit was answered as stored";
        } catch (const std::runtime_error& error) {
            EXPECT_NE(std::string_view(error.what()).find("Managed budget"), std::string_view::npos)
                << error.what();
        }
        EXPECT_EQ(batches.load(), 1u);
        EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store) - commits_before, 1u);
        EXPECT_EQ(store->load_latest("t-refusal-other")->id, other.id);
        EXPECT_TRUE(store->get_writes("t-refusal-other", other_parent.id).empty());
        EXPECT_EQ(store->load_latest(scope.thread_id)->id, mb_cp0.id);
        EXPECT_FALSE(store->load_by_id(refused.id).has_value());
        EXPECT_EQ(query_managed_budget_head_checkpoint_id(path, scope.thread_id), mb_cp0.id);
        EXPECT_EQ(lease->head_checkpoint_id(), mb_cp0.id);
    }
}

namespace {

// The committed content of a database that a store has open, copied into a new file.
void copy_committed_database(const std::string& from, const std::string& to) {
    sqlite3* source = nullptr;
    sqlite3* target = nullptr;
    const bool opened = sqlite3_open_v2(from.c_str(), &source, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK &&
                        sqlite3_open_v2(to.c_str(), &target, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                                        nullptr) == SQLITE_OK;
    bool copied = false;
    if (opened) {
        if (auto* backup = sqlite3_backup_init(target, "main", source, "main")) {
            const int step = sqlite3_backup_step(backup, -1);
            copied         = sqlite3_backup_finish(backup) == SQLITE_OK && step == SQLITE_DONE;
        }
    }
    if (target) sqlite3_close(target);
    if (source) sqlite3_close(source);
    if (!copied) throw std::runtime_error("cannot copy the database");
}

}  // namespace

// A step commit that is refused after it already wrote rows inside its savepoint (its checkpoint, the budget head,
// the clearing of its parent's writes) leaves none of them: its savepoint is rolled back, its caller gets its own
// error, and the step commit of another thread in the same batch is stored. The refusal that comes that late: the
// lease cannot follow the head it published, because the same lease published another successor on a copy of this
// database, so in memory it already names that one at the revision this publication reaches. (A checkpoint that
// reuses its parent's channel versions with other values was refused here too, by its read-back, while the stores
// kept one value per version; it now reads back its own values and is stored, below.)
TEST(StepCommitCommitQueue, AStepCommitRefusedAfterItWroteRowsLeavesNoneOfThemAndFailsOnlyItself) {
    for (const std::string refusal : {"lease refresh"}) {
        SCOPED_TRACE(refusal);
        const test_support::UniqueTempDir dir("neograph-step-commit-queue-late-refusal-");
        const std::string                 path  = dir.file("late.sqlite");
        auto                              store = open_store_with_queue(path);

        ManagedBudgetLeaseScope scope;
        scope.owner_scope      = "scope-late-refusal";
        scope.thread_id        = "mb-late-refusal";
        scope.graph_identity   = "mb-late-refusal-graph";
        scope.original_ceiling = 500;
        const CheckpointWriteFence fence{scope.owner_scope, "run-late-refusal", 1};
        const Checkpoint           mb_cp0 = make_managed_budget_test_checkpoint(scope, 0, 5, 50);
        auto                       lease  = store->acquire_managed_budget_lease(scope, "", "", fence);
        store->commit_step(mb_cp0, lease, "", fence);
        ASSERT_EQ(lease->head_checkpoint_id(), mb_cp0.id);
        // The parent's pending write, which a step commit from it clears.
        store->put_writes(scope.thread_id, mb_cp0.id, make_test_pending_write("mb-task", "n", 1, 7), fence);

        std::string lease_head = mb_cp0.id;
        Checkpoint  refused;
        if (refusal == "lease refresh") {
            const std::string copy_path = dir.file("copy.sqlite");
            copy_committed_database(path, copy_path);
            const Checkpoint elsewhere = make_managed_budget_test_checkpoint(scope, 1, 7, 70, mb_cp0.id);
            {
                SqliteCheckpointStore copy(copy_path);
                copy.commit_step(elsewhere, lease, mb_cp0.id, fence);
            }
            ASSERT_EQ(lease->head_checkpoint_id(), elsewhere.id);
            lease_head = elsewhere.id;
            refused    = make_managed_budget_test_checkpoint(scope, 1, 6, 60, mb_cp0.id);
        }

        const Checkpoint other_parent = make_test_checkpoint("t-late-refusal-other", 0, 1);
        store->save(other_parent);
        store->put_writes("t-late-refusal-other", other_parent.id, make_test_pending_write("o-1", "n", 1, 1));
        const Checkpoint other = make_test_checkpoint("t-late-refusal-other", 1, 2, other_parent.id);

        QueueEvents                queued;
        std::atomic<std::size_t>   batches{0};
        std::promise<void>         release_promise;
        std::shared_future<void>   release = release_promise.get_future().share();
        SqliteCommitQueueTestHooks hooks;
        hooks.enqueued     = [&](SqliteQueuedWriteKind) { queued.note(); };
        hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
            if (batches.fetch_add(1) == 0) (void)release.wait_for(kQueueEventBound);
        };
        StoreTestAccess::set_commit_queue_hooks(*store, hooks);

        const auto commits_before = StoreTestAccess::committed_write_transactions(*store);
        auto refused_call = std::async(std::launch::async, [&] {
            neograph::async::run_sync(store->commit_step_async(refused, lease, mb_cp0.id, fence));
        });
        ASSERT_TRUE(queued.wait_for(1));
        auto other_call = std::async(std::launch::async, [&] {
            neograph::async::run_sync(store->commit_step_async(other, {}, other_parent.id));
        });
        ASSERT_TRUE(queued.wait_for(2));
        release_promise.set_value();

        EXPECT_NO_THROW(other_call.get()) << "another run's step commit failed because of this refusal";
        try {
            refused_call.get();
            ADD_FAILURE() << "the refused step commit was answered as stored";
        } catch (const std::runtime_error& error) {
            const std::string_view expected = "without advancing revision";
            EXPECT_NE(std::string_view(error.what()).find(expected), std::string_view::npos) << error.what();
        }
        EXPECT_EQ(batches.load(), 1u);
        EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store) - commits_before, 1u);
        EXPECT_EQ(store->load_latest("t-late-refusal-other")->id, other.id);
        EXPECT_TRUE(store->get_writes("t-late-refusal-other", other_parent.id).empty());
        // Nothing of the refused one: its checkpoint row, the budget head it wrote, the writes it cleared.
        EXPECT_FALSE(store->load_by_id(refused.id).has_value());
        EXPECT_EQ(store->load_latest(scope.thread_id)->id, mb_cp0.id);
        EXPECT_EQ(query_managed_budget_head_checkpoint_id(path, scope.thread_id), mb_cp0.id);
        EXPECT_EQ(store->get_writes(scope.thread_id, mb_cp0.id).size(), 1u);
        EXPECT_EQ(lease->head_checkpoint_id(), lease_head);
    }
}

// A managed step commit that reuses its parent's channel versions with other values is stored in its batch and reads
// back its own values: the publication's read-back finds them, and so does the next lease's source check.
TEST(StepCommitCommitQueue, AStepCommitThatReusesItsParentsVersionsWithOtherValuesIsStoredAndReadsThemBack) {
    const test_support::UniqueTempDir dir("neograph-step-commit-queue-reused-versions-");
    const std::string                 path  = dir.file("reused.sqlite");
    auto                              store = open_store_with_queue(path);

    ManagedBudgetLeaseScope scope;
    scope.owner_scope      = "scope-reused-versions";
    scope.thread_id        = "mb-reused-versions";
    scope.graph_identity   = "mb-reused-versions-graph";
    scope.original_ceiling = 500;
    const CheckpointWriteFence fence{scope.owner_scope, "run-reused-versions", 1};
    const Checkpoint           mb_cp0 = make_managed_budget_test_checkpoint(scope, 0, 5, 50);
    auto                       lease  = store->acquire_managed_budget_lease(scope, "", "", fence);
    store->commit_step(mb_cp0, lease, "", fence);
    // The same versions as mb_cp0, other values.
    const Checkpoint reused = make_managed_budget_test_checkpoint(scope, 0, 6, 60, mb_cp0.id);
    const Checkpoint other_parent = make_test_checkpoint("t-reused-other", 0, 1);
    store->save(other_parent);
    const Checkpoint other = make_test_checkpoint("t-reused-other", 1, 2, other_parent.id);

    QueueEvents                queued;
    std::atomic<std::size_t>   batches{0};
    std::promise<void>         release_promise;
    std::shared_future<void>   release = release_promise.get_future().share();
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { queued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) (void)release.wait_for(kQueueEventBound);
    };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);
    auto reused_call = std::async(std::launch::async, [&] {
        neograph::async::run_sync(store->commit_step_async(reused, lease, mb_cp0.id, fence));
    });
    ASSERT_TRUE(queued.wait_for(1));
    auto other_call = std::async(std::launch::async, [&] {
        neograph::async::run_sync(store->commit_step_async(other, {}, other_parent.id));
    });
    ASSERT_TRUE(queued.wait_for(2));
    release_promise.set_value();
    EXPECT_NO_THROW(reused_call.get());
    EXPECT_NO_THROW(other_call.get());
    EXPECT_EQ(batches.load(), 1u);
    EXPECT_EQ(lease->head_checkpoint_id(), reused.id);
    const auto stored_reused = store->load_by_id(reused.id);
    ASSERT_TRUE(stored_reused);
    EXPECT_EQ(stored_reused->channel_values["channels"]["alpha"]["value"], json(6));
    EXPECT_EQ(stored_reused->channel_values["channels"]["beta"]["value"], json(60));
    EXPECT_EQ(store->load_by_id(mb_cp0.id)->channel_values["channels"]["alpha"]["value"], json(5));
    store->release_managed_budget_lease(lease, fence);
    EXPECT_NE(store->acquire_managed_budget_lease(scope, reused.id, managed_budget_checkpoint_commitment(reused),
                                                  CheckpointWriteFence{scope.owner_scope, "run-reused-versions", 2}),
              nullptr);
}

// The blob loop of a save reads a channel's version as an integer only for a channel whose version is one
// (checkpoint_channel_blob_eligible): a step commit whose channels carry versions of every other kind is not refused
// halfway through its save, but stored whole in its batch, beside another thread's write.
TEST(StepCommitCommitQueue, AStepCommitWithChannelVersionsThatAreNotStorableIntegersIsStoredWholeInABatch) {
    const test_support::UniqueTempDir dir("neograph-step-commit-queue-versions-");
    auto                              store = open_store_with_queue(dir.file("versions.sqlite"));

    const Checkpoint parent = make_test_checkpoint("t-versions", 0, 1);
    store->save(parent);
    store->put_writes("t-versions", parent.id, make_test_pending_write("v-1", "n", 1, 1));
    Checkpoint odd = make_test_checkpoint("t-versions", 1, 2, parent.id);
    odd.channel_values = json{
        {"channels",
         json{
             {"stored", json{{"value", 1}, {"version", 2}}},
             {"negative", json{{"value", 2}, {"version", -1}}},
             {"fraction", json{{"value", 3}, {"version", 1.5}}},
             {"text", json{{"value", 4}, {"version", "2"}}},
             {"too_large", json{{"value", 5}, {"version", std::uint64_t{1} << 63}}},
         }},
        {"global_version", std::uint64_t{2}}};
    const Checkpoint other_parent = make_test_checkpoint("t-versions-other", 0, 3);
    store->save(other_parent);

    QueueEvents                queued;
    std::atomic<std::size_t>   batches{0};
    std::vector<SqliteQueuedWriteKind> committed_kinds;
    std::promise<void>         release_promise;
    std::shared_future<void>   release = release_promise.get_future().share();
    SqliteCommitQueueTestHooks hooks;
    hooks.enqueued     = [&](SqliteQueuedWriteKind) { queued.note(); };
    hooks.before_batch = [&](const std::vector<SqliteQueuedWriteKind>&) {
        if (batches.fetch_add(1) == 0) (void)release.wait_for(kQueueEventBound);
    };
    hooks.before_commit = [&](const std::vector<SqliteQueuedWriteKind>& kinds) { committed_kinds = kinds; };
    StoreTestAccess::set_commit_queue_hooks(*store, hooks);

    const auto commits_before = StoreTestAccess::committed_write_transactions(*store);
    auto odd_call = std::async(std::launch::async, [&] {
        neograph::async::run_sync(store->commit_step_async(odd, {}, parent.id));
    });
    ASSERT_TRUE(queued.wait_for(1));
    auto other_call = std::async(std::launch::async, [&] {
        neograph::async::run_sync(store->put_writes_async(
            "t-versions-other", other_parent.id, make_test_pending_write("o-1", "n", 1, 4)));
    });
    ASSERT_TRUE(queued.wait_for(2));
    release_promise.set_value();

    EXPECT_NO_THROW(odd_call.get());
    EXPECT_NO_THROW(other_call.get());
    EXPECT_EQ(batches.load(), 1u);
    EXPECT_EQ(committed_kinds.size(), 2u);
    EXPECT_EQ(StoreTestAccess::committed_write_transactions(*store) - commits_before, 1u);
    const auto stored = store->load_by_id(odd.id);
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(stored->channel_values, odd.channel_values);
    EXPECT_TRUE(store->get_writes("t-versions", parent.id).empty());
    EXPECT_EQ(store->get_writes("t-versions-other", other_parent.id).size(), 1u);
}

#include <gtest/gtest.h>
#include <neograph/neograph.h>
#ifdef NEOGRAPH_TESTS_HAVE_SQLITE
#include <neograph/graph/sqlite_checkpoint.h>
#endif
#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
#include <neograph/graph/postgres_checkpoint.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <exception>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace neograph;
using namespace neograph::graph;

namespace {
json one_node(const std::string& name, const std::string& node_type);

class AppendHistoryNode final : public GraphNode {
public:
    explicit AppendHistoryNode(std::string name, std::string* observed_owner = nullptr)
        : name_(std::move(name)), observed_owner_(observed_owner) {}
    asio::awaitable<NodeOutput> run(NodeInput input) override {
        if (observed_owner_) *observed_owner_ = input.ctx.tool_execution_identity.owner_scope;
        NodeOutput output;
        output.writes.push_back(ChannelWrite{"history", json::array({"tick"})});
        co_return output;
    }
    std::string get_name() const override { return name_; }
private:
    std::string name_;
    std::string* observed_owner_;
};

class BlockingHistoryNode final : public GraphNode {
public:
    static inline std::atomic<bool> entered{false};
    static inline std::atomic<bool> release{false};

    explicit BlockingHistoryNode(std::string name) : name_(std::move(name)) {}
    asio::awaitable<NodeOutput> run(NodeInput) override {
        entered.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        NodeOutput output;
        output.writes.push_back(ChannelWrite{"history", json::array({"tick"})});
        co_return output;
    }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

std::shared_ptr<GraphEngine> shared_engine(
    const json& definition, std::shared_ptr<CheckpointStore> store = {}) {
    return std::shared_ptr<GraphEngine>(
        GraphEngine::compile(definition, NodeContext{}, std::move(store)).release());
}

std::unique_ptr<GraphEngine> make_nested(
    const std::shared_ptr<CheckpointStore>& root_store) {
    NodeFactory::instance().register_type("subgraph_leaf_238",
        [](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<AppendHistoryNode>(name);
        });
    const auto leaf = shared_engine(one_node("nested_leaf", "subgraph_leaf_238"));
    NodeFactory::instance().register_type("subgraph_inner_238",
        [leaf](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<SubgraphNode>(
                name, leaf, std::map<std::string, std::string>{{"prompt", "prompt"}},
                std::map<std::string, std::string>{{"history", "history"}},
                SubgraphPersistence::PerThread);
        });
    const auto middle = shared_engine(one_node("nested_middle", "subgraph_inner_238"));
    NodeFactory::instance().register_type("subgraph_outer_238",
        [middle](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<SubgraphNode>(
                name, middle, std::map<std::string, std::string>{{"prompt", "prompt"}},
                std::map<std::string, std::string>{{"history", "history"}},
                SubgraphPersistence::PerThread);
        });
    return GraphEngine::compile(
        one_node("nested_root", "subgraph_outer_238"), NodeContext{}, root_store);
}

json one_node(const std::string& name, const std::string& node_type) {
    return {{"name", name},
            {"channels", {{"prompt", {{"reducer", "overwrite"}}},
                          {"history", {{"reducer", "append"}}}}},
            {"nodes", {{"child", {{"type", node_type}}}}},
            {"edges", json::array({{{"from", "__start__"}, {"to", "child"}},
                                   {{"from", "child"}, {"to", "__end__"}}})}};
}

std::unique_ptr<GraphEngine> make_parent(
    std::shared_ptr<CheckpointStore> root_store,
    SubgraphPersistence policy,
    const std::string& type = "subgraph_policy_238") {
    NodeFactory::instance().register_type("subgraph_append_238",
        [](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<AppendHistoryNode>(name);
        });
    auto child = std::shared_ptr<GraphEngine>(
        GraphEngine::compile(one_node("policy_child", "subgraph_append_238"), NodeContext{}).release());
    NodeFactory::instance().register_type(type,
        [weak = std::weak_ptr<GraphEngine>(child), policy](
            const std::string& name, const json&, const NodeContext&) {
            auto locked = weak.lock();
            if (!locked) throw std::runtime_error("child engine expired during compilation");
            return std::make_unique<SubgraphNode>(
                name, std::move(locked),
                std::map<std::string, std::string>{{"prompt", "prompt"}},
                std::map<std::string, std::string>{{"history", "history"}}, policy);
        });
    return GraphEngine::compile(one_node("policy_parent", type), NodeContext{},
                                std::move(root_store));
}

RunConfig run_on(const std::string& thread) {
    RunConfig config;
    config.thread_id = thread;
    config.input = {{"prompt", "input"}};
    return config;
}

SubgraphPathStep child_path(const std::string& parent_cp) {
    return {"child", 0, "s0:child", parent_cp};
}

std::size_t history_size(const NestedCheckpoint& cp) {
    return cp.checkpoint.channel_values.at("channels").at("history").at("value").size();
}

class InputHistoryNode final : public GraphNode {
public:
    InputHistoryNode(std::string name, std::shared_ptr<std::atomic<int>> calls)
        : name_(std::move(name)), calls_(std::move(calls)) {}
    asio::awaitable<NodeOutput> run(NodeInput input) override {
        ++*calls_;
        NodeOutput output;
        output.writes.push_back({"history", json::array({input.state.get("prompt")})});
        co_return output;
    }
    std::string get_name() const override { return name_; }
private:
    std::string name_;
    std::shared_ptr<std::atomic<int>> calls_;
};

std::unique_ptr<GraphEngine> interrupt_parent(
    const std::shared_ptr<CheckpointStore>& store, SubgraphPersistence policy,
    const std::shared_ptr<std::atomic<int>>& calls,
    const std::string& child_interrupt = {}, bool parent_interrupt = false) {
    NodeFactory::instance().register_type("subgraph_input_regression",
        [calls](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<InputHistoryNode>(name, calls);
        });
    auto definition = one_node("interrupt_child", "subgraph_input_regression");
    if (!child_interrupt.empty()) definition[child_interrupt] = json::array({"child"});
    auto child = shared_engine(definition);
    NodeFactory::instance().register_type("subgraph_interrupt_regression",
        [child, policy](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<SubgraphNode>(
                name, child, std::map<std::string, std::string>{{"prompt", "prompt"}},
                std::map<std::string, std::string>{{"history", "history"}}, policy);
        });
    auto parent = one_node("interrupt_parent", "subgraph_interrupt_regression");
    if (parent_interrupt) parent["interrupt_before"] = json::array({"child"});
    return GraphEngine::compile(parent, NodeContext{}, store);
}

#ifdef NEOGRAPH_TESTS_HAVE_SQLITE
struct TempDatabase {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("neograph-subgraph-" + Checkpoint::generate_id() + ".sqlite");
    ~TempDatabase() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::filesystem::remove(path.string() + "-wal", ec);
        std::filesystem::remove(path.string() + "-shm", ec);
    }
};
#endif

}  // namespace

TEST(SubgraphPersistence, PerInvocationUsesFreshNamespacesAcrossRunsAndResumes) {
    auto store = std::make_shared<InMemoryCheckpointStore>();
    auto engine = make_parent(store, SubgraphPersistence::PerInvocation);
    const auto config = run_on("per-invocation-thread");
    auto first = engine->run(config);
    auto first_cp = engine->inspect_nested_checkpoint(config.thread_id,
                                                      {child_path(first.checkpoint_id)});
    ASSERT_TRUE(first_cp);
    EXPECT_EQ(history_size(*first_cp), 1u);
    auto second = engine->run(config);
    auto second_cp = engine->inspect_nested_checkpoint(config.thread_id,
                                                       {child_path(second.checkpoint_id)});
    ASSERT_TRUE(second_cp);
    EXPECT_EQ(history_size(*second_cp), 1u);
    EXPECT_NE(first_cp->thread_id, second_cp->thread_id);
    EXPECT_EQ(history_size(*engine->inspect_nested_checkpoint(
        config.thread_id, {child_path(first.checkpoint_id)})), 1u);
    EXPECT_EQ(store->load_latest(first_cp->thread_id)->id, first_cp->checkpoint.id);
}

TEST(SubgraphPersistence, PerThreadRetainsChannelsAndDefaultLegacyIdentityUnchanged) {
    auto store = std::make_shared<InMemoryCheckpointStore>();
    auto threaded = make_parent(store, SubgraphPersistence::PerThread);
    const auto config = run_on("per-thread-state");
    auto first = threaded->run(config);
    const auto one = threaded->inspect_nested_checkpoint(config.thread_id,
                                                          {child_path(first.checkpoint_id)});
    ASSERT_TRUE(one);
    EXPECT_EQ(history_size(*one), 1u);
    auto second = threaded->run(config);
    const auto two = threaded->inspect_nested_checkpoint(config.thread_id,
                                                          {child_path(second.checkpoint_id)});
    ASSERT_TRUE(two);
    EXPECT_EQ(one->thread_id, two->thread_id);
    EXPECT_EQ(history_size(*two), 2u);

    auto legacy = make_parent(store, SubgraphPersistence::Legacy, "subgraph_legacy_238");
    const auto root = run_on("legacy-thread");
    auto original = legacy->run(root);
    const auto saved = legacy->inspect_nested_checkpoint(root.thread_id,
                                                          {child_path(original.checkpoint_id)});
    ASSERT_TRUE(saved);
    EXPECT_EQ(saved->thread_id, "subgraph/13:legacy-thread5:child1:08:s0:child");
    EXPECT_EQ(history_size(*saved), 1u);
}

TEST(SubgraphPersistence, AdministrativeUpdatePreservesInterruptedInvocation) {
    for (bool ordered : {false, true}) {
        auto store = std::make_shared<InMemoryCheckpointStore>();
        auto calls = std::make_shared<std::atomic<int>>(0);
        auto engine = interrupt_parent(store, SubgraphPersistence::PerInvocation,
                                       calls, "interrupt_before");
        auto config = run_on("admin-invocation");
        ASSERT_TRUE(engine->run(config).interrupted);
        auto before = engine->inspect_nested_checkpoint(config.thread_id, {child_path("")});
        ASSERT_TRUE(before);
        for (int update = 0; update < 2; ++update) {
            if (ordered)
                engine->update_state_writes(config.thread_id, {{"prompt", "admin"}});
            else
                engine->update_state(config.thread_id, json{{"prompt", "admin"}});
        }
        auto result = engine->resume(config.thread_id);
        EXPECT_FALSE(result.interrupted);
        EXPECT_EQ(calls->load(), 1);
        EXPECT_EQ(result.channel<json>("history"), json::array({"input"}));
        auto after = engine->inspect_nested_checkpoint(config.thread_id, {child_path("")});
        ASSERT_TRUE(after);
        EXPECT_EQ(before->thread_id, after->thread_id);
    }
}

TEST(SubgraphPersistence, PerThreadFreshPausedParentExecutesNewChildInput) {
    auto store = std::make_shared<InMemoryCheckpointStore>();
    auto calls = std::make_shared<std::atomic<int>>(0);
    auto engine = interrupt_parent(store, SubgraphPersistence::PerThread, calls, {}, true);
    auto config = run_on("paused-thread-parent");
    ASSERT_TRUE(engine->run(config).interrupted);
    EXPECT_FALSE(engine->resume(config.thread_id).interrupted);
    auto first = engine->inspect_nested_checkpoint(config.thread_id, {child_path("")});
    ASSERT_TRUE(first);
    config.input = {{"prompt", "second"}};
    config.resume_if_exists = true;
    ASSERT_TRUE(engine->run(config).interrupted);
    auto result = engine->resume(config.thread_id);
    EXPECT_FALSE(result.interrupted);
    EXPECT_EQ(calls->load(), 2);
    EXPECT_EQ(result.channel<json>("history"), json::array({"input", "second"}));
    auto second = engine->inspect_nested_checkpoint(config.thread_id, {child_path("")});
    ASSERT_TRUE(second);
    EXPECT_EQ(first->thread_id, second->thread_id);
    EXPECT_EQ(second->checkpoint.channel_values.at("channels").at("history").at("value"),
              json::array({"input", "second"}));
}

TEST(SubgraphPersistence, PerThreadResumesSameInterruptedChildInvocation) {
    auto store = std::make_shared<InMemoryCheckpointStore>();
    auto calls = std::make_shared<std::atomic<int>>(0);
    auto engine = interrupt_parent(store, SubgraphPersistence::PerThread, calls,
                                   "interrupt_after");
    auto config = run_on("same-thread-parent");
    ASSERT_TRUE(engine->run(config).interrupted);
    auto result = engine->resume(config.thread_id);
    EXPECT_FALSE(result.interrupted);
    EXPECT_EQ(calls->load(), 1);
    EXPECT_EQ(result.channel<json>("history"), json::array({"input"}));
}

TEST(SubgraphPersistence, StatelessRejectsStaticInterruptBeforeEffects) {
    for (const auto& phase : {"interrupt_before", "interrupt_after"}) {
        auto store = std::make_shared<InMemoryCheckpointStore>();
        auto calls = std::make_shared<std::atomic<int>>(0);
        auto engine = interrupt_parent(store, SubgraphPersistence::Stateless, calls, phase);
        EXPECT_THROW(engine->run(run_on("stateless-guard")), std::runtime_error);
        EXPECT_EQ(calls->load(), 0);
    }
}

TEST(SubgraphPersistence, StatelessChildDoesNotCreateAChildCheckpoint) {
    auto store = std::make_shared<InMemoryCheckpointStore>();
    auto engine = make_parent(store, SubgraphPersistence::Stateless);
    const auto config = run_on("stateless-parent");
    auto result = engine->run(config);
    EXPECT_EQ(result.channel<json>("history"), json::array({"tick"}));
    EXPECT_THROW((void)engine->inspect_nested_checkpoint(
        config.thread_id, {child_path(result.checkpoint_id)}), std::invalid_argument);
}

TEST(SubgraphPersistence, NestedInspectionFollowsStableGraphPath) {
    auto store = std::make_shared<InMemoryCheckpointStore>();
    auto engine = make_nested(store);
    const auto root_thread = "nested-thread";
    auto root_result = engine->run(run_on(root_thread));

    const auto middle = engine->inspect_nested_checkpoint(
        root_thread, {{"child", 0, "s0:child", root_result.checkpoint_id}});
    ASSERT_TRUE(middle);
    const auto leaf = engine->inspect_nested_checkpoint(
        root_thread,
        {{"child", 0, "s0:child", root_result.checkpoint_id},
         {"child", 0, "s0:child", middle->checkpoint.id}});
    ASSERT_TRUE(leaf);
    EXPECT_EQ(leaf->graph_path, std::vector<std::string>({"child", "child"}));
    EXPECT_EQ(history_size(*middle), 1u);
    EXPECT_EQ(history_size(*leaf), 1u);
    EXPECT_NE(middle->thread_id, leaf->thread_id);
}

TEST(SubgraphPersistence, PerThreadRejectsOverlappingCallsToOneNamespace) {
    BlockingHistoryNode::entered.store(false, std::memory_order_release);
    BlockingHistoryNode::release.store(false, std::memory_order_release);
    NodeFactory::instance().register_type("subgraph_blocking_238",
        [](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<BlockingHistoryNode>(name);
        });
    auto child = shared_engine(one_node("blocking_child", "subgraph_blocking_238"));
    NodeFactory::instance().register_type("subgraph_blocking_parent_238",
        [child](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<SubgraphNode>(
                name, child, std::map<std::string, std::string>{{"prompt", "prompt"}},
                std::map<std::string, std::string>{{"history", "history"}},
                SubgraphPersistence::PerThread);
        });
    auto store = std::make_shared<InMemoryCheckpointStore>();
    auto engine = GraphEngine::compile(
        one_node("blocking_parent", "subgraph_blocking_parent_238"),
        NodeContext{}, store);
    const auto config = run_on("collision-thread");
    std::exception_ptr first_error;
    std::atomic<bool> second_rejected{false};
    std::thread first([&] {
        try {
            (void)engine->run(config);
        } catch (...) {
            first_error = std::current_exception();
        }
    });
    for (int i = 0; i != 200 &&
         !BlockingHistoryNode::entered.load(std::memory_order_acquire); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ASSERT_TRUE(BlockingHistoryNode::entered.load(std::memory_order_acquire));
    std::thread second([&] {
        try {
            (void)engine->run(config);
        } catch (const std::exception&) {
            second_rejected.store(true, std::memory_order_release);
        }
    });
    for (int i = 0; i != 100 &&
         !second_rejected.load(std::memory_order_acquire); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    BlockingHistoryNode::release.store(true, std::memory_order_release);
    second.join();
    first.join();
    EXPECT_FALSE(first_error);
    EXPECT_TRUE(second_rejected.load(std::memory_order_acquire));
}

#ifdef NEOGRAPH_TESTS_HAVE_SQLITE
TEST(SubgraphPersistence, SQLiteReopenPreservesPerThreadChildState) {
    TempDatabase db;
    const auto root_thread = "sqlite-" + Checkpoint::generate_id();
    std::string child_thread;
    {
        auto store = std::make_shared<SqliteCheckpointStore>(db.path.string());
        auto engine = make_parent(store, SubgraphPersistence::PerThread);
        auto result = engine->run(run_on(root_thread));
        auto inspected = engine->inspect_nested_checkpoint(root_thread,
                                                            {child_path(result.checkpoint_id)});
        ASSERT_TRUE(inspected);
        child_thread = inspected->thread_id;
        EXPECT_EQ(history_size(*inspected), 1u);
    }
    {
        auto store = std::make_shared<SqliteCheckpointStore>(db.path.string());
        auto engine = make_parent(store, SubgraphPersistence::PerThread);
        auto result = engine->run(run_on(root_thread));
        auto inspected = engine->inspect_nested_checkpoint(root_thread,
                                                            {child_path(result.checkpoint_id)});
        ASSERT_TRUE(inspected);
        EXPECT_EQ(inspected->thread_id, child_thread);
        EXPECT_EQ(history_size(*inspected), 2u);
    }
}
#endif

#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
TEST(SubgraphPersistence, PostgreSQLReopenPreservesPerThreadChildState) {
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    const auto root_thread = "postgres-" + Checkpoint::generate_id();
    std::string child_thread;
    {
        auto store = std::make_shared<PostgresCheckpointStore>(url);
        auto engine = make_parent(store, SubgraphPersistence::PerThread);
        auto result = engine->run(run_on(root_thread));
        auto inspected = engine->inspect_nested_checkpoint(root_thread,
                                                            {child_path(result.checkpoint_id)});
        ASSERT_TRUE(inspected);
        child_thread = inspected->thread_id;
        EXPECT_EQ(history_size(*inspected), 1u);
    }
    {
        auto store = std::make_shared<PostgresCheckpointStore>(url);
        auto engine = make_parent(store, SubgraphPersistence::PerThread);
        auto result = engine->run(run_on(root_thread));
        auto inspected = engine->inspect_nested_checkpoint(root_thread,
                                                            {child_path(result.checkpoint_id)});
        ASSERT_TRUE(inspected);
        EXPECT_EQ(history_size(*inspected), 2u);
        store->delete_thread(root_thread);
        store->delete_thread(child_thread);
    }
}
#endif

namespace {

class UnitCStepNode final : public GraphNode {
public:
    UnitCStepNode(std::string name, std::string label, bool interrupt_on_first)
        : name_(std::move(name)), label_(std::move(label)),
          interrupt_on_first_(interrupt_on_first) {}

    asio::awaitable<NodeOutput> run(NodeInput input) override {
        if (interrupt_on_first_ && !input.ctx.resume_value) {
            throw NodeInterrupt("pause at " + label_, json{{"step", label_}});
        }
        NodeOutput out;
        out.writes.push_back(ChannelWrite{"history", json::array({label_})});
        co_return out;
    }

    std::string get_name() const override { return name_; }

private:
    std::string name_;
    std::string label_;
    bool interrupt_on_first_;
};

std::shared_ptr<GraphEngine> make_unit_c_chain_child(
    const std::string& tag, int steps, int interrupt_step,
    const std::shared_ptr<CheckpointStore>& store) {
    json nodes = json::object();
    json edges = json::array();
    for (int i = 0; i < steps; ++i) {
        const std::string node_name = "s" + std::to_string(i);
        const std::string type_name = "unit_c_" + tag + "_" + node_name;
        const std::string label = "step-" + std::to_string(i);
        const bool pause = (i == interrupt_step);
        NodeFactory::instance().register_type(
            type_name,
            [label, pause](const std::string& name, const json&, const NodeContext&) {
                return std::make_unique<UnitCStepNode>(name, label, pause);
            });
        nodes[node_name] = {{"type", type_name}};
        if (i == 0) edges.push_back({{"from", "__start__"}, {"to", node_name}});
        if (i > 0) edges.push_back({{"from", "s" + std::to_string(i - 1)}, {"to", node_name}});
        if (i + 1 == steps) edges.push_back({{"from", node_name}, {"to", "__end__"}});
    }
    json def = {
        {"name", "unit_c_child_" + tag},
        {"channels", {
            {"prompt", {{"reducer", "overwrite"}}},
            {"history", {{"reducer", "append"}}},
            {"note", {{"reducer", "overwrite"}}},
        }},
        {"nodes", std::move(nodes)},
        {"edges", std::move(edges)},
    };
    return shared_engine(def, store);
}

std::unique_ptr<GraphEngine> make_unit_c_parent(
    const std::string& tag, int steps, int interrupt_step,
    const std::shared_ptr<CheckpointStore>& store,
    std::shared_ptr<GraphEngine>* out_child = nullptr,
    SubgraphPersistence policy = SubgraphPersistence::PerThread) {
    auto child = make_unit_c_chain_child(tag, steps, interrupt_step, store);
    if (out_child) *out_child = child;
    const std::string parent_type = "unit_c_parent_" + tag;
    NodeFactory::instance().register_type(
        parent_type,
        [child, policy](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<SubgraphNode>(
                name, child, std::map<std::string, std::string>{{"prompt", "prompt"}},
                std::map<std::string, std::string>{{"history", "history"}},
                policy);
        });
    return GraphEngine::compile(one_node("unit_c_root_" + tag, parent_type),
                                NodeContext{}, store);
}

void verify_20_step_delta_chain(const std::shared_ptr<CheckpointStore>& store,
                                const std::string& tag,
                                bool expect_native_custody) {
    auto engine = make_unit_c_parent(tag, 20, -1, store);
    const std::string root_thread = "unitc-20step-" + Checkpoint::generate_id();
    auto result = engine->run(run_on(root_thread));
    ASSERT_FALSE(result.interrupted);

    const auto history = result.channel<json>("history");
    ASSERT_EQ(history.size(), 20u);
    for (std::size_t i = 0; i < 20u; ++i) {
        EXPECT_EQ(history[i], "step-" + std::to_string(i));
    }

    auto inspected = engine->inspect_nested_checkpoint(root_thread,
                                                       {child_path(result.checkpoint_id)});
    ASSERT_TRUE(inspected);
    auto child_cps = store->list(inspected->thread_id, 100);
    ASSERT_GE(child_cps.size(), 20u);

    std::vector<Checkpoint> journal_cps;
    for (auto it = child_cps.rbegin(); it != child_cps.rend(); ++it) {
        if (it->metadata.is_object() && it->metadata.contains("_neograph") &&
            it->metadata["_neograph"].is_object() &&
            it->metadata["_neograph"].contains("subgraph_write_journal_version")) {
            journal_cps.push_back(*it);
        }
    }
    ASSERT_GE(journal_cps.size(), 20u);
    std::size_t total_entries = 0;
    bool saw_v2 = false;
    for (std::size_t i = 0; i < journal_cps.size(); ++i) {
        const auto& cp = journal_cps[i];
        const auto& ns = cp.metadata.at("_neograph");
        const auto ver = ns.at("subgraph_write_journal_version").get<int>();
        const auto& slice = ns.at("subgraph_write_journal");
        ASSERT_TRUE(slice.is_array());
        EXPECT_LE(slice.size(), 1u);
        total_entries += slice.size();
        if (i == 0) {
            EXPECT_EQ(ver, 1);
            EXPECT_FALSE(ns.contains("subgraph_write_journal_base"));
        } else {
            saw_v2 = true;
            EXPECT_EQ(ver, 2);
            EXPECT_EQ(ns.at("subgraph_write_journal_base"), journal_cps[i - 1].id);
        }
        if (expect_native_custody) {
            ASSERT_TRUE(cp.native_subgraph_writes);
            EXPECT_EQ(cp.native_subgraph_writes->size(), slice.size());
        } else {
            EXPECT_FALSE(cp.native_subgraph_writes);
        }
    }
    EXPECT_TRUE(saw_v2);
    EXPECT_EQ(total_entries, 20u);
}

void copy_pending_writes(CheckpointStore& store, const std::string& thread_id,
                         const std::string& from_cp_id, const std::string& to_cp_id) {
    for (const auto& pw : store.get_writes(thread_id, from_cp_id)) {
        store.put_writes(thread_id, to_cp_id, pw);
    }
}

#ifdef NEOGRAPH_TESTS_HAVE_SQLITE
struct ScopedUnitCSqlitePath {
    std::filesystem::path path;
    ScopedUnitCSqlitePath()
        : path(std::filesystem::temp_directory_path() /
               ("neograph_unitc_" + Checkpoint::generate_id() + ".sqlite3")) {}
    ~ScopedUnitCSqlitePath() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};
#endif

}  // namespace

TEST(SubgraphPersistence, DeltaJournalChainBoundsPerCheckpointSizeAndReplaysAllStepsMemory) {
    auto store = std::make_shared<InMemoryCheckpointStore>();
    verify_20_step_delta_chain(store, "mem20", true);
}

TEST(SubgraphPersistence, DeltaJournalMidChainInterruptResumeMemory) {
    auto store = std::make_shared<InMemoryCheckpointStore>();
    auto engine = make_unit_c_parent("mem_int", 10, 5, store);
    const std::string root_thread = "unitc-int-mem-" + Checkpoint::generate_id();
    auto paused = engine->run(run_on(root_thread));
    ASSERT_TRUE(paused.interrupted);

    auto inspected = engine->inspect_nested_checkpoint(root_thread, {child_path("")});
    ASSERT_TRUE(inspected);
    EXPECT_EQ(inspected->checkpoint.metadata.at("_neograph").at("subgraph_write_journal_version"), 2);

    auto resumed = engine->resume(root_thread, json{{"approved", true}});
    ASSERT_FALSE(resumed.interrupted);
    const auto history = resumed.channel<json>("history");
    ASSERT_EQ(history.size(), 10u);
    for (std::size_t i = 0; i < 10u; ++i) {
        EXPECT_EQ(history[i], "step-" + std::to_string(i));
    }
}

TEST(SubgraphPersistence, DeltaJournalUpdateStateMidChainAndResumeMemory) {
    auto store = std::make_shared<InMemoryCheckpointStore>();
    std::shared_ptr<GraphEngine> child;
    auto engine = make_unit_c_parent("mem_upd", 10, 5, store, &child);
    const std::string root_thread = "unitc-upd-mem-" + Checkpoint::generate_id();
    ASSERT_TRUE(engine->run(run_on(root_thread)).interrupted);

    auto inspected = engine->inspect_nested_checkpoint(root_thread, {child_path("")});
    ASSERT_TRUE(inspected);
    const std::string child_thread = inspected->thread_id;
    child->update_state(child_thread, json{{"note", "mid-chain-patch"}});

    auto resumed = engine->resume(root_thread, json{{"approved", true}});
    ASSERT_FALSE(resumed.interrupted);
    const auto history = resumed.channel<json>("history");
    ASSERT_EQ(history.size(), 10u);
    for (std::size_t i = 0; i < 10u; ++i) {
        EXPECT_EQ(history[i], "step-" + std::to_string(i));
    }
    auto after = store->load_latest(child_thread);
    ASSERT_TRUE(after);
    EXPECT_EQ(after->channel_values.at("channels").at("note").at("value"), "mid-chain-patch");
}

TEST(SubgraphPersistence, DeltaJournalForkMaterializesV1IndependentOfDeletedSourceMemory) {
    auto store = std::make_shared<InMemoryCheckpointStore>();
    std::shared_ptr<GraphEngine> child;
    auto engine = make_unit_c_parent("mem_fork", 10, 5, store, &child);
    const std::string root_thread = "unitc-fork-mem-" + Checkpoint::generate_id();
    ASSERT_TRUE(engine->run(run_on(root_thread)).interrupted);

    auto inspected = engine->inspect_nested_checkpoint(root_thread, {child_path("")});
    ASSERT_TRUE(inspected);
    const std::string child_thread = inspected->thread_id;
    ASSERT_EQ(inspected->checkpoint.metadata.at("_neograph").at("subgraph_write_journal_version"), 2);

    const std::string forked_thread = "unitc-forked-mem-" + Checkpoint::generate_id();
    const std::string forked_cp_id = child->fork(child_thread, forked_thread);
    store->delete_thread(child_thread);

    auto forked_cp = store->load_by_id(forked_cp_id);
    ASSERT_TRUE(forked_cp);
    const auto& ns = forked_cp->metadata.at("_neograph");
    EXPECT_EQ(ns.at("subgraph_write_journal_version"), 1);
    EXPECT_FALSE(ns.contains("subgraph_write_journal_base"));
    EXPECT_EQ(ns.at("subgraph_write_journal").size(), 5u);
    ASSERT_TRUE(forked_cp->native_subgraph_writes);
    EXPECT_EQ(forked_cp->native_subgraph_writes->size(), 5u);

    auto resumed = child->resume(forked_thread, json{{"approved", true}});
    ASSERT_FALSE(resumed.interrupted);
    const auto history = resumed.channel<json>("history");
    ASSERT_EQ(history.size(), 10u);
    for (std::size_t i = 0; i < 10u; ++i) {
        EXPECT_EQ(history[i], "step-" + std::to_string(i));
    }
}

TEST(SubgraphPersistence, DeltaJournalV1CompatResume) {
    auto store = std::make_shared<InMemoryCheckpointStore>();
    std::shared_ptr<GraphEngine> child;
    auto engine = make_unit_c_parent("v1_compat", 6, 3, store, &child);
    const std::string root_thread = "unitc-v1-" + Checkpoint::generate_id();
    ASSERT_TRUE(engine->run(run_on(root_thread)).interrupted);

    auto inspected = engine->inspect_nested_checkpoint(root_thread, {child_path("")});
    ASSERT_TRUE(inspected);
    const std::string child_thread = inspected->thread_id;
    auto leaf = *store->load_latest(child_thread);
    ASSERT_EQ(leaf.metadata.at("_neograph").at("subgraph_write_journal_version"), 2);

    const std::string tmp_fork = "unitc-v1-src-" + Checkpoint::generate_id();
    const auto forked_id = child->fork(child_thread, tmp_fork);
    auto forked_cp = *store->load_by_id(forked_id);
    store->delete_thread(tmp_fork);

    Checkpoint v1_leaf = leaf;
    v1_leaf.id = Checkpoint::generate_id();
    v1_leaf.metadata["_neograph"] = forked_cp.metadata.at("_neograph");
    v1_leaf.native_subgraph_writes = forked_cp.native_subgraph_writes;
    store->save(v1_leaf);
    copy_pending_writes(*store, child_thread, leaf.id, v1_leaf.id);

    auto resumed = engine->resume(root_thread, json{{"approved", true}});
    ASSERT_FALSE(resumed.interrupted);
    const auto history = resumed.channel<json>("history");
    ASSERT_EQ(history.size(), 6u);
    for (std::size_t i = 0; i < 6u; ++i) {
        EXPECT_EQ(history[i], "step-" + std::to_string(i));
    }
}

TEST(SubgraphPersistence, DeltaJournalFailsClosedOnCorruption) {
    auto setup = [](const std::string& tag) {
        auto store = std::make_shared<InMemoryCheckpointStore>();
        auto engine = make_unit_c_parent(tag, 5, 3, store);
        const std::string root_thread = "unitc-corrupt-" + tag + "-" + Checkpoint::generate_id();
        EXPECT_TRUE(engine->run(run_on(root_thread)).interrupted);
        auto inspected = engine->inspect_nested_checkpoint(root_thread, {child_path("")});
        EXPECT_TRUE(inspected);
        return std::tuple{store, std::move(engine), root_thread, inspected->thread_id};
    };

    // 1. Missing base checkpoint
    {
        auto [store, engine, root_thread, child_thread] = setup("c_missing");
        auto leaf = *store->load_latest(child_thread);
        leaf.id = Checkpoint::generate_id();
        leaf.metadata["_neograph"]["subgraph_write_journal_base"] = "nonexistent-cp-id";
        store->save(leaf);
        EXPECT_THROW((void)engine->resume(root_thread, json{{"approved", true}}), std::runtime_error);
    }

    // 2. Self-cycle
    {
        auto [store, engine, root_thread, child_thread] = setup("c_self");
        auto leaf = *store->load_latest(child_thread);
        leaf.id = Checkpoint::generate_id();
        leaf.metadata["_neograph"]["subgraph_write_journal_base"] = leaf.id;
        store->save(leaf);
        EXPECT_THROW((void)engine->resume(root_thread, json{{"approved", true}}), std::runtime_error);
    }

    // 3. Multi-node cycle
    {
        auto [store, engine, root_thread, child_thread] = setup("c_cycle");
        auto leaf = *store->load_latest(child_thread);
        Checkpoint ca = leaf;
        Checkpoint cb = leaf;
        ca.id = Checkpoint::generate_id();
        cb.id = Checkpoint::generate_id();
        ca.metadata["_neograph"]["subgraph_write_journal_base"] = cb.id;
        cb.metadata["_neograph"]["subgraph_write_journal_base"] = ca.id;
        store->save(ca);
        store->save(cb);
        leaf.id = Checkpoint::generate_id();
        leaf.metadata["_neograph"]["subgraph_write_journal_base"] = ca.id;
        store->save(leaf);
        EXPECT_THROW((void)engine->resume(root_thread, json{{"approved", true}}), std::runtime_error);
    }

    // 4. Cross-thread base checkpoint
    {
        auto [store, engine, root_thread, child_thread] = setup("c_thread");
        auto leaf = *store->load_latest(child_thread);
        Checkpoint foreign = leaf;
        foreign.id = Checkpoint::generate_id();
        foreign.thread_id = "foreign-thread-" + Checkpoint::generate_id();
        store->save(foreign);
        leaf.id = Checkpoint::generate_id();
        leaf.metadata["_neograph"]["subgraph_write_journal_base"] = foreign.id;
        store->save(leaf);
        EXPECT_THROW((void)engine->resume(root_thread, json{{"approved", true}}), std::runtime_error);
    }

    // 5. Cross-invocation base checkpoint (invocation_id and parent_call_id)
    {
        auto [store, engine, root_thread, child_thread] = setup("c_inv");
        auto leaf = *store->load_latest(child_thread);
        const auto base_id = leaf.metadata.at("_neograph").at("subgraph_write_journal_base").get<std::string>();
        auto base_cp = *store->load_by_id(base_id);
        base_cp.id = Checkpoint::generate_id();
        base_cp.metadata["_neograph"]["subgraph_invocation_id"] = "other-invocation";
        store->save(base_cp);
        leaf.id = Checkpoint::generate_id();
        leaf.metadata["_neograph"]["subgraph_write_journal_base"] = base_cp.id;
        store->save(leaf);
        EXPECT_THROW((void)engine->resume(root_thread, json{{"approved", true}}), std::runtime_error);
    }
    {
        auto [store, engine, root_thread, child_thread] = setup("c_call");
        auto leaf = *store->load_latest(child_thread);
        const auto base_id = leaf.metadata.at("_neograph").at("subgraph_write_journal_base").get<std::string>();
        auto base_cp = *store->load_by_id(base_id);
        base_cp.id = Checkpoint::generate_id();
        base_cp.metadata["_neograph"]["subgraph_parent_call_id"] = "other-parent-call";
        store->save(base_cp);
        leaf.id = Checkpoint::generate_id();
        leaf.metadata["_neograph"]["subgraph_write_journal_base"] = base_cp.id;
        store->save(leaf);
        EXPECT_THROW((void)engine->resume(root_thread, json{{"approved", true}}), std::runtime_error);
    }

    // 6. v1 carrying subgraph_write_journal_base
    {
        auto [store, engine, root_thread, child_thread] = setup("c_v1base");
        auto leaf = *store->load_latest(child_thread);
        leaf.id = Checkpoint::generate_id();
        leaf.metadata["_neograph"]["subgraph_write_journal_version"] = 1;
        store->save(leaf);
        EXPECT_THROW((void)engine->resume(root_thread, json{{"approved", true}}), std::runtime_error);

        std::shared_ptr<GraphEngine> fork_child;
        auto fork_store = std::make_shared<InMemoryCheckpointStore>();
        auto fork_eng = make_unit_c_parent("c_v1fork", 5, 3, fork_store, &fork_child);
        const std::string f_root = "unitc-corrupt-v1fork-" + Checkpoint::generate_id();
        ASSERT_TRUE(fork_eng->run(run_on(f_root)).interrupted);
        auto f_ins = fork_eng->inspect_nested_checkpoint(f_root, {child_path("")});
        ASSERT_TRUE(f_ins);
        auto f_leaf = *fork_store->load_latest(f_ins->thread_id);
        f_leaf.id = Checkpoint::generate_id();
        f_leaf.metadata["_neograph"]["subgraph_write_journal_version"] = 1;
        fork_store->save(f_leaf);
        EXPECT_THROW((void)fork_child->fork(f_ins->thread_id, f_root + "-forked"),
                     std::runtime_error);
    }

    // 7. Tampered metadata projection diverging from native_subgraph_writes custody
    {
        auto [store, engine, root_thread, child_thread] = setup("c_tamper");
        auto leaf = *store->load_latest(child_thread);
        ASSERT_TRUE(leaf.native_subgraph_writes);
        leaf.id = Checkpoint::generate_id();
        leaf.metadata["_neograph"]["subgraph_write_journal"] = json::array({
            {{"channel", "history"}, {"value", json::array({"tampered"})}, {"mode", "reduce"}},
        });
        store->save(leaf);
        try {
            (void)engine->resume(root_thread, json{{"approved", true}});
            FAIL() << "Expected NodeExecutionError for tampered native_subgraph_writes";
        } catch (const NodeExecutionError& err) {
            EXPECT_NE(std::string(err.what()).find("Subgraph journal projection differs"),
                      std::string::npos);
            EXPECT_THROW(std::rethrow_exception(err.cause()), std::invalid_argument);
        }
    }
}

#ifdef NEOGRAPH_TESTS_HAVE_SQLITE
TEST(SubgraphPersistence, DeltaJournalChainBoundsPerCheckpointSizeAndReplaysAllStepsSQLite) {
    ScopedUnitCSqlitePath db;
    auto store = std::make_shared<SqliteCheckpointStore>(db.path.string());
    verify_20_step_delta_chain(store, "sqlite20", false);
}

TEST(SubgraphPersistence, DeltaJournalMidChainInterruptResumeSQLite) {
    ScopedUnitCSqlitePath db;
    const std::string root_thread = "unitc-int-sqlite-" + Checkpoint::generate_id();
    {
        auto store = std::make_shared<SqliteCheckpointStore>(db.path.string());
        auto engine = make_unit_c_parent("sq_int", 10, 5, store);
        ASSERT_TRUE(engine->run(run_on(root_thread)).interrupted);
        auto inspected = engine->inspect_nested_checkpoint(root_thread, {child_path("")});
        ASSERT_TRUE(inspected);
        EXPECT_EQ(inspected->checkpoint.metadata.at("_neograph").at("subgraph_write_journal_version"), 2);
    }
    {
        auto store = std::make_shared<SqliteCheckpointStore>(db.path.string());
        auto engine = make_unit_c_parent("sq_int", 10, 5, store);
        auto resumed = engine->resume(root_thread, json{{"approved", true}});
        ASSERT_FALSE(resumed.interrupted);
        const auto history = resumed.channel<json>("history");
        ASSERT_EQ(history.size(), 10u);
        for (std::size_t i = 0; i < 10u; ++i) {
            EXPECT_EQ(history[i], "step-" + std::to_string(i));
        }
    }
}

TEST(SubgraphPersistence, DeltaJournalUpdateStateMidChainAndResumeSQLite) {
    ScopedUnitCSqlitePath db;
    const std::string root_thread = "unitc-upd-sqlite-" + Checkpoint::generate_id();
    std::string child_thread;
    {
        auto store = std::make_shared<SqliteCheckpointStore>(db.path.string());
        std::shared_ptr<GraphEngine> child;
        auto engine = make_unit_c_parent("sq_upd", 10, 5, store, &child);
        ASSERT_TRUE(engine->run(run_on(root_thread)).interrupted);
        auto inspected = engine->inspect_nested_checkpoint(root_thread, {child_path("")});
        ASSERT_TRUE(inspected);
        child_thread = inspected->thread_id;
        child->update_state(child_thread, json{{"note", "sqlite-mid-patch"}});
    }
    {
        auto store = std::make_shared<SqliteCheckpointStore>(db.path.string());
        auto engine = make_unit_c_parent("sq_upd", 10, 5, store);
        auto resumed = engine->resume(root_thread, json{{"approved", true}});
        ASSERT_FALSE(resumed.interrupted);
        const auto history = resumed.channel<json>("history");
        ASSERT_EQ(history.size(), 10u);
        for (std::size_t i = 0; i < 10u; ++i) {
            EXPECT_EQ(history[i], "step-" + std::to_string(i));
        }
        auto after = store->load_latest(child_thread);
        ASSERT_TRUE(after);
        EXPECT_EQ(after->channel_values.at("channels").at("note").at("value"), "sqlite-mid-patch");
    }
}

TEST(SubgraphPersistence, DeltaJournalForkMaterializesV1IndependentOfDeletedSourceSQLite) {
    ScopedUnitCSqlitePath db;
    const std::string root_thread = "unitc-fork-sqlite-" + Checkpoint::generate_id();
    const std::string forked_thread = "unitc-forked-sqlite-" + Checkpoint::generate_id();
    std::string forked_cp_id;
    {
        auto store = std::make_shared<SqliteCheckpointStore>(db.path.string());
        std::shared_ptr<GraphEngine> child;
        auto engine = make_unit_c_parent("sq_fork", 10, 5, store, &child);
        ASSERT_TRUE(engine->run(run_on(root_thread)).interrupted);
        auto inspected = engine->inspect_nested_checkpoint(root_thread, {child_path("")});
        ASSERT_TRUE(inspected);
        const std::string child_thread = inspected->thread_id;
        forked_cp_id = child->fork(child_thread, forked_thread);
        store->delete_thread(child_thread);
    }
    {
        auto store = std::make_shared<SqliteCheckpointStore>(db.path.string());
        auto forked_cp = store->load_by_id(forked_cp_id);
        ASSERT_TRUE(forked_cp);
        const auto& ns = forked_cp->metadata.at("_neograph");
        EXPECT_EQ(ns.at("subgraph_write_journal_version"), 1);
        EXPECT_FALSE(ns.contains("subgraph_write_journal_base"));
        EXPECT_EQ(ns.at("subgraph_write_journal").size(), 5u);
        EXPECT_FALSE(forked_cp->native_subgraph_writes);

        std::shared_ptr<GraphEngine> child;
        (void)make_unit_c_parent("sq_fork", 10, 5, store, &child);
        auto resumed = child->resume(forked_thread, json{{"approved", true}});
        ASSERT_FALSE(resumed.interrupted);
        const auto history = resumed.channel<json>("history");
        ASSERT_EQ(history.size(), 10u);
        for (std::size_t i = 0; i < 10u; ++i) {
            EXPECT_EQ(history[i], "step-" + std::to_string(i));
        }
    }
}
#endif

namespace {

class FailingSaveStore final : public InMemoryCheckpointStore {
public:
    explicit FailingSaveStore(int fail_on_child_save_call)
        : fail_on_child_save_call_(fail_on_child_save_call) {}

    void save(const Checkpoint& cp) override {
        record_and_maybe_fail(cp);
        InMemoryCheckpointStore::save(cp);
    }
    void save(const Checkpoint& cp, const CheckpointWriteFence& fence) override {
        record_and_maybe_fail(cp);
        InMemoryCheckpointStore::save(cp, fence);
    }

    std::string last_child_thread() const { return last_child_thread_; }

private:
    void record_and_maybe_fail(const Checkpoint& cp) {
        if (cp.thread_id.rfind("subgraph/", 0) == 0) {
            last_child_thread_ = cp.thread_id;
            if (++child_save_calls_ == fail_on_child_save_call_) {
                throw std::runtime_error("injected child checkpoint save failure");
            }
        }
    }

    int fail_on_child_save_call_ = 0;
    int child_save_calls_ = 0;
    std::string last_child_thread_;
};

}  // namespace

TEST(SubgraphPersistence, DeltaJournalPerInvocationIsolatesRunsAndResumesMidChain) {
    auto store = std::make_shared<InMemoryCheckpointStore>();
    auto engine = make_unit_c_parent("per_inv_chain", 10, 5, store, nullptr,
                                     SubgraphPersistence::PerInvocation);
    const std::string root_thread = "unitc-perinv-" + Checkpoint::generate_id();

    auto paused_a = engine->run(run_on(root_thread));
    ASSERT_TRUE(paused_a.interrupted);
    auto ins_a = engine->inspect_nested_checkpoint(root_thread, {child_path("")});
    ASSERT_TRUE(ins_a);
    EXPECT_EQ(ins_a->checkpoint.metadata.at("_neograph").at("subgraph_write_journal_version"), 2);

    auto res_a = engine->resume(root_thread, json{{"approved", true}});
    ASSERT_FALSE(res_a.interrupted);
    const auto hist_a = res_a.channel<json>("history");
    ASSERT_EQ(hist_a.size(), 10u);
    for (std::size_t i = 0; i < 10u; ++i) {
        EXPECT_EQ(hist_a[i], "step-" + std::to_string(i));
    }

    // Second invocation on the same root thread must use a fresh child namespace starting at step-0.
    auto paused_b = engine->run(run_on(root_thread));
    ASSERT_TRUE(paused_b.interrupted);
    auto ins_b = engine->inspect_nested_checkpoint(root_thread, {child_path("")});
    ASSERT_TRUE(ins_b);
    EXPECT_NE(ins_a->thread_id, ins_b->thread_id);
    EXPECT_EQ(ins_b->checkpoint.metadata.at("_neograph").at("subgraph_write_journal_version"), 2);

    auto res_b = engine->resume(root_thread, json{{"approved", true}});
    ASSERT_FALSE(res_b.interrupted);
    const auto hist_b = res_b.channel<json>("history");
    ASSERT_EQ(hist_b.size(), 10u);
    for (std::size_t i = 0; i < 10u; ++i) {
        EXPECT_EQ(hist_b[i], "step-" + std::to_string(i));
    }
}

TEST(SubgraphPersistence, DeltaJournalSaveFailureAndFencingPreserveChain) {
    // 1. Save failure mid-chain leaves only prior durable v1->v2 slices with no dangling base.
    {
        auto failing = std::make_shared<FailingSaveStore>(6);
        auto engine = make_unit_c_parent("fail_save_chain", 10, -1, failing);
        const std::string root_thread = "unitc-failsave-" + Checkpoint::generate_id();
        EXPECT_THROW((void)engine->run(run_on(root_thread)), std::runtime_error);

        const std::string child_thread = failing->last_child_thread();
        ASSERT_FALSE(child_thread.empty());
        auto persisted = failing->list(child_thread, 50);
        ASSERT_EQ(persisted.size(), 5u);
        std::vector<Checkpoint> journal_cps;
        for (auto it = persisted.rbegin(); it != persisted.rend(); ++it) {
            if (it->metadata.is_object() && it->metadata.contains("_neograph") &&
                it->metadata["_neograph"].is_object() &&
                it->metadata["_neograph"].contains("subgraph_write_journal_version")) {
                journal_cps.push_back(*it);
            }
        }
        ASSERT_GE(journal_cps.size(), 4u);
        for (std::size_t i = 0; i < journal_cps.size(); ++i) {
            const auto& cp = journal_cps[i];
            const auto& ns = cp.metadata.at("_neograph");
            if (i == 0) {
                EXPECT_EQ(ns.at("subgraph_write_journal_version"), 1);
                EXPECT_FALSE(ns.contains("subgraph_write_journal_base"));
            } else {
                EXPECT_EQ(ns.at("subgraph_write_journal_version"), 2);
                const std::string base_id =
                    ns.at("subgraph_write_journal_base").get<std::string>();
                EXPECT_TRUE(failing->load_by_id(base_id).has_value());
            }
        }
    }

    // 2. Stale FencedCheckpointStore rejects resume after fence bump without corrupting delta chain;
    // the higher-fenced engine resumes cleanly and replays all 10 steps.
    {
        auto inner = std::make_shared<InMemoryCheckpointStore>();
        const CheckpointWriteFence f1{"scope-unitc-fence", "run-unitc-fence", 1};
        const CheckpointWriteFence f2{"scope-unitc-fence", "run-unitc-fence", 2};
        auto fenced1 = std::make_shared<FencedCheckpointStore>(inner, f1);
        auto fenced2 = std::make_shared<FencedCheckpointStore>(inner, f2);

        auto eng1 = make_unit_c_parent("fenced_unitc", 10, 5, fenced1);
        const std::string root_thread = "unitc-fence-" + Checkpoint::generate_id();
        auto paused = eng1->run(run_on(root_thread));
        ASSERT_TRUE(paused.interrupted);

        auto inspected = eng1->inspect_nested_checkpoint(root_thread, {child_path("")});
        ASSERT_TRUE(inspected);
        const std::string child_thread = inspected->thread_id;
        auto pre_fence_latest = inner->load_latest(child_thread);
        ASSERT_TRUE(pre_fence_latest);
        EXPECT_EQ(pre_fence_latest->metadata.at("_neograph").at("subgraph_write_journal_version"), 2);

        Checkpoint fence_bump;
        fence_bump.id = Checkpoint::generate_id();
        fence_bump.thread_id = "unitc-fence-bump-" + Checkpoint::generate_id();
        fenced2->save(fence_bump);

        EXPECT_THROW((void)eng1->resume(root_thread, json{{"approved", true}}), std::exception);
        auto after_rejected = inner->load_latest(child_thread);
        ASSERT_TRUE(after_rejected);
        EXPECT_EQ(after_rejected->id, pre_fence_latest->id);

        auto eng2 = make_unit_c_parent("fenced_unitc", 10, 5, fenced2);
        auto resumed = eng2->resume(root_thread, json{{"approved", true}});
        ASSERT_FALSE(resumed.interrupted);
        const auto history = resumed.channel<json>("history");
        ASSERT_EQ(history.size(), 10u);
        for (std::size_t i = 0; i < 10u; ++i) {
            EXPECT_EQ(history[i], "step-" + std::to_string(i));
        }
    }
}

#ifdef NEOGRAPH_TESTS_HAVE_POSTGRES
TEST(SubgraphPersistence, PostgreSQLDeltaJournalMidChainInterruptResume) {
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";

    struct ScopedPgCleanup {
        std::string url_str;
        std::string root;
        std::string child;
        ~ScopedPgCleanup() {
            try {
                PostgresCheckpointStore cleanup(url_str);
                if (!child.empty()) cleanup.delete_thread(child);
                if (!root.empty()) cleanup.delete_thread(root);
            } catch (...) {
            }
        }
    } cleanup{url, "unitc-pg-" + Checkpoint::generate_id(), ""};

    {
        auto store = std::make_shared<PostgresCheckpointStore>(url);
        auto engine = make_unit_c_parent("pg_unitc", 10, 5, store);
        auto paused = engine->run(run_on(cleanup.root));
        ASSERT_TRUE(paused.interrupted);

        auto inspected = engine->inspect_nested_checkpoint(cleanup.root, {child_path("")});
        ASSERT_TRUE(inspected);
        cleanup.child = inspected->thread_id;
        EXPECT_EQ(inspected->checkpoint.metadata.at("_neograph").at("subgraph_write_journal_version"), 2);
        EXPECT_FALSE(inspected->checkpoint.native_subgraph_writes);
    }

    {
        auto store = std::make_shared<PostgresCheckpointStore>(url);
        auto engine = make_unit_c_parent("pg_unitc", 10, 5, store);
        auto resumed = engine->resume(cleanup.root, json{{"approved", true}});
        ASSERT_FALSE(resumed.interrupted);
        const auto history = resumed.channel<json>("history");
        ASSERT_EQ(history.size(), 10u);
        for (std::size_t i = 0; i < 10u; ++i) {
            EXPECT_EQ(history[i], "step-" + std::to_string(i));
        }

        auto child_cps = store->list(cleanup.child, 50);
        std::vector<Checkpoint> journal_cps;
        for (auto it = child_cps.rbegin(); it != child_cps.rend(); ++it) {
            if (it->metadata.is_object() && it->metadata.contains("_neograph") &&
                it->metadata["_neograph"].is_object() &&
                it->metadata["_neograph"].contains("subgraph_write_journal_version")) {
                journal_cps.push_back(*it);
            }
        }
        ASSERT_GE(journal_cps.size(), 10u);
        bool saw_v2 = false;
        std::size_t total_entries = 0;
        for (std::size_t i = 0; i < journal_cps.size(); ++i) {
            const auto& ns = journal_cps[i].metadata.at("_neograph");
            const int ver = ns.at("subgraph_write_journal_version").get<int>();
            const auto& slice = ns.at("subgraph_write_journal");
            EXPECT_LE(slice.size(), 1u);
            total_entries += slice.size();
            EXPECT_FALSE(journal_cps[i].native_subgraph_writes);
            if (i == 0) {
                EXPECT_EQ(ver, 1);
                EXPECT_FALSE(ns.contains("subgraph_write_journal_base"));
            } else {
                saw_v2 = true;
                EXPECT_EQ(ver, 2);
                EXPECT_EQ(ns.at("subgraph_write_journal_base"), journal_cps[i - 1].id);
            }
        }
        EXPECT_TRUE(saw_v2);
        EXPECT_EQ(total_entries, 10u);
    }
}
#endif

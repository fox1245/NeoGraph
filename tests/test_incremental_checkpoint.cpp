// Verifies that InMemoryCheckpointStore deduplicates channel values by
// (thread_id, channel, version). Each test exercises one property the
// dedup contract has to satisfy: storage savings on unchanged channels,
// transparency of the dedup to callers (round-trip identity), and
// correct cleanup on delete_thread / fork.

#include <gtest/gtest.h>
#include <neograph/async/run_sync.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/graph/coordinator.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/node.h>
#include <neograph/graph/registry.h>
#include <neograph/graph/state.h>
#include "../src/core/checkpoint_delta_internal.h"
#include "../src/core/managed_budget_journal.h"
#include <neograph/provider_outcome_codec.h>
#include <codecs/chat.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

using namespace neograph::graph;
using json = neograph::json;

namespace {

// Build a Checkpoint whose channel_values matches the shape produced by
// GraphState::serialize() — one "channels" object keyed by name, each
// entry carrying value+version. Tests use this so they exercise the
// same on-the-wire shape the engine actually saves.
Checkpoint make_state_cp(const std::string& thread_id,
                         int step,
                         const std::map<std::string, std::pair<json, uint64_t>>& channels) {
    Checkpoint cp;
    cp.id = Checkpoint::generate_id();
    cp.thread_id = thread_id;
    cp.step = step;
    cp.timestamp = step * 1000;
    cp.next_nodes = {"__end__"};
    cp.interrupt_phase = CheckpointPhase::Completed;

    json cv = json::object();
    json chs = json::object();
    for (const auto& [name, vv] : channels) {
        json entry = json::object();
        entry["value"] = vv.first;
        entry["version"] = vv.second;
        chs[name] = entry;
    }
    cv["channels"] = chs;
    cv["global_version"] = static_cast<uint64_t>(channels.size());
    cp.channel_values = cv;
    return cp;
}

} // namespace

// Three super-steps where only one channel ("counter") changes each
// step. The other channel ("config") stays at version=1 across all
// three. Without dedup that would be 6 stored values; with dedup the
// "config" entry is shared, so we expect 4 distinct blobs (3 counter +
// 1 config).
TEST(IncrementalCheckpoint, UnchangedChannelDedupedAcrossSteps) {
    InMemoryCheckpointStore store;
    json config = json::object();
    config["model"] = "claude";

    store.save(make_state_cp("t", 0, {{"counter", {1, 2}}, {"config", {config, 1}}}));
    store.save(make_state_cp("t", 1, {{"counter", {2, 3}}, {"config", {config, 1}}}));
    store.save(make_state_cp("t", 2, {{"counter", {3, 4}}, {"config", {config, 1}}}));

    EXPECT_EQ(store.size(), 3u);
    EXPECT_EQ(store.blob_count(), 4u)
        << "expected 3 counter blobs + 1 shared config blob";
}

// Saving the same logical state twice (same versions, same values)
// must collapse to exactly one blob per channel. This is the strongest
// dedup guarantee — back-to-back idempotent saves cost no extra storage.
TEST(IncrementalCheckpoint, IdenticalStateAcrossCpsSharesBlobs) {
    InMemoryCheckpointStore store;
    store.save(make_state_cp("t", 0, {{"x", {42, 5}}, {"y", {"hi", 7}}}));
    store.save(make_state_cp("t", 1, {{"x", {42, 5}}, {"y", {"hi", 7}}}));

    EXPECT_EQ(store.size(), 2u);
    EXPECT_EQ(store.blob_count(), 2u);
}

// The full inline shape callers passed to save() must come back out of
// load_latest() unchanged. Dedup is a storage detail; the caller-facing
// Checkpoint must look identical to what they wrote.
TEST(IncrementalCheckpoint, RoundTripPreservesInlineShape) {
    InMemoryCheckpointStore store;
    json msgs = json::array();
    json m = json::object();
    m["role"] = "user";
    m["content"] = "hello";
    msgs.push_back(m);

    auto cp = make_state_cp("t", 0,
        {{"messages", {msgs, 3}}, {"counter", {7, 4}}});
    store.save(cp);

    auto loaded = store.load_latest("t");
    ASSERT_TRUE(loaded.has_value());
    ASSERT_TRUE(loaded->channel_values.contains("channels"));
    auto chs = loaded->channel_values["channels"];

    EXPECT_TRUE(chs.contains("messages"));
    EXPECT_TRUE(chs.contains("counter"));
    EXPECT_EQ(chs["counter"]["value"].get<int>(), 7);
    EXPECT_EQ(chs["counter"]["version"].get<uint64_t>(), 4u);
    EXPECT_EQ(chs["messages"]["value"][0]["content"].get<std::string>(), "hello");
}

// load_by_id and load_latest must produce the same materialized cp —
// they take different lookup paths but both must rehydrate from blobs.
TEST(IncrementalCheckpoint, LoadByIdMaterializesValues) {
    InMemoryCheckpointStore store;
    auto cp = make_state_cp("t", 0, {{"x", {99, 1}}});
    store.save(cp);

    auto by_id = store.load_by_id(cp.id);
    ASSERT_TRUE(by_id.has_value());
    EXPECT_EQ(by_id->channel_values["channels"]["x"]["value"].get<int>(), 99);
}

// list() returns the most-recent N cps; each must be rehydrated, not
// returned as bare shells — older code reading list() relied on inline
// channel_values being present.
TEST(IncrementalCheckpoint, ListMaterializesEachCheckpoint) {
    InMemoryCheckpointStore store;
    store.save(make_state_cp("t", 0, {{"x", {1, 1}}}));
    store.save(make_state_cp("t", 1, {{"x", {2, 2}}}));

    auto cps = store.list("t");
    ASSERT_EQ(cps.size(), 2u);
    // list returns newest first
    EXPECT_EQ(cps[0].channel_values["channels"]["x"]["value"].get<int>(), 2);
    EXPECT_EQ(cps[1].channel_values["channels"]["x"]["value"].get<int>(), 1);
}

// delete_thread must drop the thread's blobs too. Otherwise a
// long-running process accumulates dead blobs from deleted threads —
// the very leak that motivates dedup in the first place.
TEST(IncrementalCheckpoint, DeleteThreadDropsBlobs) {
    InMemoryCheckpointStore store;
    store.save(make_state_cp("ta", 0, {{"x", {1, 1}}, {"y", {2, 2}}}));
    store.save(make_state_cp("tb", 0, {{"x", {3, 1}}, {"y", {4, 2}}}));
    EXPECT_EQ(store.blob_count(), 4u);

    store.delete_thread("ta");
    EXPECT_EQ(store.blob_count(), 2u)
        << "tb's blobs must remain; only ta's must be evicted";

    auto loaded = store.load_latest("tb");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->channel_values["channels"]["x"]["value"].get<int>(), 3);
}

// Forking re-saves the source cp under a new thread_id. The blob layer
// re-keys by the new thread_id, so the fork's blobs are independent of
// the source's — deleting the source thread must not corrupt the fork.
TEST(IncrementalCheckpoint, ForkBlobsIndependentOfSource) {
    InMemoryCheckpointStore store;
    auto src_cp = make_state_cp("src", 0, {{"x", {123, 1}}});
    store.save(src_cp);

    // Simulate fork: load source cp (now fully inline), reassign thread_id,
    // save under new thread. This is what GraphEngine::fork does.
    auto loaded = store.load_by_id(src_cp.id);
    ASSERT_TRUE(loaded.has_value());
    Checkpoint forked = *loaded;
    forked.id = Checkpoint::generate_id();
    forked.thread_id = "fork";
    store.save(forked);

    // Now blobs exist under both ("src", "x", 1) and ("fork", "x", 1).
    EXPECT_EQ(store.blob_count(), 2u);

    // Deleting the source must not corrupt the fork.
    store.delete_thread("src");
    auto fork_loaded = store.load_latest("fork");
    ASSERT_TRUE(fork_loaded.has_value());
    EXPECT_EQ(fork_loaded->channel_values["channels"]["x"]["value"].get<int>(), 123);
}

// Channels carrying inline value+version that the caller passes in
// without dedup-friendly shape (e.g. legacy v1/v2 blobs reconstructed
// by a migration tool) must still round-trip — the join path falls
// through to the inline value when no blob is present.
TEST(IncrementalCheckpoint, LegacyInlineShapeStillRoundTrips) {
    InMemoryCheckpointStore store;
    Checkpoint cp;
    cp.id = Checkpoint::generate_id();
    cp.thread_id = "legacy";
    cp.step = 0;
    cp.timestamp = 1;
    cp.next_nodes = {"__end__"};
    cp.interrupt_phase = CheckpointPhase::Completed;

    // Caller hands us a cp with channel_values shaped like serialize()
    // output. The dedup splits it on save; on load the value is read
    // back from the blob. This is the same code path as fresh cps — no
    // legacy branch in the store. The "legacy" framing is conceptual:
    // any caller whose data already carries explicit version+value
    // (whether freshly written or migrated) goes through this path.
    cp.channel_values = make_state_cp("legacy", 0, {{"x", {7, 1}}}).channel_values;
    store.save(cp);

    auto loaded = store.load_latest("legacy");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->channel_values["channels"]["x"]["value"].get<int>(), 7);
}

namespace {

class DeltaInMemStepNode final : public GraphNode {
public:
    explicit DeltaInMemStepNode(std::string name) : name_(std::move(name)) {}
    asio::awaitable<NodeOutput> run(NodeInput in) override {
        const int cur = in.state.get("counter").is_number_integer()
                            ? in.state.get("counter").get<int>()
                            : 0;
        NodeOutput out;
        out.writes.push_back(ChannelWrite{"counter", json(cur + 1)});
        co_return out;
    }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

void register_delta_inmem_node() {
    static const bool registered = [] {
        NodeFactory::instance().register_type(
            "delta_inmem_test.inc",
            [](const std::string& name, const json&, const NodeContext&) {
                return std::make_unique<DeltaInMemStepNode>(name);
            },
            json{{"type", "object"}});
        return true;
    }();
    (void)registered;
}

json make_forty_channel_graph_def() {
    json channels = json::object();
    for (int i = 0; i < 40; ++i) {
        channels["c" + std::to_string(i)] = json{
            {"reducer", "overwrite"},
            {"initial", json{{"idx", i}, {"arr", json::array({i, i + 1})}, {"tag", "steady"}}}};
    }
    channels["counter"]  = json{{"reducer", "overwrite"}, {"initial", 0}};
    channels["bump_tag"] = json{{"reducer", "overwrite"}, {"initial", ""}};
    return json{
        {"name", "delta_inmem_40"},
        {"channels", std::move(channels)},
        {"nodes", json{{"bump", json{{"type", "delta_inmem_test.inc"}}}}},
        {"edges", json::array({json{{"from", "__start__"}, {"to", "bump"}},
                               json{{"from", "bump"}, {"to", "__end__"}}})}};
}

} // namespace

TEST(IncrementalCheckpointDelta, InMemoryFortyUnchangedChannelsContinueWithZeroBlobComparisons) {
    register_delta_inmem_node();
    auto store  = std::make_shared<InMemoryCheckpointStore>();
    EngineConfig config;
    config.checkpoint_store = store;
    config.stderr_notices   = false;
    config.worker_count     = 1;
    auto engine = GraphEngine::build(make_forty_channel_graph_def(), config);

    for (const char* turn : {"t1", "t2", "t3"}) {
        RunConfig run;
        run.thread_id        = "inmem-delta-40";
        run.resume_if_exists = true;
        run.input            = json{{"bump_tag", turn}};
        ASSERT_EQ(engine->run(run).status(), RunStatus::Completed);
    }

    EXPECT_EQ(store->blob_comparisons_for_test(), 0u);
    EXPECT_EQ(store->blob_values_walked_for_test(), 0u);

    const auto latest = store->load_latest("inmem-delta-40");
    ASSERT_TRUE(latest.has_value());
    const auto& chs = latest->channel_values.at("channels");
    EXPECT_EQ(chs.at("counter").at("value").get<int>(), 3);
    EXPECT_EQ(chs.at("bump_tag").at("value"), json("t3"));
    for (int i = 0; i < 40; ++i) {
        const json expected = json{{"idx", i}, {"arr", json::array({i, i + 1})}, {"tag", "steady"}};
        EXPECT_EQ(chs.at("c" + std::to_string(i)).at("value"), expected);
    }
}

TEST(IncrementalCheckpointDelta, InMemoryEngineResumeInheritsExistingBlobVariantAndRestoresExactValue) {
    register_delta_inmem_node();
    auto store = std::make_shared<InMemoryCheckpointStore>();
    const std::string tid = "inmem-delta-variant";

    // Base save + colliding variant save at the same (channel, version) key.
    store->save(make_state_cp(
        tid, 0,
        {{"c_col", {json("alpha"), 1}},
         {"c_keep", {json("keep-val"), 1}},
         {"counter", {json(0), 1}},
         {"bump_tag", {json("init"), 1}}}));
    auto variant_cp = make_state_cp(
        tid, 1,
        {{"c_col", {json("beta"), 1}},
         {"c_keep", {json("keep-val"), 1}},
         {"counter", {json(1), 2}},
         {"bump_tag", {json("v1"), 2}}});
    store->save(variant_cp);

    const auto comps_after_seed = store->blob_comparisons_for_test();
    ASSERT_GT(comps_after_seed, 0u);

    const json def = json{
        {"name", "delta_inmem_variant_resume"},
        {"channels",
         json{{"c_col", json{{"reducer", "overwrite"}, {"initial", "init"}}},
              {"c_keep", json{{"reducer", "overwrite"}, {"initial", "init"}}},
              {"counter", json{{"reducer", "overwrite"}, {"initial", 0}}},
              {"bump_tag", json{{"reducer", "overwrite"}, {"initial", ""}}}}},
        {"nodes", json{{"bump", json{{"type", "delta_inmem_test.inc"}}}}},
        {"edges", json::array({json{{"from", "__start__"}, {"to", "bump"}},
                               json{{"from", "bump"}, {"to", "__end__"}}})}};
    EngineConfig config;
    config.checkpoint_store = store;
    config.stderr_notices   = false;
    config.worker_count     = 1;
    auto engine = GraphEngine::build(def, config);

    RunConfig run;
    run.thread_id        = tid;
    run.resume_if_exists = true;
    run.input            = json{{"bump_tag", "t2"}};
    ASSERT_EQ(engine->run(run).status(), RunStatus::Completed);

    // Unchanged inherited variant channel must not re-compare or regress to base "alpha".
    EXPECT_EQ(store->blob_comparisons_for_test(), comps_after_seed);
    const auto latest = store->load_latest(tid);
    ASSERT_TRUE(latest.has_value());
    const auto& chs = latest->channel_values.at("channels");
    EXPECT_EQ(chs.at("c_col").at("value"), json("beta"));
    EXPECT_EQ(chs.at("c_keep").at("value"), json("keep-val"));
    EXPECT_EQ(chs.at("counter").at("value").get<int>(), 2);
    EXPECT_EQ(chs.at("bump_tag").at("value"), json("t2"));
}

TEST(IncrementalCheckpointDelta, FencedInMemoryManagedBudgetDeltaRunPreservesStateAndLineage) {
    auto inmem = std::make_shared<InMemoryCheckpointStore>();
    const std::string owner = "inc-mb-owner";
    const std::string run_id = "inc-mb-run";
    auto fenced = std::make_shared<FencedCheckpointStore>(inmem, owner, run_id, std::uint64_t{2});
    auto stale_fenced = std::make_shared<FencedCheckpointStore>(inmem, owner, run_id, std::uint64_t{1});

    ManagedBudgetLeaseScope mb_scope;
    mb_scope.owner_scope      = owner;
    mb_scope.thread_id        = "inc-mb-thread";
    mb_scope.graph_identity   = "inc-mb-graph";
    mb_scope.original_ceiling = 500;
    auto lease = fenced->acquire_managed_budget_lease(mb_scope, "", "");
    ASSERT_NE(lease, nullptr);

    const json owned_head = {
        {"schema", "neograph.managed-bank-head/v1"},
        {"scope", {
            {"owner_scope", mb_scope.owner_scope},
            {"thread_id", mb_scope.thread_id},
            {"storage_thread_id", mb_scope.thread_id},
            {"graph_identity", mb_scope.graph_identity},
            {"original_ceiling", mb_scope.original_ceiling},
            {"original_deadline_ticks", nullptr},
            {"deadline_clock_identity", ""},
        }},
        {"bank_generation", lease->bank_generation()},
        {"head_checkpoint_id", ""},
        {"head_commitment", ""},
        {"revision", lease->revision()},
        {"actor", lease->actor_id()},
        {"state", "owned"},
        {"charged", std::uint64_t{0}},
        {"reserved", std::uint64_t{0}},
        {"pending_count", std::uint64_t{0}},
        {"effect_dedup", json::object()},
        {"provider_effects", json::array()},
        {"reports", neograph::provider_codec::encode_usage(sp::Usage{})},
        {"has_report", false},
        {"report_effects", json::array()},
        {"source_consumed", false},
        {"publication_count", std::uint64_t{0}},
    };
    detail::ManagedBudgetJournalAccess::bind_cpp_native_retention(lease, owned_head);

    const json authority_data = {
        {"schema", "neograph.graph-managed-bank/v1"},
        {"charged", std::uint64_t{0}},
        {"reserved", std::uint64_t{0}},
        {"provider_effects", json::array()},
        {"reports", neograph::provider_codec::encode_usage(sp::Usage{})},
        {"has_report", false},
        {"ceiling", mb_scope.original_ceiling},
        {"owner_scope", mb_scope.owner_scope},
        {"thread_id", mb_scope.thread_id},
        {"graph_identity", mb_scope.graph_identity},
    };
    std::map<std::string, std::pair<json, uint64_t>> chs;
    for (int i = 0; i < 20; ++i) {
        chs["k" + std::to_string(i)] = {json{{"k", i}, {"v", "unchanged"}}, 1};
    }
    chs["step_val"] = {json(1), 1};

    Checkpoint cp0 = make_state_cp(mb_scope.thread_id, 0, chs);
    cp0.channel_values["provider_managed_budget"] = json{{"data", authority_data}};
    const auto tok0 = detail::CheckpointDeltaAccess::publish_managed_budget_with_delta(
        *fenced, lease, cp0, nullptr);
    ASSERT_NE(tok0, 0u);

    // Lower fence must still be refused after fenced checkpoint publication raised stored fence.
    EXPECT_THROW(stale_fenced->save(make_state_cp(mb_scope.thread_id, 1, {{"step_val", {json(99), 2}}})),
                 CheckpointWriteFenceError);

    chs["step_val"] = {json(2), 2};
    Checkpoint cp1 = make_state_cp(mb_scope.thread_id, 1, chs);
    cp1.parent_id = cp0.id;
    cp1.channel_values["provider_managed_budget"] = json{{"data", authority_data}};
    detail::CheckpointSaveDelta delta1;
    delta1.parent_id    = cp0.id;
    delta1.parent_token = tok0;
    for (int i = 0; i < 20; ++i) delta1.inherited_channels.insert("k" + std::to_string(i));

    const auto tok1 = detail::CheckpointDeltaAccess::publish_managed_budget_with_delta(
        *fenced, lease, cp1, &delta1);
    ASSERT_NE(tok1, 0u);
    EXPECT_EQ(inmem->blob_comparisons_for_test(), 0u);

    chs["step_val"] = {json(3), 3};
    Checkpoint cp2 = make_state_cp(mb_scope.thread_id, 2, chs);
    cp2.parent_id = cp1.id;
    cp2.channel_values["provider_managed_budget"] = json{{"data", authority_data}};
    auto delta2 = std::make_shared<detail::CheckpointSaveDelta>();
    delta2->parent_id    = cp1.id;
    delta2->parent_token = tok1;
    for (int i = 0; i < 20; ++i) delta2->inherited_channels.insert("k" + std::to_string(i));

    const auto tok2 = neograph::async::run_sync(
        detail::CheckpointDeltaAccess::publish_managed_budget_with_delta_async(
            fenced, lease, cp2, delta2));
    EXPECT_NE(tok2, 0u);
    EXPECT_EQ(inmem->blob_comparisons_for_test(), 0u);

    const auto latest = fenced->load_latest(mb_scope.thread_id);
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, cp2.id);
    EXPECT_EQ(latest->channel_values.at("channels").at("step_val").at("value").get<int>(), 3);
    for (int i = 0; i < 20; ++i) {
        EXPECT_EQ(latest->channel_values.at("channels").at("k" + std::to_string(i)).at("value"),
                  json({{"k", i}, {"v", "unchanged"}}));
    }
}

TEST(IncrementalCheckpointDelta, InMemoryDirectSaveOverwriteEvictsStaleParentLineage) {
    InMemoryCheckpointStore store;

    const auto cp1 = make_state_cp("t-inmem-evict", 0, {{"c0", {json("orig"), 1}}, {"counter", {json(1), 1}}});
    const auto tok1 = detail::CheckpointDeltaAccess::save_with_delta(store, cp1, nullptr);
    ASSERT_NE(tok1, 0u);

    // Direct save overwrites cp1.id with the SAME version=1 but DIFFERENT value (#604).
    auto direct_overwrite = make_state_cp(
        "t-inmem-evict", 0, {{"c0", {json("direct-overwrite"), 1}}, {"counter", {json(1), 1}}});
    direct_overwrite.id = cp1.id;
    store.save(direct_overwrite);

    // Claiming cp1 as inherited parent using pre-overwrite tok1 must NOT skip c0 ("direct-overwrite").
    detail::CheckpointSaveDelta stale_delta;
    stale_delta.parent_id    = cp1.id;
    stale_delta.parent_token = tok1;
    stale_delta.inherited_channels.insert("c0");

    auto cp2 = make_state_cp("t-inmem-evict", 1, {{"c0", {json("orig"), 1}}, {"counter", {json(2), 2}}});
    cp2.parent_id = cp1.id;
    const auto tok2 = detail::CheckpointDeltaAccess::commit_step_with_delta(
        store, cp2, nullptr, "", &stale_delta);
    EXPECT_NE(tok2, 0u);

    const auto loaded = store.load_latest("t-inmem-evict");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->channel_values.at("channels").at("c0").at("value"), json("orig"));
    EXPECT_EQ(loaded->channel_values.at("channels").at("counter").at("value").get<int>(), 2);
}

TEST(IncrementalCheckpointDelta, FencedCheckpointCoordinatorDeltaRunAndStaleFenceRefusal) {
    auto inmem = std::make_shared<InMemoryCheckpointStore>();
    const std::string owner = "coord-fenced-owner";
    const std::string run_id = "coord-fenced-run";
    auto fenced = std::make_shared<FencedCheckpointStore>(inmem, owner, run_id, std::uint64_t{2});
    auto stale_fenced = std::make_shared<FencedCheckpointStore>(inmem, owner, run_id, std::uint64_t{1});

    const std::string tid = "coord-fenced-thread";
    CheckpointCoordinator coord(fenced, tid);
    auto overwrite_fn = ReducerRegistry::instance().get("overwrite");

    GraphState state;
    for (int i = 0; i < 20; ++i) {
        state.init_channel("k" + std::to_string(i), ReducerType::OVERWRITE, overwrite_fn,
                           json{{"k", i}, {"v", "unchanged"}});
    }
    state.init_channel("step_val", ReducerType::OVERWRITE, overwrite_fn, json(1));

    const std::string cp0_id = neograph::async::run_sync(
        coord.save_super_step_async(state, "n0", {"n1"}, CheckpointPhase::Completed, 0, "", {}));
    ASSERT_FALSE(cp0_id.empty());

    // Lower fence must be refused after fenced save raised stored fence.
    EXPECT_THROW(stale_fenced->save(make_state_cp(tid, 1, {{"step_val", {json(99), 2}}})),
                 CheckpointWriteFenceError);

    const auto comparisons_before = inmem->blob_comparisons_for_test();
    state.write("step_val", json(2));
    const Checkpoint cp1 = neograph::async::run_sync(
        coord.commit_super_step_async(state, "n1", {"n2"}, 1, cp0_id, {}));
    EXPECT_EQ(inmem->blob_comparisons_for_test(), comparisons_before);

    state.write("step_val", json(3));
    const Checkpoint cp2 = neograph::async::run_sync(
        coord.commit_super_step_async(state, "n2", {"__end__"}, 2, cp1.id, {}));
    EXPECT_EQ(inmem->blob_comparisons_for_test(), comparisons_before);

    const auto latest = fenced->load_latest(tid);
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, cp2.id);
    EXPECT_EQ(latest->channel_values.at("channels").at("step_val").at("value").get<int>(), 3);
    for (int i = 0; i < 20; ++i) {
        EXPECT_EQ(latest->channel_values.at("channels").at("k" + std::to_string(i)).at("value"),
                  json({{"k", i}, {"v", "unchanged"}}));
    }
}

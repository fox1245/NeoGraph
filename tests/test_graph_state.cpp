#include <gtest/gtest.h>
#include <neograph/graph/state.h>
#include <neograph/graph/loader.h>
#include "../src/core/graph_state_internal.h"
#include "../src/core/json_tree.h"
#include <set>
#include <thread>
#include <vector>

using namespace neograph;
using namespace neograph::graph;

// Helper: get built-in reducer from registry
static ReducerFn overwrite_fn() { return ReducerRegistry::instance().get("overwrite"); }
static ReducerFn append_fn()    { return ReducerRegistry::instance().get("append"); }

// ── Overwrite Reducer ──

TEST(GraphState, OverwriteInit) {
    GraphState state;
    state.init_channel("status", ReducerType::OVERWRITE, overwrite_fn(), json("init"));
    EXPECT_EQ(state.get("status"), "init");
}

TEST(GraphState, OverwriteWrite) {
    GraphState state;
    state.init_channel("status", ReducerType::OVERWRITE, overwrite_fn(), json("init"));
    state.write("status", json("updated"));
    EXPECT_EQ(state.get("status"), "updated");
    EXPECT_EQ(state.channel_version("status"), 1);
}

TEST(GraphState, OverwriteMultipleWrites) {
    GraphState state;
    state.init_channel("val", ReducerType::OVERWRITE, overwrite_fn(), json(0));
    state.write("val", json(1));
    state.write("val", json(2));
    state.write("val", json(3));
    EXPECT_EQ(state.get("val"), 3);
    EXPECT_EQ(state.channel_version("val"), 3);
}

// ── Append Reducer ──

TEST(GraphState, AppendBasic) {
    GraphState state;
    state.init_channel("msgs", ReducerType::APPEND, append_fn(), json::array());
    state.write("msgs", json::array({"hello"}));
    state.write("msgs", json::array({"world"}));

    auto msgs = state.get("msgs");
    ASSERT_EQ(msgs.size(), 2);
    EXPECT_EQ(msgs[0], "hello");
    EXPECT_EQ(msgs[1], "world");
}

TEST(GraphState, BoundedRetentionKeepsNewestArrayValues) {
    GraphState state;
    const ChannelLifecyclePolicy lifecycle{
        ChannelRetentionPolicy::Bounded, 2, ChannelPersistencePolicy::Checkpoint};
    state.init_channel("events", ReducerType::APPEND, append_fn(), json::array(), lifecycle);
    state.write("events", json::array({1}));
    state.write("events", json::array({2}));
    state.write("events", json::array({3}));

    EXPECT_EQ(state.get("events"), json::array({2, 3}));
}

TEST(GraphState, LatestRetentionKeepsOneArrayValue) {
    GraphState state;
    const ChannelLifecyclePolicy lifecycle{
        ChannelRetentionPolicy::Latest, 0, ChannelPersistencePolicy::Checkpoint};
    state.init_channel("events", ReducerType::APPEND, append_fn(), json::array(), lifecycle);
    state.write("events", json::array({1, 2}));
    state.write("events", json::array({3, 4}));

    EXPECT_EQ(state.get("events"), json::array({4}));
}

TEST(GraphState, EphemeralChannelRequiresGuardToRestore) {
    GraphState state;
    const ChannelLifecyclePolicy lifecycle{
        ChannelRetentionPolicy::Unbounded, 0, ChannelPersistencePolicy::Ephemeral};
    state.init_channel("scratch", ReducerType::OVERWRITE, overwrite_fn(), json("initial"),
                       lifecycle);
    state.write("scratch", json("runtime"));
    const auto snapshot = state.serialize();
    EXPECT_FALSE(snapshot["channels"].contains("scratch"));

    GraphState restored;
    restored.init_channel("scratch", ReducerType::OVERWRITE, overwrite_fn(), json("initial"),
                          lifecycle);
    EXPECT_THROW(restored.restore(snapshot), std::runtime_error);
    EXPECT_EQ(restored.get("scratch"), "initial");
    EXPECT_THROW(restored.restore_runtime(snapshot), std::runtime_error);
}
TEST(GraphState, CheckpointGuardRejectsLostEphemeralWritesAndLegacySnapshots) {
    const ChannelLifecyclePolicy ephemeral{
        ChannelRetentionPolicy::Unbounded, 0, ChannelPersistencePolicy::Ephemeral};
    GraphState source;
    source.init_channel("scratch", ReducerType::OVERWRITE, overwrite_fn(), "initial",
                        ephemeral);
    source.init_channel("durable", ReducerType::APPEND, append_fn(), json::array());
    source.write("durable", json::array({1}));
    const auto safe_snapshot = source.serialize();
    const auto safe_guard = source.ephemeral_checkpoint_guard();

    GraphState resumed;
    resumed.init_channel("scratch", ReducerType::OVERWRITE, overwrite_fn(), "initial",
                         ephemeral);
    resumed.init_channel("durable", ReducerType::APPEND, append_fn(), json::array());
    resumed.restore_checkpoint(safe_snapshot, safe_guard);
    EXPECT_EQ(resumed.get("durable"), json::array({1}));
    EXPECT_THROW(resumed.restore_checkpoint(safe_snapshot, json()), std::runtime_error);

    source.write("scratch", "required");
    const auto unsafe_snapshot = source.serialize();
    EXPECT_FALSE(unsafe_snapshot["channels"].contains("scratch"));
    EXPECT_THROW(resumed.restore_checkpoint(unsafe_snapshot,
                                            source.ephemeral_checkpoint_guard()),
                 std::runtime_error);
    EXPECT_EQ(resumed.get("durable"), json::array({1}));
    EXPECT_EQ(resumed.get("scratch"), "initial");
    resumed.write("scratch", "live");
    EXPECT_THROW(resumed.restore_checkpoint(safe_snapshot, safe_guard),
                 std::runtime_error);
}


TEST(GraphState, IsolatedRuntimeSnapshotKeepsEphemeralValuesAndVersions) {
    const ChannelLifecyclePolicy ephemeral{
        ChannelRetentionPolicy::Unbounded, 0, ChannelPersistencePolicy::Ephemeral};
    GraphState source;
    source.init_channel("scratch", ReducerType::OVERWRITE, overwrite_fn(), "initial",
                        ephemeral);
    source.write("scratch", "live");
    const auto runtime = source.serialize_runtime();

    GraphState isolated;
    isolated.init_channel("scratch", ReducerType::OVERWRITE, overwrite_fn(), "initial",
                          ephemeral);
    isolated.restore_runtime(runtime);
    EXPECT_EQ(isolated.get("scratch"), "live");
    EXPECT_EQ(isolated.channel_version("scratch"), source.channel_version("scratch"));
    EXPECT_EQ(isolated.global_version(), source.global_version());
    EXPECT_FALSE(isolated.serialize()["channels"].contains("scratch"));
}

TEST(GraphState, AppendEmpty) {
    GraphState state;
    state.init_channel("msgs", ReducerType::APPEND, append_fn(), json::array());
    state.write("msgs", json::array());
    EXPECT_TRUE(state.get("msgs").empty());
}

// ── Custom Reducer ──

TEST(GraphState, CustomReducerSum) {
    auto sum_reducer = [](const json& current, const json& incoming) -> json {
        return current.get<int>() + incoming.get<int>();
    };
    GraphState state;
    state.init_channel("total", ReducerType::CUSTOM, sum_reducer, json(0));
    state.write("total", json(10));
    state.write("total", json(20));
    state.write("total", json(5));
    EXPECT_EQ(state.get("total"), 35);
}

// ── Batch Writes ──

TEST(GraphState, ApplyWritesAtomic) {
    GraphState state;
    state.init_channel("a", ReducerType::OVERWRITE, overwrite_fn(), json(0));
    state.init_channel("b", ReducerType::OVERWRITE, overwrite_fn(), json(0));

    std::vector<ChannelWrite> writes = {
        {"a", json(10)},
        {"b", json(20)}
    };
    state.apply_writes(writes);

    EXPECT_EQ(state.get("a"), 10);
    EXPECT_EQ(state.get("b"), 20);
}

// ── Serialization ──

TEST(GraphState, SerializeRestore) {
    GraphState state;
    state.init_channel("data", ReducerType::OVERWRITE, overwrite_fn(), json(42));
    state.init_channel("msgs", ReducerType::APPEND, append_fn(), json::array());
    state.write("msgs", json::array({"hello"}));

    auto snapshot = state.serialize();

    GraphState restored;
    restored.init_channel("data", ReducerType::OVERWRITE, nullptr);
    restored.init_channel("msgs", ReducerType::APPEND, append_fn(), json::array());
    restored.restore(snapshot);

    EXPECT_EQ(restored.get("data"), 42);
    EXPECT_EQ(restored.get("msgs").size(), 1);
    EXPECT_EQ(restored.get("msgs")[0], "hello");
}

// ── Channel Names ──

TEST(GraphState, ChannelNames) {
    GraphState state;
    state.init_channel("a", ReducerType::OVERWRITE, nullptr);
    state.init_channel("b", ReducerType::OVERWRITE, nullptr);
    state.init_channel("c", ReducerType::OVERWRITE, nullptr);

    auto names = state.channel_names();
    EXPECT_EQ(names.size(), 3);
}

// ── GetMessages Convenience ──

TEST(GraphState, GetMessages) {
    GraphState state;
    state.init_channel("messages", ReducerType::APPEND, append_fn(), json::array());

    json msg;
    to_json(msg, ChatMessage{"user", "hello"});
    state.write("messages", json::array({msg}));

    auto messages = state.get_messages();
    ASSERT_EQ(messages.size(), 1);
    EXPECT_EQ(messages[0].role, "user");
    EXPECT_EQ(messages[0].content, "hello");
}

// ── Non-existent Channel ──

TEST(GraphState, GetNonExistent) {
    GraphState state;
    auto val = state.get("nonexistent");
    EXPECT_TRUE(val.is_null());
}

TEST(GraphState, TypedChannelKeyReadsDeclaredValue) {
    GraphState state;
    state.init_channel("count", ReducerType::OVERWRITE, overwrite_fn(), json(7));

    const ChannelKey<int> count{"count"};
    EXPECT_EQ(state.get(count), 7);
    ASSERT_TRUE(state.try_get(count).has_value());
    EXPECT_EQ(*state.try_get(count), 7);
}

TEST(GraphState, TypedTryGetDistinguishesMissingFromTypeMismatch) {
    GraphState state;
    state.init_channel("status", ReducerType::OVERWRITE, overwrite_fn(), json("ready"));

    EXPECT_FALSE(state.try_get(ChannelKey<int>{"missing"}).has_value());
    EXPECT_THROW((void)state.try_get(ChannelKey<int>{"status"}), json::type_error);
}

// ── Global Version ──

TEST(GraphState, GlobalVersion) {
    GraphState state;
    state.init_channel("a", ReducerType::OVERWRITE, overwrite_fn(), json(0));
    state.init_channel("b", ReducerType::OVERWRITE, overwrite_fn(), json(0));

    EXPECT_EQ(state.global_version(), 0);
    state.write("a", json(1));
    EXPECT_EQ(state.global_version(), 1);
    state.write("b", json(2));
    EXPECT_EQ(state.global_version(), 2);
}

// ── Thread Safety ──

TEST(GraphState, ConcurrentWritesSafe) {
    GraphState state;
    auto sum_reducer = [](const json& current, const json& incoming) -> json {
        return current.get<int>() + incoming.get<int>();
    };
    state.init_channel("counter", ReducerType::CUSTOM, sum_reducer, json(0));

    constexpr int NUM_THREADS = 10;
    constexpr int WRITES_PER_THREAD = 100;

    std::vector<std::thread> threads;
    for (int i = 0; i < NUM_THREADS; ++i) {
        threads.emplace_back([&] {
            for (int j = 0; j < WRITES_PER_THREAD; ++j) {
                state.write("counter", json(1));
            }
        });
    }
    for (auto& t : threads) t.join();

    EXPECT_EQ(state.get("counter"), NUM_THREADS * WRITES_PER_THREAD);
}

// serialize / serialize_runtime / checkpoint_snapshot build their JSON in one
// document. Pin the shape, the order, the ephemeral handling, and that the
// snapshot owns its values (editing it must not reach back into the state).
TEST(GraphState, SnapshotHasTheDocumentedShapeAndOwnsItsValues) {
    GraphState state;
    state.init_channel("a", ReducerType::OVERWRITE, overwrite_fn(), json());
    state.init_channel("log", ReducerType::APPEND, append_fn(), json::array());
    state.write("a", json{{"k", json::array({1, "two"})}});
    state.write("log", json::array({1}));
    state.write("log", json::array({2}));

    const std::string expected =
        R"({"channels":{"a":{"value":{"k":[1,"two"]},"version":1},)"
        R"("log":{"value":[1,2],"version":3}},"global_version":3})";
    json snapshot = state.serialize();
    EXPECT_EQ(snapshot.dump(), expected);
    EXPECT_EQ(state.serialize_runtime().dump(), expected);
    EXPECT_EQ(state.checkpoint_snapshot().first.dump(), expected);

    snapshot["channels"]["a"]["value"]["k"][0] = 99;
    snapshot["channels"]["log"]["value"].push_back(3);
    EXPECT_EQ(state.get("a").dump(), R"({"k":[1,"two"]})");
    EXPECT_EQ(state.get("log"), json::array({1, 2}));
    EXPECT_EQ(state.serialize().dump(), expected);
}

TEST(GraphState, SnapshotOfOnlyEphemeralChannelsOmitsTheChannelMapUnlessRuntime) {
    const ChannelLifecyclePolicy ephemeral{
        ChannelRetentionPolicy::Unbounded, 0, ChannelPersistencePolicy::Ephemeral};
    GraphState state;
    state.init_channel("scratch", ReducerType::OVERWRITE, overwrite_fn(), json("x"), ephemeral);
    state.write("scratch", json("y"));

    EXPECT_EQ(state.serialize().dump(), R"({"global_version":1})");
    EXPECT_EQ(state.checkpoint_snapshot().first.dump(), R"({"global_version":1})");
    EXPECT_EQ(state.serialize_runtime().dump(),
              R"({"channels":{"scratch":{"value":"y","version":1}},"global_version":1})");
    EXPECT_EQ(GraphState{}.serialize().dump(), R"({"global_version":0})");
}

TEST(GraphState, NativeHistoryUnboundedAppendScalesAndPreservesReducerInvariants) {
    GraphState state;
    state.init_channel("messages", ReducerType::APPEND, append_fn(), json::array());

    constexpr std::size_t kTurns = 250;
    for (std::size_t i = 0; i < kTurns; ++i) {
        const auto msg = sp::Message{
            "", sp::Role::User, {sp::Text{"turn-" + std::to_string(i)}}};
        state.apply_writes({provider_messages_write({msg})});
    }

    const auto captured = state.captured_provider_messages("messages");
    ASSERT_TRUE(captured.has_value());
    ASSERT_EQ(captured->size(), kTurns);
    for (std::size_t i = 0; i < kTurns; ++i) {
        ASSERT_EQ((*captured)[i].parts.size(), 1U);
        EXPECT_EQ(std::get<sp::Text>((*captured)[i].parts[0]).value,
                  "turn-" + std::to_string(i));
    }

    // Overwrite clears and re-syncs history cleanly; subsequent appends work.
    const auto reset_msg = sp::Message{"", sp::Role::Assistant, {sp::Text{"reset"}}};
    state.apply_writes({provider_messages_write({reset_msg}, ChannelWrite::Mode::Overwrite)});
    const auto next_msg = sp::Message{"", sp::Role::User, {sp::Text{"after-reset"}}};
    state.apply_writes({provider_messages_write({next_msg})});
    const auto after_overwrite = state.get_provider_messages("messages");
    ASSERT_EQ(after_overwrite.size(), 2U);
    EXPECT_EQ(std::get<sp::Text>(after_overwrite[0].parts[0]).value, "reset");
    EXPECT_EQ(std::get<sp::Text>(after_overwrite[1].parts[0]).value, "after-reset");

    // Snapshot/restore round-trips keep the projection in sync across further appends.
    const auto [snap_json, snap_native] = state.checkpoint_snapshot();
    GraphState restored_native;
    restored_native.init_channel("messages", ReducerType::APPEND, append_fn(), json::array());
    restored_native.restore_checkpoint(snap_json, restored_native.ephemeral_checkpoint_guard(),
                                       snap_native);
    restored_native.apply_writes({provider_messages_write(
        {sp::Message{"", sp::Role::Assistant, {sp::Text{"resumed"}}}})});
    const auto resumed_msgs = restored_native.get_provider_messages("messages");
    ASSERT_EQ(resumed_msgs.size(), 3U);
    EXPECT_EQ(std::get<sp::Text>(resumed_msgs[2].parts[0]).value, "resumed");

    GraphState restored_runtime;
    restored_runtime.init_channel("messages", ReducerType::APPEND, append_fn(), json::array());
    restored_runtime.restore_runtime(state.serialize_runtime());
    restored_runtime.apply_writes({provider_messages_write(
        {sp::Message{"", sp::Role::User, {sp::Text{"rt"}}}})});
    EXPECT_EQ(restored_runtime.get_provider_messages("messages").size(), 3U);

    GraphState restored_durable;
    restored_durable.init_channel("messages", ReducerType::APPEND, append_fn(), json::array());
    state.set_portable_provider_history_without_archive(true);
    restored_durable.set_portable_provider_history_without_archive(true);
    restored_durable.restore(state.serialize());
    restored_durable.apply_writes({provider_messages_write(
        {sp::Message{"", sp::Role::User, {sp::Text{"dur"}}}})});
    EXPECT_EQ(restored_durable.get_provider_messages("messages").size(), 3U);

    GraphState copied;
    copied.init_channel("messages", ReducerType::APPEND, append_fn(), state.get("messages"));
    copied.copy_provider_history_from(state);
    copied.apply_writes({provider_messages_write(
        {sp::Message{"", sp::Role::User, {sp::Text{"copied"}}}})});
    const auto copied_msgs = copied.get_provider_messages("messages");
    ASSERT_EQ(copied_msgs.size(), 3U);
    EXPECT_EQ(std::get<sp::Text>(copied_msgs[0].parts[0]).value, "reset");
    EXPECT_EQ(std::get<sp::Text>(copied_msgs[1].parts[0]).value, "after-reset");
    EXPECT_EQ(std::get<sp::Text>(copied_msgs[2].parts[0]).value, "copied");

    // copy_provider_history_from must invalidate synced version stamps when channel versions collide.
    GraphState collision_src;
    collision_src.init_channel("messages", ReducerType::APPEND, append_fn(), json::array());
    collision_src.apply_writes({provider_messages_write(
        {sp::Message{"", sp::Role::User, {sp::Text{"src-0"}}}})});
    collision_src.apply_writes({provider_messages_write(
        {sp::Message{"", sp::Role::Assistant, {sp::Text{"src-1"}}}})});
    GraphState diverged;
    diverged.init_channel("messages", ReducerType::APPEND, append_fn(), json::array());
    diverged.apply_writes({provider_messages_write(
        {sp::Message{"", sp::Role::User, {sp::Text{"div-0"}}}})});
    diverged.apply_writes({provider_messages_write(
        {sp::Message{"", sp::Role::Assistant, {sp::Text{"div-1"}}}})});
    ASSERT_EQ(diverged.channel_version("messages"), collision_src.channel_version("messages"));
    diverged.copy_provider_history_from(collision_src);
    diverged.apply_writes({provider_messages_write(
        {sp::Message{"", sp::Role::User, {sp::Text{"div-2"}}}})});
    const auto diverged_msgs = diverged.get_provider_messages("messages");
    ASSERT_EQ(diverged_msgs.size(), 3U);
    EXPECT_EQ(std::get<sp::Text>(diverged_msgs[0].parts[0]).value, "div-0");
    EXPECT_EQ(std::get<sp::Text>(diverged_msgs[1].parts[0]).value, "div-1");
    EXPECT_EQ(std::get<sp::Text>(diverged_msgs[2].parts[0]).value, "div-2");

    // Bounded retention must keep bounding correctly even with built-in append.
    GraphState bounded;
    const ChannelLifecyclePolicy bounded_policy{
        ChannelRetentionPolicy::Bounded, 2, ChannelPersistencePolicy::Checkpoint};
    bounded.init_channel("messages", ReducerType::APPEND, append_fn(), json::array(),
                         bounded_policy);
    for (int i = 0; i < 4; ++i) {
        bounded.apply_writes({provider_messages_write(
            {sp::Message{"", sp::Role::User, {sp::Text{"b-" + std::to_string(i)}}}})});
    }
    const auto bounded_msgs = bounded.get_provider_messages("messages");
    ASSERT_EQ(bounded_msgs.size(), 2U);
    EXPECT_EQ(std::get<sp::Text>(bounded_msgs[0].parts[0]).value, "b-2");
    EXPECT_EQ(std::get<sp::Text>(bounded_msgs[1].parts[0]).value, "b-3");

    // Re-initializing the channel invalidates any synced projection stamp.
    state.init_channel("messages", ReducerType::APPEND, append_fn(), json::array());
    state.apply_writes({provider_messages_write(
        {sp::Message{"", sp::Role::User, {sp::Text{"reinit"}}}})});
    EXPECT_EQ(state.get_provider_messages("messages").size(), 1U);
}

TEST(GraphState, NativeHistoryCustomAppendReducerThatMutatesPrefixStillThrows) {
    GraphState state;
    auto       tampering_append = [](const json& current, const json& incoming) -> json {
        json result = current.is_array() ? current : json::array();
        if (!result.empty()) result[0] = json{{"role", "user"}, {"content", "tampered-prefix"}};
        if (incoming.is_array()) {
            for (const auto& item : incoming) result.push_back(item);
        }
        return result;
    };
    state.init_channel("messages", ReducerType::APPEND, tampering_append, json::array());
    state.apply_writes({provider_messages_write(
        {sp::Message{"", sp::Role::User, {sp::Text{"first"}}}})});
    EXPECT_THROW(
        state.apply_writes({provider_messages_write(
            {sp::Message{"", sp::Role::Assistant, {sp::Text{"second"}}}})}),
        std::invalid_argument);
}

TEST(GraphState, CloneRuntimeFromFreshStateIdAndIsolatesChannelsAndCowHistories) {
    const ChannelLifecyclePolicy ephemeral{
        ChannelRetentionPolicy::Unbounded, 0, ChannelPersistencePolicy::Ephemeral};

    GraphState src;
    src.init_channel("messages", ReducerType::APPEND, append_fn(), json::array());
    src.init_channel("payload", ReducerType::OVERWRITE, overwrite_fn(), json::object());
    src.init_channel("scratch", ReducerType::OVERWRITE, overwrite_fn(), json("init"), ephemeral);
    src.write("payload", json{{"shared", json::array({1, 2})}});
    src.write("scratch", json("ephemeral-live"));
    src.apply_writes({provider_messages_write(
        {sp::Message{"", sp::Role::User, {sp::Text{"turn-0"}}}})});

    const auto snap = [](const GraphState& st) {
        json values;
        std::shared_ptr<const NativeGraphCheckpoint> native;
        std::uint64_t state_id = 0;
        neograph::graph::detail::DurableChannelRevisions revs;
        neograph::graph::detail::GraphStateInternalAccess::capture_checkpoint_snapshot(
            st, false, values, native, state_id, revs);
        return std::make_pair(state_id, std::move(revs));
    };
    const auto [src_state_id, src_revs] = snap(src);

    // Concurrent worker clones must read shared immutable channels and COW provider
    // histories safely while mutating their own private copies independently.
    constexpr int kWorkers = 8;
    std::vector<std::thread> threads;
    std::vector<std::uint64_t> clone_ids(kWorkers, 0);
    std::vector<std::size_t> clone_msg_counts(kWorkers, 0);
    std::vector<int> clone_tags(kWorkers, -1);

    threads.reserve(kWorkers);
    for (int i = 0; i < kWorkers; ++i) {
        threads.emplace_back([&, i]() {
            GraphState clone;
            neograph::graph::detail::GraphStateInternalAccess::clone_runtime_from(clone, src);
            const auto [cid, crevs] = snap(clone);
            clone_ids[i] = cid;
            EXPECT_NE(cid, src_state_id);
            EXPECT_EQ(clone.get("scratch"), json("ephemeral-live"));
            EXPECT_EQ(clone.get("payload"), json({{"shared", json::array({1, 2})}}));

            clone.write("scratch", json("worker-" + std::to_string(i)));
            clone.write("payload", json{{"worker_tag", i}});
            clone.apply_writes({provider_messages_write(
                {sp::Message{"", sp::Role::Assistant, {sp::Text{"reply-" + std::to_string(i)}}}})});
            clone_msg_counts[i] = clone.get_provider_messages("messages").size();
            clone_tags[i] = clone.get("payload").at("worker_tag").get<int>();
        });
    }
    for (auto& t : threads) t.join();

    // Distinct state_ids across all clones; source state completely untouched.
    std::set<std::uint64_t> unique_ids{src_state_id};
    for (int i = 0; i < kWorkers; ++i) {
        EXPECT_TRUE(unique_ids.insert(clone_ids[i]).second);
        EXPECT_EQ(clone_msg_counts[i], 2u);
        EXPECT_EQ(clone_tags[i], i);
    }
    EXPECT_EQ(src.get("scratch"), json("ephemeral-live"));
    EXPECT_EQ(src.get("payload"), json({{"shared", json::array({1, 2})}}));
    const auto src_msgs = src.captured_provider_messages("messages");
    ASSERT_TRUE(src_msgs.has_value());
    ASSERT_EQ(src_msgs->size(), 1u);
    EXPECT_EQ(std::get<sp::Text>((*src_msgs)[0].parts[0]).value, "turn-0");
}

TEST(GraphState, ApplyInputKnownIgnoresUnknownKeysAndReducesKnownChannels) {
    GraphState state;
    state.init_channel("messages", ReducerType::APPEND, append_fn(), json::array());
    state.init_channel("count", ReducerType::OVERWRITE, overwrite_fn(), json(1));
    state.apply_writes({provider_messages_write(
        {sp::Message{"", sp::Role::User, {sp::Text{"seed"}}}})});

    const json next_msg = json{{"role", "assistant"}, {"content", "hello"}};
    neograph::graph::detail::GraphStateInternalAccess::apply_input_known(
        state,
        json{{"count", 42},
             {"unknown_key", "ignored"},
             {"messages", json::array({next_msg})},
             {"also_unknown", json::array({1, 2, 3})}});

    EXPECT_EQ(state.get("count"), 42);
    EXPECT_FALSE(state.has_channel("unknown_key"));
    const auto msgs = state.get_provider_messages("messages");
    ASSERT_EQ(msgs.size(), 2u);
    EXPECT_EQ(std::get<sp::Text>(msgs[0].parts[0]).value, "seed");
    EXPECT_EQ(std::get<sp::Text>(msgs[1].parts[0]).value, "hello");
    EXPECT_EQ(state.global_version(), 3u);
}

TEST(GraphState, InitChannelsResolvedMatchesInitChannelAndValidation) {
    const ChannelLifecyclePolicy bounded{
        ChannelRetentionPolicy::Bounded, 2, ChannelPersistencePolicy::Checkpoint};
    const ChannelLifecyclePolicy ephemeral{
        ChannelRetentionPolicy::Unbounded, 0, ChannelPersistencePolicy::Ephemeral};

    std::vector<neograph::graph::detail::GraphStateInternalAccess::ResolvedChannelSpec> specs = {
        {"items", ReducerType::APPEND, append_fn(), bounded,
         neograph::graph::detail::GraphStateInternalAccess::prepare_initial_value(
             json::array({1, 2, 3}), bounded)},
        {"scratch", ReducerType::OVERWRITE, overwrite_fn(), ephemeral,
         neograph::graph::detail::GraphStateInternalAccess::prepare_initial_value(json("ok"), ephemeral)},
        {"meta", ReducerType::OVERWRITE, overwrite_fn(), {},
         neograph::graph::detail::GraphStateInternalAccess::prepare_initial_value(
             json{{"nested", json::array({"a", "b"})}}, {})},
    };

    GraphState fast_state;
    neograph::graph::detail::GraphStateInternalAccess::init_channels_resolved(fast_state, specs);

    GraphState manual_state;
    manual_state.init_channel("items", ReducerType::APPEND, append_fn(), json::array({1, 2, 3}),
                              bounded);
    manual_state.init_channel("scratch", ReducerType::OVERWRITE, overwrite_fn(), json("ok"),
                              ephemeral);
    manual_state.init_channel("meta", ReducerType::OVERWRITE, overwrite_fn(),
                              json{{"nested", json::array({"a", "b"})}}, {});

    EXPECT_EQ(fast_state.serialize_runtime(), manual_state.serialize_runtime());
    EXPECT_EQ(fast_state.ephemeral_checkpoint_guard(), manual_state.ephemeral_checkpoint_guard());

    // Bounded retention with limit == 0 throws just like init_channel.
    const ChannelLifecyclePolicy bad_bounded{
        ChannelRetentionPolicy::Bounded, 0, ChannelPersistencePolicy::Checkpoint};
    EXPECT_THROW(
        neograph::graph::detail::GraphStateInternalAccess::prepare_initial_value(json(1), bad_bounded),
        std::invalid_argument);
    GraphState bad_state;
    EXPECT_THROW(
        neograph::graph::detail::GraphStateInternalAccess::init_channels_resolved(
            bad_state, {{"bad", ReducerType::APPEND, append_fn(), bad_bounded, json::array()}}),
        std::invalid_argument);
}

TEST(GraphStateTest, NormalizesMutablePathHandleSubnodeWithoutLeakingParentObject) {
    const json expected_written = json::array({
        {{"role", "user"}, {"content", "hello"}},
        {{"role", "assistant"}, {"content", "world"}},
    });
    const std::string expected_dump = expected_written.dump();

    json root = json::object();
    root["channels"]["messages"]["version"] = 3;
    root["channels"]["messages"]["value"]   = expected_written;

    json mut_sub = root.at("channels").at("messages").at("value");

    GraphState state;
    state.init_channel("messages", ReducerType::APPEND, append_fn(), json::array());
    state.write("messages", mut_sub);
    EXPECT_EQ(state.get("messages"), expected_written);
    EXPECT_EQ(state.get("messages").dump(), expected_dump);

    // Mutating the parent document after writing must never alias or mutate stored state.
    root["channels"]["messages"]["value"].push_back({{"role", "user"}, {"content", "mutated"}});
    EXPECT_EQ(state.get("messages"), expected_written);
    EXPECT_EQ(state.get("messages").dump(), expected_dump);

    // Same regression guard for restore_checkpoint when snapshot subnodes come from a mutable json document.
    const json expected_restored = json::array({{{"role", "user"}, {"content", "saved"}}});
    const std::string expected_restored_dump = expected_restored.dump();
    json snapshot = json::object();
    snapshot["global_version"]                      = 1;
    snapshot["channels"]["messages"]["version"]     = 1;
    snapshot["channels"]["messages"]["value"]       = expected_restored;
    GraphState restored;
    restored.init_channel("messages", ReducerType::APPEND, append_fn(), json::array());
    restored.restore_checkpoint(snapshot, json(), nullptr);
    EXPECT_EQ(restored.get("messages"), expected_restored);
    EXPECT_EQ(restored.get("messages").dump(), expected_restored_dump);
    snapshot["channels"]["messages"]["value"].push_back({{"role", "user"}, {"content", "after"}});
    EXPECT_EQ(restored.get("messages"), expected_restored);
    EXPECT_EQ(restored.get("messages").dump(), expected_restored_dump);
}

TEST(GraphStateTest, DurableChannelRevisionsHandlesInlineOverflowCopyMoveAndClear) {
    using neograph::graph::detail::DurableChannelRevisions;

    auto verify_seq = [](const DurableChannelRevisions& revs, std::size_t n) {
        ASSERT_EQ(revs.size(), n);
        EXPECT_EQ(revs.empty(), n == 0);
        for (std::size_t i = 0; i < n; ++i) {
            EXPECT_EQ(revs[i].name, "ch-" + std::to_string(i));
            EXPECT_EQ(revs[i].version, i + 10);
            EXPECT_EQ(revs[i].revision, i + 100);
        }
    };

    DurableChannelRevisions one;
    EXPECT_TRUE(one.empty());
    one.push_back("ch-0", 10, 100);
    verify_seq(one, 1);

    DurableChannelRevisions one_copy(one);
    verify_seq(one_copy, 1);

    DurableChannelRevisions inline_full;
    for (std::size_t i = 0; i < DurableChannelRevisions::kInlineCap; ++i) {
        inline_full.push_back("ch-" + std::to_string(i), i + 10, i + 100);
    }
    verify_seq(inline_full, DurableChannelRevisions::kInlineCap);

    DurableChannelRevisions many;
    for (std::size_t i = 0; i < 12; ++i) {
        many.push_back("ch-" + std::to_string(i), i + 10, i + 100);
    }
    verify_seq(many, 12);

    DurableChannelRevisions copied(many);
    verify_seq(copied, 12);
    one_copy = copied;
    verify_seq(one_copy, 12);

    // Self-copy assignment on overflowed instance.
    auto& self_copy_ref = one_copy;
    one_copy = self_copy_ref;
    verify_seq(one_copy, 12);

    // Overflowed -> inline-only copy assignment.
    one_copy = inline_full;
    verify_seq(one_copy, DurableChannelRevisions::kInlineCap);

    // Inline-only -> overflowed move assignment, then push after move-from.
    DurableChannelRevisions moved(std::move(copied));
    verify_seq(moved, 12);
    EXPECT_TRUE(copied.empty());
    copied.push_back("ch-0", 10, 100);
    verify_seq(copied, 1);

    DurableChannelRevisions assigned;
    assigned.push_back("stale", 1, 2);
    assigned = std::move(moved);
    verify_seq(assigned, 12);
    EXPECT_TRUE(moved.empty());

    // Self-move assignment on overflowed instance.
    auto& self_move_ref = assigned;
    assigned = std::move(self_move_ref);
    verify_seq(assigned, 12);

    // Inline-only -> overflowed target copy & move assignment.
    assigned = one;
    verify_seq(assigned, 1);
    assigned = std::move(copied);
    verify_seq(assigned, 1);
    EXPECT_TRUE(copied.empty());

    assigned.clear();
    EXPECT_TRUE(assigned.empty());
    EXPECT_EQ(assigned.size(), 0u);
    assigned.push_back("ch-0", 10, 100);
    verify_seq(assigned, 1);
}

TEST(GraphState, BuiltinAppendInPlaceParityRetentionIsolationAndScale) {
    // 1. Non-array initial value + scalar/array/empty appends + parity across Unbounded, Latest, Bounded.
    {
        GraphState state;
        state.init_channel("u", ReducerType::APPEND, append_fn(), json("not-an-array"));
        state.init_channel("l", ReducerType::APPEND, append_fn(), json::array({1, 2}),
                           ChannelLifecyclePolicy{ChannelRetentionPolicy::Latest, 0,
                                                  ChannelPersistencePolicy::Checkpoint});
        state.init_channel("b", ReducerType::APPEND, append_fn(), json::array({0}),
                           ChannelLifecyclePolicy{ChannelRetentionPolicy::Bounded, 3,
                                                  ChannelPersistencePolicy::Checkpoint});
        EXPECT_THROW(
            state.init_channel("b0", ReducerType::APPEND, append_fn(), json::array({"keep"}),
                               ChannelLifecyclePolicy{ChannelRetentionPolicy::Bounded, 0,
                                                      ChannelPersistencePolicy::Checkpoint}),
            std::invalid_argument);

        state.apply_writes({
            {"u", json("s1")},
            {"u", json::array({2, json{{"nested", 3}}})},
            {"u", json::array()},
            {"l", json::array()},
            {"b", json::array({1, 2})},
            {"b", json(3)},
            {"b", json::array({4, 5, 6, 7})},
        });
        EXPECT_EQ(state.get("u"), (json::array({"s1", 2, json{{"nested", 3}}})));
        EXPECT_EQ(state.get("l"), json::array({2}));
        EXPECT_EQ(state.get("b"), json::array({5, 6, 7}));

        state.write("l", json::array({8, 9}));
        EXPECT_EQ(state.get("l"), json::array({9}));
        state.write("l", json(10));
        EXPECT_EQ(state.get("l"), json::array({10}));
    }

    // 2. Mixed Reduce + Overwrite + Reduce in one batch + invalid later write freezes prior fast appends.
    {
        GraphState state;
        state.init_channel("msgs", ReducerType::APPEND, append_fn(), json::array({"a"}));
        EXPECT_THROW(state.apply_writes({
                         {"msgs", json::array({"b"})},
                         {"missing", json("x")},
                     }),
                     std::runtime_error);
        EXPECT_EQ(state.get("msgs"), (json::array({"a", "b"})));

        state.apply_writes({
            {"msgs", json::array({"c"})},
            {"msgs", json::array({"reset"}), ChannelWrite::Mode::Overwrite},
            {"msgs", json::array({"tail"})},
        });
        EXPECT_EQ(state.get("msgs"), (json::array({"reset", "tail"})));
    }

    // 3. Caller mutation isolation, read() copy isolation, and self-append aliasing.
    {
        GraphState state;
        state.init_channel("msgs", ReducerType::APPEND, append_fn(), json::array());
        json incoming = json::array({json{{"v", 1}}});
        state.apply_writes({{"msgs", incoming}});
        incoming[0]["v"] = 999;
        EXPECT_EQ(state.get("msgs")[0]["v"], 1);

        json snapshot = state.get("msgs");
        snapshot.push_back(json("external"));
        state.write("msgs", snapshot);  // snapshot derived from read + mutated
        EXPECT_EQ(state.get("msgs").size(), 3u);
        EXPECT_EQ(state.get("msgs")[0]["v"], 1);
        EXPECT_EQ(state.get("msgs")[1]["v"], 1);
        EXPECT_EQ(state.get("msgs")[2], "external");

        json aliased = json::array({1, 2});
        neograph::detail::JsonTree::append_array_in_place(aliased, aliased);
        EXPECT_EQ(aliased, (json::array({1, 2, 1, 2})));

        // Parsed (non-native yyjson) array append parity.
        json parsed_in = json::parse("[10, {\"k\": \"v\"}]");
        neograph::detail::JsonTree::append_array_in_place(aliased, parsed_in);
        EXPECT_EQ(aliased.size(), 6u);
        EXPECT_EQ(aliased[4], 10);
        EXPECT_EQ(aliased[5]["k"], "v");
    }

    // 4. Scale test: F = 5000 single-element appends via write and apply_writes.
    {
        GraphState state;
        state.init_channel("msgs", ReducerType::APPEND, append_fn(), json::array());
        std::vector<ChannelWrite> batch;
        batch.reserve(5000);
        for (int i = 0; i < 5000; ++i) {
            batch.push_back({"msgs", json::array({i})});
        }
        state.apply_writes(batch);
        auto out = state.get("msgs");
        ASSERT_EQ(out.size(), 5000u);
        EXPECT_EQ(out.front(), 0);
        EXPECT_EQ(out.back(), 4999);
    }

    // 5. Non-array append_array_in_place replacement isolation and multi-write batch rollback freeze.
    {
        json obj_target   = json{{"old", 1}};
        json incoming_arr = json::array({json{{"a", 2}}, 3});
        neograph::detail::JsonTree::append_array_in_place(obj_target, incoming_arr);
        incoming_arr[0]["a"] = 99;
        ASSERT_TRUE(obj_target.is_array());
        EXPECT_EQ(obj_target.size(), 2u);
        EXPECT_EQ(obj_target[0]["a"], 2);
        EXPECT_EQ(obj_target[1], 3);

        json scalar_target = json(7);
        neograph::detail::JsonTree::append_array_in_place(scalar_target, json("x"));
        EXPECT_EQ(scalar_target, json::array({"x"}));

        json aliased_non_arr = json{{"k", 1}};
        neograph::detail::JsonTree::append_array_in_place(aliased_non_arr, aliased_non_arr);
        EXPECT_EQ(aliased_non_arr, json::array({json{{"k", 1}}}));

        GraphState state;
        state.init_channel("msgs", ReducerType::APPEND, append_fn(), json::array({"s0"}));
        EXPECT_THROW(state.apply_writes({
                         {"msgs", json::array({"s1"})},
                         {"msgs", json::array({"s2"})},
                         {"msgs", json::array({"s3"})},
                         {"missing", json("boom")},
                     }),
                     std::runtime_error);
        EXPECT_EQ(state.get("msgs"), (json::array({"s0", "s1", "s2", "s3"})));
    }
}

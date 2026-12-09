// Unit tests for SqliteCheckpointStore.
//
// Portable backend contract tests use isolated in-memory databases. The native
// history restart regression uses a temporary file and independently protected
// archive/key custody so a new engine must restore genuine provider seals.

#include <neograph/graph/sqlite_checkpoint.h>
#include <neograph/graph/coordinator.h>
#include <neograph/graph/state.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/node.h>
#include <neograph/graph/registry.h>
#include <neograph/async/run_sync.h>
#include <neograph/provider_outcome_codec.h>
#include "../src/core/checkpoint_delta_internal.h"
#include "../src/core/managed_budget_journal.h"
#include "fixtures/coarse_clock_store.h"
#include "fixtures/typed_provider.h"
#include "fixtures/unique_temp_dir.h"
#include <codecs/chat.h>
#include <codecs/messages.h>
#include <codecs/responses.h>
#include <core/native.h>
#include <atomic>

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <algorithm>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

using namespace neograph::graph;
using json = neograph::json;

TEST(SqliteCheckpointConcurrencyTest, IndependentConnectionsAppendWithoutSnapshotUpgradeLoss) {
    const auto path = std::filesystem::temp_directory_path() /
                      ("neograph-pending-" + Checkpoint::generate_id() + ".sqlite");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code ignored;
            for (const auto& suffix : {"", "-wal", "-shm"})
                std::filesystem::remove(path.string() + suffix, ignored);
        }
    } cleanup{path};
    SqliteCheckpointStore first(path.string()), second(path.string());
    std::barrier          rendezvous(2);
    auto append = [&](SqliteCheckpointStore& connection, const std::string& prefix) {
        unsigned failures = 0;
        for (int i = 0; i < 40; ++i) {
            PendingWrite write;
            write.task_id   = prefix + std::to_string(i);
            write.node_name = "writer";
            write.writes    = json::array();
            write.step      = i;
            rendezvous.arrive_and_wait();
            try {
                connection.put_writes("shared", "parent", write);
            } catch (const std::exception&) {
                ++failures;
            }
        }
        return failures;
    };
    auto one = std::async(std::launch::async, [&] { return append(first, "a"); });
    auto two = std::async(std::launch::async, [&] { return append(second, "b"); });
    EXPECT_EQ(one.get() + two.get(), 0U);
    const auto writes = first.get_writes("shared", "parent");
    ASSERT_EQ(writes.size(), 80U);
    std::set<std::string> tasks;
    for (const auto& write : writes)
        tasks.insert(write.task_id);
    EXPECT_EQ(tasks.size(), 80U);
}

namespace {

int current_process_id() {
#ifdef _WIN32
    return ::_getpid();
#else
    return ::getpid();
#endif
}

// Build a Checkpoint whose channel_values matches GraphState::serialize().
Checkpoint make_state_cp(const std::string& thread_id,
                         int step,
                         const std::map<std::string, std::pair<json, uint64_t>>& channels,
                         CheckpointPhase phase = CheckpointPhase::Completed) {
    Checkpoint cp;
    cp.id = Checkpoint::generate_id();
    cp.thread_id = thread_id;
    cp.step = step;
    cp.timestamp = step * 1000 + 1;
    cp.next_nodes = {"__end__"};
    cp.interrupt_phase = phase;
    cp.current_node = "test_node";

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

class SqliteCheckpointTest : public ::testing::Test {
protected:
    std::unique_ptr<SqliteCheckpointStore> store;

    void SetUp() override {
        // ":memory:" gives every test its own private DB. No coordination
        // with other tests, no leftover state, no filesystem touch.
        store = std::make_unique<SqliteCheckpointStore>(":memory:");
    }
};

} // namespace

TEST_F(SqliteCheckpointTest, SaveAndLoadLatestRoundTrip) {
    auto cp = make_state_cp("t", 0, {{"x", {42, 1}}, {"msg", {"hi", 2}}});
    store->save(cp);

    auto loaded = store->load_latest("t");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->id, cp.id);
    EXPECT_EQ(loaded->channel_values["channels"]["x"]["value"].get<int>(), 42);
    EXPECT_EQ(loaded->channel_values["channels"]["x"]["version"].get<uint64_t>(), 1u);
    EXPECT_EQ(loaded->channel_values["channels"]["msg"]["value"].get<std::string>(), "hi");
}

TEST_F(SqliteCheckpointTest, EphemeralResumeGuardSurvivesSaveAndLoad) {
    const ChannelLifecyclePolicy ephemeral{
        ChannelRetentionPolicy::Unbounded, 0, ChannelPersistencePolicy::Ephemeral};
    GraphState resumed;
    resumed.init_channel("scratch", ReducerType::OVERWRITE, nullptr, "initial", ephemeral);
    auto cp = make_state_cp("t", 0, {{"durable", {42, 1}}});
    cp.metadata = {{"_neograph_ephemeral_guard", {{"scratch", false}}}};
    store->save(cp);
    auto safe = store->load_latest("t");
    ASSERT_TRUE(safe);
    EXPECT_NO_THROW(resumed.restore_checkpoint(
        safe->channel_values, safe->metadata["_neograph_ephemeral_guard"]));

    cp = make_state_cp("t", 1, {{"durable", {43, 2}}});
    cp.metadata = {{"_neograph_ephemeral_guard", {{"scratch", true}}}};
    store->save(cp);
    auto unsafe = store->load_latest("t");
    ASSERT_TRUE(unsafe);
    EXPECT_THROW(resumed.restore_checkpoint(
        unsafe->channel_values, unsafe->metadata["_neograph_ephemeral_guard"]),
        std::runtime_error);
}

TEST(SqliteCheckpointWriteGuardTest, RejectsStaleWritesInsideWriterTransaction) {
    bool allowed = true;
    int guarded_writes = 0;
    SqliteCheckpointStore guarded(":memory:", std::chrono::seconds(5),
        [&](sqlite3* db, const std::string& thread_id) {
            EXPECT_EQ(thread_id, "t");
            EXPECT_EQ(sqlite3_txn_state(db, "main"), SQLITE_TXN_WRITE);
            ++guarded_writes;
            if (!allowed) throw std::runtime_error("stale checkpoint owner");
        });
    const auto first = make_state_cp("t", 0, {{"x", {1, 1}}});
    guarded.save(first);
    PendingWrite write;
    write.task_id = "task-1";
    write.node_name = "reason";
    write.writes = json::array();
    guarded.put_writes("t", first.id, write);
    const auto blobs_before = guarded.blob_count();
    ASSERT_EQ(guarded.get_writes("t", first.id).size(), 1U);

    allowed = false;
    EXPECT_THROW(guarded.save(make_state_cp("t", 1, {{"x", {2, 2}}})),
                 std::runtime_error);
    EXPECT_THROW(guarded.put_writes("t", first.id, write), std::runtime_error);
    EXPECT_THROW(guarded.clear_writes("t", first.id), std::runtime_error);
    EXPECT_THROW(guarded.delete_thread("t"), std::runtime_error);
    EXPECT_THROW(guarded.drop_schema(), std::logic_error);
    ASSERT_TRUE(guarded.load_latest("t"));
    EXPECT_EQ(guarded.load_latest("t")->id, first.id);
    EXPECT_EQ(guarded.get_writes("t", first.id).size(), 1U);
    EXPECT_EQ(guarded.blob_count(), blobs_before);
    EXPECT_EQ(guarded_writes, 6);

    allowed = true;
    guarded.clear_writes("t", first.id);
    EXPECT_TRUE(guarded.get_writes("t", first.id).empty());
}

TEST(SqliteCheckpointTransactionTest, RolledBackByTriggerPreservesOriginalError) {
    const auto path = std::filesystem::temp_directory_path() /
                      ("neograph-transaction-" + Checkpoint::generate_id() + ".sqlite");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code ignored;
            for (const auto& suffix : {"", "-wal", "-shm"})
                std::filesystem::remove(path.string() + suffix, ignored);
        }
    } cleanup{path};

    SqliteCheckpointStore store(path.string());
    sqlite3* raw = nullptr;
    const int opened = sqlite3_open(path.string().c_str(), &raw);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> observer(raw, &sqlite3_close);
    ASSERT_EQ(opened, SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(observer.get(),
        "CREATE TRIGGER reject_checkpoint BEFORE INSERT ON neograph_checkpoints "
        "BEGIN SELECT RAISE(ROLLBACK, 'checkpoint blocked'); END;",
        nullptr, nullptr, nullptr), SQLITE_OK);

    const auto cp = make_state_cp("t", 0, {{"x", {42, 1}}});
    try {
        store.save(cp);
        FAIL() << "trigger should reject the checkpoint";
    } catch (const std::runtime_error& error) {
        EXPECT_NE(std::string(error.what()).find("checkpoint insert failed"),
                  std::string::npos);
    }
    EXPECT_EQ(store.blob_count(), 0U);
    EXPECT_FALSE(store.load_latest("t").has_value());

    ASSERT_EQ(sqlite3_exec(observer.get(), "DROP TRIGGER reject_checkpoint",
                           nullptr, nullptr, nullptr), SQLITE_OK);
    store.save(cp);
    ASSERT_TRUE(store.load_latest("t"));
    EXPECT_EQ(store.load_latest("t")->id, cp.id);
}

TEST_F(SqliteCheckpointTest, LoadsAValueNestedDeeperThanTheParseLimit) {
    // A node can write a value of any depth, and json::parse's default limit
    // is for text from elsewhere: the store reads back what it saved.
    json value = json::array();
    for (std::size_t level = 1; level < json::max_parse_depth + 8; ++level)
        value = json::array({value});
    store->save(make_state_cp("t", 0, {{"deep", {value, 1}}}));

    auto loaded = store->load_latest("t");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->channel_values["channels"]["deep"]["value"], value);
}

TEST_F(SqliteCheckpointTest, LoadByIdReturnsCheckpoint) {
    auto cp = make_state_cp("t", 0, {{"x", {99, 5}}});
    store->save(cp);

    auto loaded = store->load_by_id(cp.id);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->channel_values["channels"]["x"]["value"].get<int>(), 99);
}

TEST_F(SqliteCheckpointTest, LoadLatestReturnsNewest) {
    store->save(make_state_cp("t", 0, {{"x", {1, 1}}}));
    store->save(make_state_cp("t", 1, {{"x", {2, 2}}}));
    auto cp3 = make_state_cp("t", 2, {{"x", {3, 3}}});
    store->save(cp3);

    auto loaded = store->load_latest("t");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->id, cp3.id);
    EXPECT_EQ(loaded->channel_values["channels"]["x"]["value"].get<int>(), 3);
}

// Headline feature parity with PostgresCheckpointStore: the same dedup
// guarantee. 3 saves where one channel changes per step → 3 distinct
// counter blobs + 1 shared config blob = 4 total, not 6.
TEST_F(SqliteCheckpointTest, BlobsDedupedAcrossSteps) {
    json config = json::object();
    config["model"] = "claude";

    store->save(make_state_cp("t", 0, {{"counter", {1, 1}}, {"config", {config, 2}}}));
    store->save(make_state_cp("t", 1, {{"counter", {2, 3}}, {"config", {config, 2}}}));
    store->save(make_state_cp("t", 2, {{"counter", {3, 4}}, {"config", {config, 2}}}));

    EXPECT_EQ(store->blob_count(), 4u);
}

TEST_F(SqliteCheckpointTest, IdenticalSavesShareBlobs) {
    store->save(make_state_cp("t", 0, {{"x", {7, 1}}}));
    store->save(make_state_cp("t", 1, {{"x", {7, 1}}}));  // same val+ver
    EXPECT_EQ(store->blob_count(), 1u);
}

TEST_F(SqliteCheckpointTest, ListReturnsNewestFirst) {
    store->save(make_state_cp("t", 0, {{"x", {1, 1}}}));
    store->save(make_state_cp("t", 1, {{"x", {2, 2}}}));
    store->save(make_state_cp("t", 2, {{"x", {3, 3}}}));

    auto cps = store->list("t");
    ASSERT_EQ(cps.size(), 3u);
    EXPECT_EQ(cps[0].channel_values["channels"]["x"]["value"].get<int>(), 3);
    EXPECT_EQ(cps[2].channel_values["channels"]["x"]["value"].get<int>(), 1);
}

TEST_F(SqliteCheckpointTest, ListRespectsLimit) {
    store->save(make_state_cp("t", 0, {{"x", {1, 1}}}));
    store->save(make_state_cp("t", 1, {{"x", {2, 2}}}));
    store->save(make_state_cp("t", 2, {{"x", {3, 3}}}));

    auto cps = store->list("t", 2);
    EXPECT_EQ(cps.size(), 2u);
}

TEST_F(SqliteCheckpointTest, ListIsolatedByThread) {
    store->save(make_state_cp("ta", 0, {{"x", {1, 1}}}));
    store->save(make_state_cp("tb", 0, {{"x", {2, 1}}}));
    EXPECT_EQ(store->list("ta").size(), 1u);
    EXPECT_EQ(store->list("tb").size(), 1u);
}

TEST_F(SqliteCheckpointTest, DeleteThreadDropsCheckpointsAndBlobs) {
    store->save(make_state_cp("ta", 0, {{"x", {1, 1}}, {"y", {2, 2}}}));
    store->save(make_state_cp("tb", 0, {{"y", {2, 2}}}));
    EXPECT_EQ(store->blob_count(), 3u);

    store->delete_thread("ta");

    EXPECT_FALSE(store->load_latest("ta").has_value());
    EXPECT_TRUE(store->load_latest("tb").has_value());
    EXPECT_EQ(store->blob_count(), 1u);
}

TEST_F(SqliteCheckpointTest, BarrierStateRoundTrips) {
    auto cp = make_state_cp("t", 0, {{"x", {1, 1}}});
    cp.barrier_state["join_node"] = {"upstream_a", "upstream_b"};
    cp.barrier_state["another"] = {"only_one"};
    store->save(cp);

    auto loaded = store->load_latest("t");
    ASSERT_TRUE(loaded.has_value());
    ASSERT_EQ(loaded->barrier_state.size(), 2u);
    EXPECT_EQ(loaded->barrier_state["join_node"].size(), 2u);
    EXPECT_EQ(loaded->barrier_state["join_node"].count("upstream_a"), 1u);
    EXPECT_EQ(loaded->barrier_state["another"].count("only_one"), 1u);
}

TEST_F(SqliteCheckpointTest, AllPhasesRoundTrip) {
    int step = 0;
    for (auto p : {CheckpointPhase::Before, CheckpointPhase::After,
                   CheckpointPhase::Completed, CheckpointPhase::NodeInterrupt,
                   CheckpointPhase::Updated}) {
        auto cp = make_state_cp("t", step++, {{"x", {step, 1}}}, p);
        store->save(cp);
        auto loaded = store->load_by_id(cp.id);
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(loaded->interrupt_phase, p)
            << "phase " << to_string(p) << " did not round-trip";
    }
}

TEST_F(SqliteCheckpointTest, NextNodesRoundTrip) {
    auto cp = make_state_cp("t", 0, {{"x", {1, 1}}});
    cp.next_nodes = {"a", "b", "c"};
    store->save(cp);
    auto loaded = store->load_latest("t");
    ASSERT_TRUE(loaded.has_value());
    ASSERT_EQ(loaded->next_nodes.size(), 3u);
    EXPECT_EQ(loaded->next_nodes[0], "a");
    EXPECT_EQ(loaded->next_nodes[2], "c");
}

// ── Pending writes ────────────────────────────────────────────────────

TEST_F(SqliteCheckpointTest, PutGetClearWritesRoundTrip) {
    PendingWrite pw;
    pw.task_id = "task-1";
    pw.task_path = "s0:executor_1";
    pw.node_name = "executor";
    json writes = json::array();
    json w = json::object();
    w["channel"] = "messages";
    w["value"] = "hello";
    writes.push_back(w);
    pw.writes = writes;
    pw.command = json();
    pw.sends = json::array();
    pw.step = 5;
    pw.timestamp = 12345;

    store->put_writes("t", "parent-cp", pw);

    auto loaded = store->get_writes("t", "parent-cp");
    ASSERT_EQ(loaded.size(), 1u);
    EXPECT_EQ(loaded[0].task_id, "task-1");
    EXPECT_EQ(loaded[0].step, 5);
    EXPECT_EQ(loaded[0].writes[0]["channel"].get<std::string>(), "messages");

    store->clear_writes("t", "parent-cp");
    EXPECT_EQ(store->get_writes("t", "parent-cp").size(), 0u);
}

TEST_F(SqliteCheckpointTest, PendingWritesPreserveOrder) {
    for (int i = 0; i < 5; ++i) {
        PendingWrite pw;
        pw.task_id = "task-" + std::to_string(i);
        pw.task_path = "p" + std::to_string(i);
        pw.node_name = "n";
        pw.writes = json::array();
        pw.command = json();
        pw.sends = json::array();
        pw.step = 0;
        pw.timestamp = i;
        store->put_writes("t", "parent", pw);
    }
    auto loaded = store->get_writes("t", "parent");
    ASSERT_EQ(loaded.size(), 5u);
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(loaded[i].task_id, "task-" + std::to_string(i));
    }
}

TEST_F(SqliteCheckpointTest, DeleteThreadClearsPendingWrites) {
    PendingWrite pw;
    pw.task_id = "t1";
    pw.task_path = "p";
    pw.node_name = "n";
    pw.writes = json::array();
    pw.command = json();
    pw.sends = json::array();
    pw.step = 0;
    pw.timestamp = 0;
    store->put_writes("ta", "parent", pw);
    store->put_writes("tb", "parent", pw);

    store->delete_thread("ta");
    EXPECT_EQ(store->get_writes("ta", "parent").size(), 0u);
    EXPECT_EQ(store->get_writes("tb", "parent").size(), 1u);
}

TEST_F(SqliteCheckpointTest, ResaveSameIdUpdatesInPlace) {
    auto cp = make_state_cp("t", 0, {{"x", {1, 1}}});
    store->save(cp);

    cp.next_nodes = {"new_target"};
    store->save(cp);

    auto loaded = store->load_by_id(cp.id);
    ASSERT_TRUE(loaded.has_value());
    ASSERT_EQ(loaded->next_nodes.size(), 1u);
    EXPECT_EQ(loaded->next_nodes[0], "new_target");
}

TEST_F(SqliteCheckpointTest, LoadLatestEmptyReturnsNullopt) {
    EXPECT_FALSE(store->load_latest("never-saved").has_value());
}

TEST_F(SqliteCheckpointTest, LoadByIdMissingReturnsNullopt) {
    EXPECT_FALSE(store->load_by_id("nonexistent-uuid").has_value());
}

TEST_F(SqliteCheckpointTest, NestedJsonRoundTrips) {
    json msgs = json::array();
    json m1 = json::object();
    m1["role"] = "user";
    m1["content"] = "안녕하세요";
    msgs.push_back(m1);
    json m2 = json::object();
    m2["role"] = "assistant";
    m2["content"] = "Hi!";
    msgs.push_back(m2);

    auto cp = make_state_cp("t", 0, {{"messages", {msgs, 1}}});
    store->save(cp);
    auto loaded = store->load_latest("t");
    ASSERT_TRUE(loaded.has_value());
    auto loaded_msgs = loaded->channel_values["channels"]["messages"]["value"];
    ASSERT_EQ(loaded_msgs.size(), 2u);
    EXPECT_EQ(loaded_msgs[0]["content"].get<std::string>(), "안녕하세요");
    EXPECT_EQ(loaded_msgs[1]["role"].get<std::string>(), "assistant");
}

// File-based variant — proves the same code path works against a real
// fs file, not just :memory:. Uses a tmpfile path that's cleaned up
// after the test.
TEST(SqliteCheckpointTest_File, FileBackedRoundTrip) {
    const auto filename =
        "neograph_test_" + std::to_string(current_process_id()) + "_" +
        std::to_string(std::chrono::steady_clock::now()
                           .time_since_epoch().count()) +
        ".db";
    std::string path = (std::filesystem::temp_directory_path() / filename).string();
    // RAII cleanup so an early ASSERT_* doesn't orphan /tmp files.
    // Pre-fix this only ran on the happy path (after the assertions).
    struct PathCleanup {
        std::string path;
        ~PathCleanup() {
            std::remove(path.c_str());
            std::remove((path + "-wal").c_str());
            std::remove((path + "-shm").c_str());
        }
    };
    PathCleanup cleanup{path};

    {
        SqliteCheckpointStore s(path);
        Checkpoint cp;
        cp.id = Checkpoint::generate_id();
        cp.thread_id = "tf";
        cp.step = 0;
        cp.timestamp = 1;
        cp.next_nodes = {"__end__"};
        cp.interrupt_phase = CheckpointPhase::Completed;
        json chs = json::object();
        json entry = json::object();
        entry["value"] = "persisted";
        entry["version"] = 1;
        chs["x"] = entry;
        cp.channel_values = json::object();
        cp.channel_values["channels"] = chs;
        cp.channel_values["global_version"] = 1;
        s.save(cp);
    }
    // Re-open the same file and verify the cp is still there.
    {
        SqliteCheckpointStore s(path);
        auto loaded = s.load_latest("tf");
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(loaded->channel_values["channels"]["x"]["value"]
                      .get<std::string>(), "persisted");
    }
    // RAII PathCleanup runs at scope exit (covering both happy path
    // and ASSERT_* early-return).
}

#if defined(__unix__) || defined(__APPLE__)
namespace {

class NativeCheckpointFiles {
public:
    NativeCheckpointFiles() {
        // Resolve the OS temp parent before creating paths subject to no-symlink custody.
        path_ = std::filesystem::canonical(std::filesystem::temp_directory_path()) /
                ("ng-native-checkpoint-" + Checkpoint::generate_id());
        if (!std::filesystem::create_directory(path_))
            throw std::runtime_error("cannot reserve native checkpoint fixture directory");
        std::filesystem::permissions(path_, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace);
    }
    ~NativeCheckpointFiles() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    std::string database() const { return (path_ / "checkpoint.sqlite").string(); }
    std::string archive() const { return (path_ / "archive").string(); }
    std::string key() const { return (path_ / "archive.key").string(); }
private:
    std::filesystem::path path_;
};

struct DurableNativeProbe {
    unsigned provider_calls = 0;
    std::vector<sp::messages::Request> requests;
};

// Capture real SDK authority before any graph dispatch. The graph's provider
// operation later prepares exactly once with these same immutable controls.
sp::runtime::Result durable_native_outcome(const sp::descriptor::ValidatedDescriptor& descriptor) {
    sp::messages::Request request;
    request.model = "fixture-model";
    request.account_scope = "fixture-account";
    request.max_tokens = 64;
    request.messages = {neograph::test::message("message", sp::Role::User)};
    request.tools = {{"read", "read fixture", neograph::test::document(R"({"type":"object"})"), {}, {}}};
    auto encoded = sp::messages::encode(descriptor, request, false);
    if (const auto* error = std::get_if<sp::Error>(&encoded))
        throw std::logic_error(error->safe_message);
    sp::Accumulator accumulator;
    sp::messages::Codec codec(descriptor, sp::messages::Mode::Buffered, accumulator,
        std::get<sp::messages::EncodedRequest>(std::move(encoded)).context);
    codec.buffered(R"({"id":"msg-native","type":"message","role":"assistant","model":"fixture-model",
        "content":[{"type":"thinking","thinking":"inspect","signature":"fixture-signature"},
                   {"type":"tool_use","id":"call-native","name":"read","input":{"path":"a"}},
                   {"type":"text","text":"pending"}],
        "stop_reason":"tool_use","stop_sequence":null,
        "usage":{"input_tokens":2,"output_tokens":3,"cache_read_input_tokens":0,"cache_creation_input_tokens":0}})", {});
    codec.finish();
    auto outcome = accumulator.take_outcome();
    if (!outcome || !std::holds_alternative<sp::Completion>(*outcome))
        throw std::logic_error("native checkpoint fixture response was not admitted");
    return std::make_shared<const sp::Outcome>(std::move(*outcome));
}

class DurableNativeProvider final : public neograph::test::LocalProvider {
public:
    DurableNativeProvider(std::shared_ptr<DurableNativeProbe> probe,
                          sp::descriptor::ValidatedDescriptor descriptor,
                          sp::runtime::Result result)
        : LocalProvider(
            [probe, result = std::move(result)](
                neograph::ProviderRequest request, const neograph::PreparedProviderRequest&,
                const EventCallback&) -> asio::awaitable<sp::runtime::Result> {
                if (++probe->provider_calls > 1)
                    throw std::logic_error("native checkpoint replay dispatched an extra provider turn");
                probe->requests.push_back(std::get<sp::messages::Request>(std::move(request.payload)));
                co_return result;
            }, "durable-native-checkpoint",
            std::make_shared<sp::runtime::Client>(descriptor)) {}
    std::string_view family() const noexcept override { return "anthropic.messages"; }
};

class DurableNativeTool final : public neograph::Tool {
public:
    explicit DurableNativeTool(std::shared_ptr<std::atomic<unsigned>> effects)
        : effects_(std::move(effects)) {}
    neograph::ChatTool get_definition() const override {
        return {"read", "read fixture", json{{"type", "object"}}};
    }
    std::string execute(const json& args) override {
        if (args.at("path") != "a") throw std::logic_error("unexpected native tool argument");
        ++*effects_;
        return "read-result";
    }
    std::string get_name() const override { return "read"; }
private:
    std::shared_ptr<std::atomic<unsigned>> effects_;
};

json durable_native_graph() {
    return {
        {"name", "durable-native-checkpoint"},
        {"channels", {{"messages", {{"reducer", "append"}}}}},
        {"nodes", {{"llm", {{"type", "llm_call"}}}, {"tools", {{"type", "tool_dispatch"}}}}},
        {"edges", json::array({
            {{"from", "__start__"}, {"to", "llm"}},
            {{"from", "llm"}, {"type", "conditional"}, {"condition", "has_tool_calls"},
             {"routes", {{"true", "tools"}, {"false", "__end__"}}}},
            {{"from", "tools"}, {"to", "llm"}}})},
        {"interrupt_after", json::array({"tools"})}};
}

EngineConfig durable_native_config(const std::shared_ptr<neograph::Provider>& provider,
                                   const std::shared_ptr<std::atomic<unsigned>>& effects,
                                   const std::shared_ptr<SqliteCheckpointStore>& checkpoints,
                                   std::shared_ptr<sp::NativeArchive> archive = {}) {
    EngineConfig config;
    config.node_context.provider = provider;
    config.node_context.model = "fixture-model";
    std::vector<std::unique_ptr<neograph::Tool>> tools;
    tools.push_back(std::make_unique<DurableNativeTool>(effects));
    config.node_context.tools = neograph::ToolSet(std::move(tools));
    config.node_context.provider_controls.account_scope = "fixture-account";
    config.node_context.provider_controls.max_output_tokens = 64;
    config.checkpoint_store = checkpoints;
    config.native_history_archive = std::move(archive);
    return config;
}

sp::descriptor::ValidatedDescriptor managed_responses_descriptor() {
    return neograph::test::descriptor("openai.responses", "https://fixture.invalid",
        neograph::test::policy_with_models(json::parse(sp::config_defaults::descriptor_policy_json),
                                           {{"openai.responses", "fixture-model", 1}}));
}

sp::runtime::Result managed_missing_output_outcome(const sp::descriptor::ValidatedDescriptor& descriptor) {
    sp::responses::Request request;
    request.model = "fixture-model";
    request.account_scope = "fixture-account";
    request.max_output_tokens = 64;
    request.messages = {neograph::test::message("message", sp::Role::User)};
    request.tools = {{"read", "read fixture", neograph::test::document(R"({"type":"object"})"), {}}};
    auto encoded = sp::responses::encode(descriptor, request, false);
    if (const auto* error = std::get_if<sp::Error>(&encoded))
        throw std::logic_error(error->safe_message);
    sp::Accumulator accumulator;
    sp::responses::Codec codec(descriptor, sp::responses::Mode::Buffered, accumulator,
        std::get<sp::responses::EncodedRequest>(std::move(encoded)).context);
    codec.buffered(R"({"id":"resp-native","object":"response","created_at":1,"model":"fixture-model",
        "status":"completed","output":[
            {"id":"rs-1","type":"reasoning","status":"completed",
             "summary":[{"type":"summary_text","text":"inspect"}],"encrypted_content":"fixture-encrypted"},
            {"id":"fc-1","type":"function_call","status":"completed",
             "call_id":"call-native","name":"read","arguments":"{\"path\":\"a\"}"},
            {"id":"msg-1","type":"message","status":"completed","role":"assistant",
             "content":[{"type":"output_text","text":"pending","annotations":[]}]}],
        "usage":{"input_tokens":2},"incomplete_details":null,"error":null})", {});
    codec.finish();
    auto outcome = accumulator.take_outcome();
    if (!outcome || !std::holds_alternative<sp::Completion>(*outcome))
        throw std::logic_error("missing-output Responses fixture was not admitted");
    return std::make_shared<const sp::Outcome>(std::move(*outcome));
}

struct ManagedNativeProbe {
    unsigned calls = 0;
    std::vector<sp::responses::Request> requests;
};

class ManagedNativeProvider final : public neograph::test::LocalProvider {
public:
    ManagedNativeProvider(std::shared_ptr<ManagedNativeProbe> probe,
                          sp::descriptor::ValidatedDescriptor descriptor,
                          sp::runtime::Result result)
        : LocalProvider([probe, result = std::move(result)](
            neograph::ProviderRequest request, const neograph::PreparedProviderRequest&,
            const EventCallback&) -> asio::awaitable<sp::runtime::Result> {
                if (++probe->calls > 1) throw std::logic_error("managed restart dispatched twice");
                probe->requests.push_back(std::get<sp::responses::Request>(std::move(request.payload)));
                co_return result;
            }, "managed-native-checkpoint", std::make_shared<sp::runtime::Client>(descriptor)) {}
    std::string_view family() const noexcept override { return "openai.responses"; }
};

} // namespace

TEST(SqliteCheckpointNativeHistory, RestartRestoresAuthenticToolHistoryAndOwnedReportsWithoutRenewingBudget) {
    NativeCheckpointFiles files;
    const auto descriptor = neograph::test::descriptor("anthropic.messages");
    const std::string owner = "native-checkpoint-owner";
    auto activation = sp::NativeArchive::provision(files.archive(), files.key(), owner, descriptor);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<sp::NativeArchive>>(activation));
    auto archive = std::get<std::shared_ptr<sp::NativeArchive>>(std::move(activation));
    auto effects = std::make_shared<std::atomic<unsigned>>(0);
    auto usage = std::make_shared<neograph::UsageAccumulator>();
    ASSERT_TRUE(usage->try_reserve(17, 100));
    RunMetadata metadata;
    metadata.owner_scope = owner;
    metadata.run_id = "native-checkpoint-run";
    RunConfig run;
    run.thread_id = "native-checkpoint-thread";
    run.input = {{"messages", json::array({{{"role", "user"}, {"content", "message"}}})}};
    run.usage = usage;
    std::string checkpoint_id;
    json original_report;
    json original_message;
    {
        auto probe = std::make_shared<DurableNativeProbe>();
        const auto outcome = durable_native_outcome(descriptor);
        original_report = neograph::provider_codec::observe_outcome(*outcome);
        original_message = neograph::provider_codec::encode_message(
            std::get<sp::Completion>(*outcome).messages.at(0));
        auto provider = std::make_shared<DurableNativeProvider>(probe, descriptor, outcome);
        auto checkpoints = std::make_shared<SqliteCheckpointStore>(files.database());
        auto engine = GraphEngine::build(durable_native_graph(),
            durable_native_config(provider, effects, checkpoints, archive));
        const auto interrupted = engine->run(run, metadata);
        ASSERT_TRUE(interrupted.interrupted);
        checkpoint_id = interrupted.checkpoint_id;
        EXPECT_EQ(probe->provider_calls, 1u);
        EXPECT_EQ(effects->load(), 1u);
        EXPECT_EQ(usage->total_tokens_wide(), 22u);
        const auto checkpoint = checkpoints->load_by_id(checkpoint_id);
        ASSERT_TRUE(checkpoint);
        EXPECT_FALSE(checkpoint->native_history);
        ASSERT_EQ(interrupted.native_messages.size(), 3u);
        EXPECT_EQ(neograph::provider_codec::encode_message(interrupted.native_messages[1]),
                  original_message);
    }
    // All provider, graph, database and archive owners from the first run die.
    // The host keeps its nonrenewable usage ledger, not a replay-created budget.
    archive.reset();
    run.input = json();
    auto wrong_owner = sp::NativeArchive::open(files.archive(), files.key(), "other-owner", descriptor);
    ASSERT_TRUE(std::holds_alternative<sp::Error>(wrong_owner));
    EXPECT_EQ(std::get<sp::Error>(wrong_owner).kind, sp::ErrorKind::Permission);
    auto reopened = sp::NativeArchive::open(files.archive(), files.key(), owner, descriptor);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<sp::NativeArchive>>(reopened));
    archive = std::get<std::shared_ptr<sp::NativeArchive>>(std::move(reopened));
    EXPECT_EQ(archive->owner_scope(), owner);
    auto probe = std::make_shared<DurableNativeProbe>();
    const auto final_outcome = neograph::test::success("finished", neograph::test::usage(2, 3, 5));
    auto provider = std::make_shared<DurableNativeProvider>(probe, descriptor, final_outcome);
    auto checkpoints = std::make_shared<SqliteCheckpointStore>(files.database());
    {
        auto without_archive = GraphEngine::build(durable_native_graph(),
            durable_native_config(provider, effects, checkpoints));
        EXPECT_THROW(without_archive->resume_from(run, checkpoint_id, {}, {}, metadata), std::exception);
        EXPECT_EQ(probe->provider_calls, 0u);
        EXPECT_EQ(effects->load(), 1u);
        EXPECT_EQ(usage->total_tokens_wide(), 22u);
    }
    auto engine = GraphEngine::build(durable_native_graph(),
        durable_native_config(provider, effects, checkpoints, archive));
    const auto completed = engine->resume_from(run, checkpoint_id, {}, {}, metadata);
    EXPECT_FALSE(completed.interrupted);
    EXPECT_EQ(probe->provider_calls, 1u);
    EXPECT_EQ(effects->load(), 1u);
    ASSERT_EQ(probe->requests.size(), 1u);
    const auto& replayed = probe->requests.front().messages;
    ASSERT_EQ(replayed.size(), 3u);
    ASSERT_TRUE(replayed[1].native);
    EXPECT_TRUE(replayed[1].native->complete());
    EXPECT_EQ(neograph::provider_codec::encode_message(replayed[1]), original_message);
    ASSERT_EQ(replayed[1].parts.size(), 3u);
    EXPECT_EQ(std::get<sp::Thinking>(replayed[1].parts[0]).signature,
              std::optional<std::string>("fixture-signature"));
    const auto& call = std::get<sp::ToolCall>(replayed[1].parts[1]);
    EXPECT_EQ(call.id, "call-native");
    EXPECT_EQ(call.input->root().get("path").as_string(), "a");
    EXPECT_EQ(std::get<sp::Text>(replayed[1].parts[2]).value, "pending");
    ASSERT_EQ(replayed[2].parts.size(), 1u);
    const auto& result = std::get<sp::ToolResult>(replayed[2].parts[0]);
    EXPECT_EQ(result.tool_use_id, "call-native");
    EXPECT_EQ(result.content, "read-result");
    EXPECT_FALSE(result.is_error);
    ASSERT_EQ(completed.provider_outcomes.size(), 2u);
    EXPECT_EQ(neograph::provider_codec::observe_outcome(*completed.provider_outcomes[0]), original_report);
    EXPECT_EQ(completed.provider_outcomes[1], final_outcome);
    ASSERT_EQ(completed.native_messages.size(), 4u);
    EXPECT_EQ(neograph::provider_codec::encode_message(completed.native_messages[1]), original_message);
    EXPECT_EQ(std::get<sp::Text>(completed.native_messages.back().parts.at(0)).value, "finished");
    EXPECT_EQ(usage->total_tokens_wide(), 27u);
    ASSERT_TRUE(completed.usage.input_total);
    ASSERT_TRUE(completed.usage.output_total);
    EXPECT_EQ(completed.usage.input_total->value, 4u);
    EXPECT_EQ(completed.usage.output_total->value, 6u);
    engine.reset();
    provider.reset();
    checkpoints.reset();
    archive.reset();
    const auto& retained = std::get<sp::Completion>(*completed.provider_outcomes.front());
    ASSERT_TRUE(retained.messages.front().native);
    EXPECT_TRUE(retained.messages.front().native->complete());
    EXPECT_EQ(neograph::provider_codec::observe_outcome(*completed.provider_outcomes.front()), original_report);
    EXPECT_EQ(usage->total_tokens_wide(), 27u);
    EXPECT_EQ(effects->load(), 1u);
}

TEST(SqliteCheckpointNativeHistory, FreshManagedBankAuthenticatesHeldClaimsScopeAndCapBeforeResumeOrFork) {
    NativeCheckpointFiles files;
    const auto descriptor = managed_responses_descriptor();
    const std::string owner = "managed-checkpoint-owner";
    auto provisioned = sp::NativeArchive::provision(files.archive(), files.key(), owner, descriptor);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<sp::NativeArchive>>(provisioned));
    auto archive = std::get<std::shared_ptr<sp::NativeArchive>>(std::move(provisioned));
    auto effects = std::make_shared<std::atomic<unsigned>>(0);
    RunMetadata metadata;
    metadata.owner_scope = owner;
    metadata.run_id = "managed-checkpoint-run";
    RunConfig run;
    run.thread_id = "managed-checkpoint-thread";
    run.model_token_budget = 130; // Admitted input limit 1 + explicit output 64 => each real claim is 65.
    run.input = {{"messages", json::array({{{"role", "user"}, {"content", "message"}}})}};
    std::string checkpoint_id;
    json original_report;
    json original_authority;
    {
        auto probe = std::make_shared<ManagedNativeProbe>();
        const auto outcome = managed_missing_output_outcome(descriptor);
        const auto& report = std::get<sp::Completion>(*outcome).usage;
        ASSERT_TRUE(report.input_total);
        EXPECT_EQ(report.input_total->value, 2u);
        EXPECT_FALSE(report.output_total);
        EXPECT_FALSE(report.total);
        original_report = neograph::provider_codec::observe_outcome(*outcome);
        auto provider = std::make_shared<ManagedNativeProvider>(probe, descriptor, outcome);
        auto checkpoints = std::make_shared<SqliteCheckpointStore>(files.database());
        auto engine = GraphEngine::build(durable_native_graph(),
            durable_native_config(provider, effects, checkpoints, archive));
        const auto interrupted = engine->run(run, metadata);
        ASSERT_TRUE(interrupted.interrupted);
        checkpoint_id = interrupted.checkpoint_id;
        EXPECT_EQ(probe->calls, 1u);
        EXPECT_EQ(effects->load(), 1u);
        const auto saved = checkpoints->load_by_id(checkpoint_id);
        ASSERT_TRUE(saved);
        EXPECT_FALSE(saved->native_history);
        original_authority = saved->channel_values.at("provider_managed_budget").at("data");
        EXPECT_EQ(original_authority.at("charged").get<std::uint64_t>(), 0u);
        EXPECT_EQ(original_authority.at("reserved").get<std::uint64_t>(), 65u);
        EXPECT_EQ(original_authority.at("ceiling").get<std::uint64_t>(), 130u);
        EXPECT_EQ(original_authority.at("owner_scope"), owner);
        EXPECT_EQ(original_authority.at("thread_id"), run.thread_id);
        EXPECT_EQ(original_authority.at("reports"), neograph::provider_codec::encode_usage(report));
        EXPECT_TRUE(original_authority.at("has_report").get<bool>());
    }
    // No original managed bank, provider outcome, engine or connection survives.
    archive.reset();
    auto opened = sp::NativeArchive::open(files.archive(), files.key(), owner, descriptor);
    ASSERT_TRUE(std::holds_alternative<std::shared_ptr<sp::NativeArchive>>(opened));
    archive = std::get<std::shared_ptr<sp::NativeArchive>>(std::move(opened));
    auto probe = std::make_shared<ManagedNativeProbe>();
    const auto final_outcome = neograph::test::success("finished", neograph::test::usage(2, 3, 5));
    auto provider = std::make_shared<ManagedNativeProvider>(probe, descriptor, final_outcome);
    auto checkpoints = std::make_shared<SqliteCheckpointStore>(files.database());
    auto engine = GraphEngine::build(durable_native_graph(),
        durable_native_config(provider, effects, checkpoints, archive));
    run.input = json();
    run.model_token_budget = 0; // Must inherit the authenticated original finite cap.
    const auto authentic = checkpoints->load_by_id(checkpoint_id);
    ASSERT_TRUE(authentic);
    EXPECT_THROW(engine->fork(run.thread_id, "managed-illegal-fork", checkpoint_id), std::invalid_argument);
    EXPECT_FALSE(checkpoints->load_latest("managed-illegal-fork"));
    EXPECT_EQ(checkpoints->load_by_id(checkpoint_id)->channel_values, authentic->channel_values);
    EXPECT_EQ(probe->calls, 0u);
    EXPECT_EQ(effects->load(), 1u);

    const std::vector<std::pair<std::string, json>> changes{
        {"charged", 1u}, {"reserved", 0u}, {"ceiling", 131u},
        {"owner_scope", "other-owner"}, {"thread_id", "other-thread"},
        {"graph_identity", "other-graph"},
        {"provider_effects", json::array({"forged-dedup-effect"})}};
    for (const auto& [field, value] : changes) {
        auto tampered = *authentic;
        tampered.id = Checkpoint::generate_id();
        tampered.channel_values["provider_managed_budget"]["data"][field] = value;
        checkpoints->save(tampered);
        EXPECT_THROW(engine->resume_from(run, tampered.id, {}, {}, metadata), std::exception)
            << "tampered authority field " << field;
        EXPECT_EQ(probe->calls, 0u);
        EXPECT_EQ(effects->load(), 1u);
        EXPECT_EQ(checkpoints->load_by_id(checkpoint_id)->channel_values, authentic->channel_values);
    }
    auto downgraded = *authentic;
    downgraded.id = Checkpoint::generate_id();
    downgraded.channel_values["provider_managed_budget"]["data"]["reserved"] = 0u;
    downgraded.channel_values["provider_managed_budget"]["custody"]["native_archive_reference"] = nullptr;
    checkpoints->save(downgraded);
    EXPECT_THROW(engine->resume_from(run, downgraded.id, {}, {}, metadata), std::exception);
    EXPECT_EQ(probe->calls, 0u);
    EXPECT_EQ(effects->load(), 1u);
    for (const bool remove_bank : {false, true}) {
        auto missing_custody = *authentic;
        missing_custody.id = Checkpoint::generate_id();
        if (remove_bank) {
            auto channels = json::object();
            for (const auto& [name, value] : missing_custody.channel_values.items())
                if (name != "provider_managed_budget") channels[name] = value;
            missing_custody.channel_values = std::move(channels);
        } else {
            missing_custody.channel_values["provider_history_durable"] = false;
            missing_custody.channel_values["provider_managed_budget"]["data"]["reserved"] = 0u;
        }
        checkpoints->save(missing_custody);
        EXPECT_THROW(engine->resume_from(run, missing_custody.id, {}, {}, metadata), std::exception);
        EXPECT_EQ(probe->calls, 0u);
        EXPECT_EQ(effects->load(), 1u);
        EXPECT_EQ(checkpoints->load_by_id(checkpoint_id)->channel_values, authentic->channel_values);
    }
    auto raised = run;
    raised.model_token_budget = 131;
    EXPECT_THROW(engine->resume_from(raised, checkpoint_id, {}, {}, metadata), std::invalid_argument);
    auto wrong_owner = metadata;
    wrong_owner.owner_scope = "other-owner";
    EXPECT_THROW(engine->resume_from(run, checkpoint_id, {}, {}, wrong_owner), std::invalid_argument);
    auto wrong_thread = run;
    wrong_thread.thread_id = "other-thread";
    EXPECT_THROW(engine->resume_from(wrong_thread, checkpoint_id, {}, {}, metadata), std::exception);
    auto changed_definition = durable_native_graph();
    changed_definition["name"] = "another-authenticated-graph";
    auto changed_graph = GraphEngine::build(changed_definition,
        durable_native_config(provider, effects, checkpoints, archive));
    EXPECT_THROW(changed_graph->resume_from(run, checkpoint_id, {}, {}, metadata), std::invalid_argument);
    EXPECT_EQ(probe->calls, 0u);
    EXPECT_EQ(effects->load(), 1u);

    // Lowering a ceiling is permitted, but the unknown earlier hold is not
    // released to fit it. A second claim of 65 cannot fit alongside held 65.
    auto lowered = run;
    lowered.model_token_budget = 129;
    try {
        (void)engine->resume_from(lowered, checkpoint_id, {}, {}, metadata);
        FAIL() << "the original held claim must remain spent authority";
    } catch (const NodeExecutionError& error) {
        try {
            std::rethrow_exception(error.cause());
        } catch (const neograph::ProviderFailure& failure) {
            EXPECT_EQ(std::get<sp::Failure>(*failure.outcome()).error.kind, sp::ErrorKind::QuotaExhausted);
        }
    }
    EXPECT_EQ(probe->calls, 0u);
    EXPECT_EQ(effects->load(), 1u);
    const auto completed = engine->resume_from(run, checkpoint_id, {}, {}, metadata);
    EXPECT_FALSE(completed.interrupted);
    EXPECT_EQ(probe->calls, 1u);
    EXPECT_EQ(effects->load(), 1u);
    ASSERT_EQ(completed.provider_outcomes.size(), 2u);
    EXPECT_EQ(neograph::provider_codec::observe_outcome(*completed.provider_outcomes.front()), original_report);
    EXPECT_EQ(completed.provider_outcomes.back(), final_outcome);
    ASSERT_TRUE(completed.usage.input_total);
    EXPECT_EQ(completed.usage.input_total->value, 4u);
    EXPECT_FALSE(completed.usage.output_total);
    EXPECT_FALSE(completed.usage.total);
    const auto saved_final = checkpoints->load_by_id(completed.checkpoint_id);
    ASSERT_TRUE(saved_final);
    const auto& restored_authority = saved_final->channel_values.at("provider_managed_budget").at("data");
    EXPECT_EQ(restored_authority.at("charged").get<std::uint64_t>(), 5u);
    EXPECT_EQ(restored_authority.at("reserved").get<std::uint64_t>(), 65u);
    EXPECT_EQ(restored_authority.at("ceiling").get<std::uint64_t>(), 130u);
    EXPECT_EQ(restored_authority.at("owner_scope"), owner);
    EXPECT_EQ(restored_authority.at("thread_id"), run.thread_id);
    EXPECT_EQ(restored_authority.at("graph_identity"), original_authority.at("graph_identity"));
    const auto accounted_effects = restored_authority.at("provider_effects");
    for (const auto effect : original_authority.at("provider_effects")) {
        bool remembered = false;
        for (const auto accounted : accounted_effects) {
            if (accounted == effect) {
                remembered = true;
                break;
            }
        }
        EXPECT_TRUE(remembered) << effect.get<std::string_view>();
    }
    EXPECT_EQ(restored_authority.at("reports"), neograph::provider_codec::encode_usage(completed.usage));
}
#endif

// #386, #396: a thread's latest checkpoint is the one saved last. Two runs on
// one thread inside one millisecond (a Program plan's Core calls on its root
// thread, where fsync returns at once) tie on the timestamp, and the earlier
// run's last checkpoint has the higher step; two gates of one step save the
// same step. SQLite ordered a thread's checkpoints by (timestamp_ms, step), so
// either one could be the "latest", and a resume of it replayed the earlier
// run or answered the wrong gate. Every save below carries one timestamp.
namespace {

using test_support::CoarseClockStore;
using CoarseSqliteStore = CoarseClockStore<SqliteCheckpointStore>;

std::atomic<int> coarse_gate_resumed{0};

class CoarseGateNode final : public GraphNode {
public:
    asio::awaitable<NodeResult> run(NodeInput in) override {
        NodeResult out;
        if (in.ctx.resume_value) {
            ++coarse_gate_resumed;
            out.writes.push_back(ChannelWrite{"value", *in.ctx.resume_value});
            co_return out;
        }
        if (in.state.get("value") == json("ask")) throw NodeInterrupt("approval");
        out.writes.push_back(ChannelWrite{"value", json("passed")});
        co_return out;
    }
    std::string get_name() const override { return "gate"; }
};

class CoarseTailNode final : public GraphNode {
public:
    asio::awaitable<NodeResult> run(NodeInput) override {
        NodeResult out;
        out.writes.push_back(ChannelWrite{"tail", json(true)});
        co_return out;
    }
    std::string get_name() const override { return "tail"; }
};

}  // namespace

namespace {

json coarse_clock_graph() {
    NodeFactory::instance().register_type(
        "coarse_gate", [](const std::string&, const json&, const NodeContext&) {
            return std::make_unique<CoarseGateNode>();
        });
    NodeFactory::instance().register_type(
        "coarse_tail", [](const std::string&, const json&, const NodeContext&) {
            return std::make_unique<CoarseTailNode>();
        });
    return json{
        {"name", "coarse_clock"},
        {"channels", {{"value", {{"reducer", "overwrite"}}}, {"tail", {{"reducer", "overwrite"}}}}},
        {"nodes", {{"gate", {{"type", "coarse_gate"}}}, {"tail", {{"type", "coarse_tail"}}}}},
        {"edges", json::array({json{{"from", "__start__"}, {"to", "gate"}},
                               json{{"from", "gate"}, {"to", "tail"}},
                               json{{"from", "tail"}, {"to", "__end__"}}})}};
}

Checkpoint coarse_cp(const std::string& thread_id, int step, int value) {
    auto cp      = make_state_cp(thread_id, step, {{"x", {value, static_cast<uint64_t>(value)}}});
    cp.timestamp = CoarseSqliteStore::kTimestamp;
    return cp;
}

std::vector<std::string> ids_of(const std::vector<Checkpoint>& checkpoints) {
    std::vector<std::string> ids;
    for (const auto& checkpoint : checkpoints) ids.push_back(checkpoint.id);
    return ids;
}

}  // namespace

TEST(SqliteCheckpointCoarseClock, ALaterRunAtStepZeroIsTheLatestAndResumes) {
    coarse_gate_resumed.store(0);
    auto store  = std::make_shared<CoarseSqliteStore>(":memory:");
    auto engine = GraphEngine::compile(coarse_clock_graph(), NodeContext{}, store);

    RunConfig first;
    first.thread_id = "coarse-clock";
    first.input     = json{{"value", "go"}};
    const auto finished = engine->run(first);
    ASSERT_FALSE(finished.interrupted);
    const auto finished_cp = store->load_by_id(finished.checkpoint_id);
    ASSERT_TRUE(finished_cp);
    ASSERT_GT(finished_cp->step, 0);

    // The second run restarts at step 0 in the same millisecond, below the
    // first run's last step. Its pause is still the thread's latest.
    RunConfig second = first;
    second.input     = json{{"value", "ask"}};
    const auto paused = engine->run(second);
    ASSERT_TRUE(paused.interrupted);
    const auto latest = store->load_latest("coarse-clock");
    ASSERT_TRUE(latest);
    EXPECT_EQ(latest->id, paused.checkpoint_id) << "the checkpoint saved last is the latest";
    EXPECT_EQ(latest->interrupt_phase, CheckpointPhase::NodeInterrupt);
    EXPECT_EQ(latest->next_nodes, std::vector<std::string>{"gate"});
    EXPECT_EQ(latest->timestamp, finished_cp->timestamp);
    EXPECT_LT(latest->step, finished_cp->step);
    const auto history = store->list("coarse-clock");
    ASSERT_FALSE(history.empty());
    EXPECT_EQ(history.front().id, paused.checkpoint_id);

    // resume() takes the thread's latest checkpoint: the paused node runs.
    const auto resumed = engine->resume("coarse-clock", json("answered"));
    EXPECT_FALSE(resumed.interrupted);
    EXPECT_EQ(coarse_gate_resumed.load(), 1) << "the paused node runs with the answer";
    EXPECT_EQ(resumed.output["channels"]["value"]["value"], json("answered"));
    EXPECT_EQ(resumed.output["channels"]["tail"]["value"], json(true));
}

TEST(SqliteCheckpointCoarseClock, NodeInterruptReportsTheCheckpointItSaved) {
    coarse_gate_resumed.store(0);
    auto store  = std::make_shared<CoarseSqliteStore>(":memory:");
    auto engine = GraphEngine::compile(coarse_clock_graph(), NodeContext{}, store);

    RunConfig first;
    first.thread_id = "coarse-clock";
    first.input     = json{{"value", "go"}};
    ASSERT_FALSE(engine->run(first).interrupted);

    RunConfig second = first;
    second.input     = json{{"value", "ask"}};
    const auto paused = engine->run(second);
    ASSERT_TRUE(paused.interrupted);
    const auto saved = store->load_by_id(paused.checkpoint_id);
    ASSERT_TRUE(saved);
    EXPECT_EQ(saved->interrupt_phase, CheckpointPhase::NodeInterrupt);
    EXPECT_EQ(saved->next_nodes, std::vector<std::string>{"gate"});

    const auto resumed = engine->resume_from(second, paused.checkpoint_id, json("answered"));
    EXPECT_FALSE(resumed.interrupted);
    EXPECT_EQ(coarse_gate_resumed.load(), 1) << "the paused node runs with the answer";
    EXPECT_EQ(resumed.output["channels"]["value"]["value"], json("answered"));
    EXPECT_EQ(resumed.output["channels"]["tail"]["value"], json(true));
}

TEST(SqliteCheckpointCoarseClock, AStepZeroSaveAfterAHigherStepIsTheLatest) {
    CoarseSqliteStore store(":memory:");
    const auto high = coarse_cp("t", 5, 1);
    const auto low  = coarse_cp("t", 0, 2);
    store.save(high);
    store.save(low);
    ASSERT_TRUE(store.load_latest("t"));
    EXPECT_EQ(store.load_latest("t")->id, low.id);
    EXPECT_EQ(ids_of(store.list("t")), (std::vector<std::string>{low.id, high.id}));
}

TEST(SqliteCheckpointCoarseClock, EqualStepSavesKeepTheirSaveOrder) {
    // Two interrupt_before gates of one step each save a Before checkpoint of
    // that step (#396), here in one millisecond.
    CoarseSqliteStore store(":memory:");
    std::vector<std::string> saved;
    for (int gate = 0; gate < 4; ++gate) {
        auto cp            = coarse_cp("t", 3, gate + 1);
        cp.interrupt_phase = CheckpointPhase::Before;
        store.save(cp);
        saved.insert(saved.begin(), cp.id);
        ASSERT_TRUE(store.load_latest("t"));
        EXPECT_EQ(store.load_latest("t")->id, cp.id) << "after gate " << gate;
    }
    EXPECT_EQ(ids_of(store.list("t")), saved);
    EXPECT_EQ(ids_of(store.list("t", 2)), (std::vector<std::string>{saved[0], saved[1]}));
}

TEST(SqliteCheckpointCoarseClock, AResavedIdBecomesTheLatestOnce) {
    // As in the in-memory store: a save of an ID the thread holds replaces it
    // and makes it the latest; the history lists it once, in its new place.
    CoarseSqliteStore store(":memory:");
    auto       first  = coarse_cp("t", 0, 1);
    const auto second = coarse_cp("t", 1, 2);
    store.save(first);
    store.save(second);
    first.next_nodes = {"edited"};
    store.save(first);
    const auto latest = store.load_latest("t");
    ASSERT_TRUE(latest);
    EXPECT_EQ(latest->id, first.id);
    EXPECT_EQ(latest->next_nodes, std::vector<std::string>{"edited"});
    EXPECT_EQ(ids_of(store.list("t")), (std::vector<std::string>{first.id, second.id}));

    InMemoryCheckpointStore reference;
    auto reference_first = first;
    reference_first.next_nodes = {"__end__"};
    reference.save(reference_first);
    reference.save(second);
    reference.save(first);
    EXPECT_EQ(ids_of(reference.list("t")), ids_of(store.list("t")));
    ASSERT_TRUE(reference.load_latest("t"));
    EXPECT_EQ(reference.load_latest("t")->next_nodes, latest->next_nodes);
}

TEST(SqliteCheckpointCoarseClock, ThreadsKeepSeparateSaveOrders) {
    CoarseSqliteStore store(":memory:");
    const auto a0 = coarse_cp("a", 4, 1);
    const auto b0 = coarse_cp("b", 0, 2);
    const auto a1 = coarse_cp("a", 0, 3);
    store.save(a0);
    store.save(b0);
    store.save(a1);
    EXPECT_EQ(ids_of(store.list("a")), (std::vector<std::string>{a1.id, a0.id}));
    EXPECT_EQ(ids_of(store.list("b")), (std::vector<std::string>{b0.id}));
    store.delete_thread("a");
    EXPECT_FALSE(store.load_latest("a"));
    const auto a2 = coarse_cp("a", 7, 4);
    const auto a3 = coarse_cp("a", 0, 5);
    store.save(a2);
    store.save(a3);
    EXPECT_EQ(ids_of(store.list("a")), (std::vector<std::string>{a3.id, a2.id}));
}

namespace {

// neograph_checkpoints as the release before save_seq created it, with its
// index and rows that release wrote: in thread "t" its order was old-3, old-2,
// old-1. A file it left is in WAL mode; a file from another tool may not be.
constexpr const char* kPreviousSqliteSchema = R"SQL(
    CREATE TABLE neograph_checkpoints (
        thread_id TEXT NOT NULL, checkpoint_id TEXT NOT NULL,
        parent_id TEXT NOT NULL DEFAULT '', current_node TEXT NOT NULL DEFAULT '',
        next_nodes TEXT NOT NULL DEFAULT '[]',
        interrupt_phase TEXT NOT NULL DEFAULT 'completed',
        barrier_state TEXT NOT NULL DEFAULT '{}', channel_versions TEXT NOT NULL DEFAULT '{}',
        global_version INTEGER NOT NULL DEFAULT 0, metadata TEXT NOT NULL DEFAULT '{}',
        step INTEGER NOT NULL DEFAULT 0, timestamp_ms INTEGER NOT NULL DEFAULT 0,
        schema_version INTEGER NOT NULL DEFAULT 2, checkpoint_shape TEXT,
        PRIMARY KEY (thread_id, checkpoint_id));
    CREATE INDEX neograph_checkpoints_recent
        ON neograph_checkpoints (thread_id, timestamp_ms DESC, step DESC);
    INSERT INTO neograph_checkpoints (thread_id, checkpoint_id, step, timestamp_ms) VALUES
        ('t', 'old-1', 0, 1000), ('t', 'old-3', 0, 2000), ('t', 'old-2', 1, 1000),
        ('other', 'other-1', 9, 5);
)SQL";

using RawSqlite = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;

// A separate connection, as another process or an older release has it.
RawSqlite open_raw(const std::filesystem::path& path) {
    sqlite3* raw = nullptr;
    const int opened = sqlite3_open(path.string().c_str(), &raw);
    RawSqlite db(raw, &sqlite3_close);
    if (opened != SQLITE_OK) throw std::runtime_error("cannot open " + path.string());
    return db;
}

// "" on success, else SQLite's message.
std::string exec_raw(sqlite3* db, const std::string& sql) {
    char* error = nullptr;
    const int status = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error);
    const std::string message = error ? error : "";
    sqlite3_free(error);
    return status == SQLITE_OK ? std::string() : message.empty() ? "error" : message;
}

std::string exec_on(const std::filesystem::path& path, const std::string& sql) {
    auto db = open_raw(path);
    return exec_raw(db.get(), sql);
}

std::string query_text(const std::filesystem::path& path, const std::string& sql) {
    auto db = open_raw(path);
    sqlite3_stmt* statement = nullptr;
    if (sqlite3_prepare_v2(db.get(), sql.c_str(), -1, &statement, nullptr) != SQLITE_OK)
        return "<prepare failed>";
    std::string value = "<no row>";
    if (sqlite3_step(statement) == SQLITE_ROW)
        value = sqlite3_column_type(statement, 0) == SQLITE_NULL
                    ? "<null>"
                    : reinterpret_cast<const char*>(sqlite3_column_text(statement, 0));
    sqlite3_finalize(statement);
    return value;
}

}  // namespace

// A database written before save_seq existed: its rows keep their
// (timestamp_ms, step) order, behind every row saved since. The migration adds
// a nullable column, rewrites no row, and runs again without effect.
TEST(SqliteCheckpointSaveOrderMigration, LegacyRowsKeepTheirOrderBehindNewSaves) {
    const test_support::UniqueTempDir dir("neograph-save-order-");
    const auto path = dir.path() / "checkpoints.sqlite";
    const auto exec = [&](const std::string& sql) { return exec_on(path, sql); };
    const auto query_int = [&](const std::string& sql) { return std::stoll(query_text(path, sql)); };
    ASSERT_EQ(exec(kPreviousSqliteSchema), "");

    std::vector<std::string> legacy_order{"old-3", "old-2", "old-1"};
    {
        SqliteCheckpointStore store(path.string());
        EXPECT_EQ(ids_of(store.list("t")), legacy_order) << "legacy rows keep (timestamp_ms, step)";
        ASSERT_TRUE(store.load_latest("t"));
        EXPECT_EQ(store.load_latest("t")->id, "old-3");

        // A new save is the latest, though its timestamp and step are lower.
        auto fresh      = make_state_cp("t", 0, {{"x", {1, 1}}});
        fresh.timestamp = 1;
        store.save(fresh);
        legacy_order.insert(legacy_order.begin(), fresh.id);
        EXPECT_EQ(ids_of(store.list("t")), legacy_order);
        EXPECT_EQ(ids_of(store.list("other")), (std::vector<std::string>{"other-1"}));
    }
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM neograph_checkpoints"), 5);
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM neograph_checkpoints WHERE save_seq IS NULL"), 4)
        << "the migration rewrites no legacy row";
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM sqlite_master WHERE name = 'neograph_checkpoints_recent'"), 0);
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM sqlite_master WHERE name = 'neograph_checkpoints_save_order'"), 1);

    // A writer that does not set save_seq, as an older release does, is
    // numbered by the trigger and is the latest.
    ASSERT_EQ(exec("INSERT INTO neograph_checkpoints (thread_id, checkpoint_id, step, timestamp_ms) "
                   "VALUES ('t', 'older-writer', 0, 0)"), "");
    legacy_order.insert(legacy_order.begin(), "older-writer");
    {
        // Opening again migrates nothing and keeps the order.
        SqliteCheckpointStore store(path.string());
        EXPECT_EQ(ids_of(store.list("t")), legacy_order);
        EXPECT_EQ(query_int("SELECT COUNT(*) FROM pragma_table_info('neograph_checkpoints') "
                            "WHERE name = 'save_seq'"), 1);

        // Re-saving a legacy row numbers it: it moves to the newest place.
        auto old_two = store.load_by_id("old-2");
        ASSERT_TRUE(old_two);
        store.save(*old_two);
        legacy_order.erase(std::find(legacy_order.begin(), legacy_order.end(), "old-2"));
        legacy_order.insert(legacy_order.begin(), "old-2");
        EXPECT_EQ(ids_of(store.list("t")), legacy_order);
        ASSERT_TRUE(store.load_latest("t"));
        EXPECT_EQ(store.load_latest("t")->id, "old-2");
    }
    EXPECT_EQ(query_int("SELECT COUNT(*) FROM neograph_checkpoints WHERE save_seq IS NULL"), 3);
}

TEST(SqliteCheckpointSaveOrderMigration, TheSaveOrderNeedsNoSort) {
    const auto path = std::filesystem::temp_directory_path() /
                      ("neograph-save-order-plan-" + Checkpoint::generate_id() + ".sqlite");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code ignored;
            for (const auto& suffix : {"", "-wal", "-shm"})
                std::filesystem::remove(path.string() + suffix, ignored);
        }
    } cleanup{path};
    { SqliteCheckpointStore store(path.string()); }
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(path.string().c_str(), &raw), SQLITE_OK);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, &sqlite3_close);
    sqlite3_stmt* statement = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db.get(),
        "EXPLAIN QUERY PLAN SELECT checkpoint_id FROM neograph_checkpoints WHERE thread_id = ?1 "
        "ORDER BY save_seq DESC, timestamp_ms DESC, step DESC LIMIT 1", -1, &statement, nullptr),
        SQLITE_OK);
    std::string plan;
    while (sqlite3_step(statement) == SQLITE_ROW)
        plan += reinterpret_cast<const char*>(sqlite3_column_text(statement, 3)) + std::string("\n");
    sqlite3_finalize(statement);
    EXPECT_NE(plan.find("neograph_checkpoints_save_order"), std::string::npos) << plan;
    EXPECT_EQ(plan.find("TEMP B-TREE"), std::string::npos) << plan;
}

// ── Concurrent opens of one database ──────────────────────────────────
//
// Two stores, or two processes, may open one database at the same moment, as
// a restarted host does. A store that is not first to switch a new file to
// WAL got SQLITE_BUSY from PRAGMA journal_mode=WAL at once, whatever its busy
// timeout ("exec failed: database is locked", in about one round in eight of
// four stores on Linux); each open now waits for the others within the busy
// timeout, and the schema and its migrations commit once.

namespace {

// Opens `stores` stores on `path` together and saves one checkpoint from each
// into thread "shared"; returns each open's error, "" when it succeeded.
std::vector<std::string> open_together(const std::filesystem::path& path, int stores) {
    std::barrier                          start(stores);
    std::vector<std::future<std::string>> opened;
    for (int i = 0; i < stores; ++i) {
        opened.push_back(std::async(std::launch::async, [&, i] {
            start.arrive_and_wait();
            try {
                SqliteCheckpointStore store(path.string());
                store.save(make_state_cp("shared", i, {{"x", {i, static_cast<uint64_t>(i + 1)}}}));
                return std::string();
            } catch (const std::exception& error) {
                return std::string(error.what());
            }
        }));
    }
    std::vector<std::string> errors;
    for (auto& open : opened) errors.push_back(open.get());
    return errors;
}

}  // namespace

TEST(SqliteCheckpointConcurrentOpen, StoresOpeningOneNewFileTogetherAllOpen) {
    constexpr int kStores = 6;
    const test_support::UniqueTempDir dir("neograph-concurrent-open-");
    for (int round = 0; round < 40; ++round) {
        const auto path = dir.path() / ("round-" + std::to_string(round) + ".sqlite");
        EXPECT_EQ(open_together(path, kStores), std::vector<std::string>(kStores)) << "round " << round;
        SqliteCheckpointStore check(path.string());
        EXPECT_EQ(check.list("shared").size(), static_cast<size_t>(kStores)) << "round " << round;
        EXPECT_EQ(query_text(path, "PRAGMA journal_mode"), "wal");
    }
}

TEST(SqliteCheckpointConcurrentOpen, AnOpenWaitsForAReaderOfARollbackJournalFile) {
    // Another connection reads a file that is not yet in WAL mode: the switch
    // waits until it finishes, within the busy timeout.
    const test_support::UniqueTempDir dir("neograph-open-reader-");
    const auto path = dir.path() / "shared.sqlite";
    auto reader = open_raw(path);
    ASSERT_EQ(exec_raw(reader.get(), "CREATE TABLE other(x INTEGER); INSERT INTO other VALUES (1);"), "");
    ASSERT_EQ(exec_raw(reader.get(), "BEGIN; SELECT x FROM other;"), "");
    std::thread finish([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        (void)exec_raw(reader.get(), "COMMIT;");
    });
    const auto started = std::chrono::steady_clock::now();
    std::string error;
    try {
        SqliteCheckpointStore store(path.string(), std::chrono::seconds(10));
        store.save(make_state_cp("t", 0, {{"x", {1, 1}}}));
    } catch (const std::exception& failure) {
        error = failure.what();
    }
    const auto waited = std::chrono::steady_clock::now() - started;
    finish.join();
    EXPECT_EQ(error, "");
    EXPECT_GE(waited, std::chrono::milliseconds(200)) << "the open waited for the reader";
    EXPECT_EQ(query_text(path, "PRAGMA journal_mode"), "wal");
    EXPECT_EQ(query_text(path, "SELECT COUNT(*) FROM neograph_checkpoints"), "1");
}

TEST(SqliteCheckpointConcurrentOpen, AnOpenGivesUpWhenAReaderOutlastsTheBusyTimeout) {
    const test_support::UniqueTempDir dir("neograph-open-timeout-");
    const auto path = dir.path() / "shared.sqlite";
    auto reader = open_raw(path);
    ASSERT_EQ(exec_raw(reader.get(), "CREATE TABLE other(x INTEGER); INSERT INTO other VALUES (1);"), "");
    ASSERT_EQ(exec_raw(reader.get(), "BEGIN; SELECT x FROM other;"), "");
    const auto started = std::chrono::steady_clock::now();
    std::string error;
    try {
        SqliteCheckpointStore store(path.string(), std::chrono::milliseconds(150));
    } catch (const std::exception& failure) {
        error = failure.what();
    }
    const auto waited = std::chrono::steady_clock::now() - started;
    (void)exec_raw(reader.get(), "COMMIT;");
    EXPECT_NE(error.find("database is locked"), std::string::npos) << error;
    EXPECT_GE(waited, std::chrono::milliseconds(140)) << "the open used its busy timeout";
    EXPECT_LT(waited, std::chrono::seconds(5));
}

TEST(SqliteCheckpointSaveOrderMigration, StoresOpeningAnOldSchemaFileTogetherMigrateItOnce) {
    // The previous release's file, in WAL mode as it leaves one, or in
    // rollback mode as another tool may: stores opening it together each wait
    // for the migration, and it runs once.
    constexpr int kStores = 4;
    const test_support::UniqueTempDir dir("neograph-concurrent-migration-");
    for (int round = 0; round < 30; ++round) {
        const bool wal  = round % 2 == 0;
        const auto path = dir.path() / ("round-" + std::to_string(round) + ".sqlite");
        ASSERT_EQ(exec_on(path, std::string(wal ? "PRAGMA journal_mode=WAL;" : "") + kPreviousSqliteSchema),
                  "");
        std::barrier                                         start(kStores);
        std::vector<std::future<std::vector<std::string>>> opened;
        for (int i = 0; i < kStores; ++i) {
            opened.push_back(std::async(std::launch::async, [&, i] {
                start.arrive_and_wait();
                try {
                    SqliteCheckpointStore store(path.string());
                    auto ids = ids_of(store.list("t"));
                    auto cp  = make_state_cp("t", 0, {{"x", {i, static_cast<uint64_t>(i + 1)}}});
                    cp.timestamp = 1;
                    store.save(cp);
                    return ids;
                } catch (const std::exception& error) {
                    return std::vector<std::string>{std::string("error: ") + error.what()};
                }
            }));
        }
        for (auto& open : opened) {
            const auto seen = open.get();
            // Before every save, a store saw the legacy rows in their order;
            // after another store's save, that save comes first.
            ASSERT_GE(seen.size(), 3u) << "round " << round << ": " << (seen.empty() ? "" : seen[0]);
            EXPECT_EQ(std::vector<std::string>(seen.end() - 3, seen.end()),
                      (std::vector<std::string>{"old-3", "old-2", "old-1"}))
                << "round " << round;
        }
        EXPECT_EQ(query_text(path, "SELECT COUNT(*) FROM pragma_table_info('neograph_checkpoints') "
                                   "WHERE name = 'save_seq'"),
                  "1");
        EXPECT_EQ(query_text(path, "SELECT COUNT(*) FROM neograph_checkpoints WHERE save_seq IS NULL"), "4");
        EXPECT_EQ(query_text(path, "SELECT COUNT(DISTINCT save_seq) FROM neograph_checkpoints "
                                   "WHERE thread_id = 't' AND save_seq IS NOT NULL"),
                  std::to_string(kStores));
        EXPECT_EQ(query_text(path, "PRAGMA journal_mode"), "wal");
        SqliteCheckpointStore check(path.string());
        const auto order = ids_of(check.list("t"));
        ASSERT_EQ(order.size(), static_cast<size_t>(kStores + 3));
        EXPECT_EQ(std::vector<std::string>(order.end() - 3, order.end()),
                  (std::vector<std::string>{"old-3", "old-2", "old-1"}));
    }
}

TEST_F(SqliteCheckpointTest, T5_EqualFenceSucceedsAndLowerFenceThrows) {
    const std::string owner = "scope-t5";
    const std::string run_id = "run-t5";
    EXPECT_EQ(store->load_fence(owner, run_id), 0u);
    EXPECT_EQ(store->raise_fence(owner, run_id, 2), 2u);
    EXPECT_EQ(store->load_fence(owner, run_id), 2u);

    const CheckpointWriteFence f2{owner, run_id, 2};
    const CheckpointWriteFence f1{owner, run_id, 1};

    auto cp = make_state_cp("t-t5", 1, {{"x", {10, 1}}});
    EXPECT_NO_THROW(store->save(cp, f2));

    PendingWrite pw;
    pw.task_id = "task-t5";
    pw.node_name = "node";
    pw.writes = json::array();
    pw.step = 1;
    EXPECT_NO_THROW(store->put_writes("t-t5", cp.id, pw, f2));

    auto stale_cp = make_state_cp("t-t5", 2, {{"x", {20, 2}}});
    try {
        store->save(stale_cp, f1);
        FAIL() << "Expected CheckpointWriteFenceError for wf=1 < sf=2";
    } catch (const CheckpointWriteFenceError& err) {
        EXPECT_EQ(err.refusal().owner_scope, owner);
        EXPECT_EQ(err.refusal().run_id, run_id);
        EXPECT_EQ(err.refusal().writer_fence, 1u);
        EXPECT_EQ(err.refusal().stored_fence, 2u);
    }
    EXPECT_EQ(store->load_latest("t-t5")->id, cp.id);

    PendingWrite stale_pw = pw;
    stale_pw.task_id = "stale-task";
    EXPECT_THROW(store->put_writes("t-t5", cp.id, stale_pw, f1), CheckpointWriteFenceError);
    EXPECT_EQ(store->get_writes("t-t5", cp.id).size(), 1u);

    // wf > sf advances stored_fence to wf; raise_fence with lower min_fence is a no-op max.
    const CheckpointWriteFence f3{owner, run_id, 3};
    auto cp3 = make_state_cp("t-t5", 3, {{"x", {30, 3}}});
    EXPECT_NO_THROW(store->save(cp3, f3));
    EXPECT_EQ(store->load_fence(owner, run_id), 3u);
    EXPECT_EQ(store->raise_fence(owner, run_id, 2), 3u);
    EXPECT_EQ(store->load_fence(owner, run_id), 3u);

    // clear_writes and delete_thread are fenced for both refusal (wf < sf) and acceptance (wf >= sf).
    EXPECT_THROW(store->clear_writes("t-t5", cp.id, f2), CheckpointWriteFenceError);
    EXPECT_EQ(store->get_writes("t-t5", cp.id).size(), 1u);
    EXPECT_NO_THROW(store->clear_writes("t-t5", cp.id, f3));
    EXPECT_TRUE(store->get_writes("t-t5", cp.id).empty());

    EXPECT_THROW(store->delete_thread("t-t5", f2), CheckpointWriteFenceError);
    EXPECT_TRUE(store->load_latest("t-t5").has_value());
    EXPECT_NO_THROW(store->delete_thread("t-t5", f3));
    EXPECT_FALSE(store->load_latest("t-t5").has_value());

    // Managed-budget mutations are fenced for both refusal (wf < sf) and acceptance (wf >= sf).
    ManagedBudgetLeaseScope mb_scope;
    mb_scope.owner_scope = owner;
    mb_scope.thread_id = "mb-t5";
    mb_scope.graph_identity = "mb-graph-t5";
    mb_scope.original_ceiling = 100;

    EXPECT_THROW((void)store->acquire_managed_budget_lease(mb_scope, "", "", f2),
                 CheckpointWriteFenceError);
    auto mb_lease = store->acquire_managed_budget_lease(mb_scope, "", "", f3);
    ASSERT_NE(mb_lease, nullptr);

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
        {"bank_generation", mb_lease->bank_generation()},
        {"head_checkpoint_id", ""},
        {"head_commitment", ""},
        {"revision", mb_lease->revision()},
        {"actor", mb_lease->actor_id()},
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
    detail::ManagedBudgetJournalAccess::bind_cpp_native_retention(mb_lease, owned_head);

    const std::string req_digest = "sha256:" + std::string(64, 'a');
    EXPECT_THROW((void)store->begin_managed_budget_effect(mb_lease, "eff-1", 10, req_digest, f2),
                 CheckpointWriteFenceError);
    auto mb_receipt = store->begin_managed_budget_effect(mb_lease, "eff-1", 10, req_digest, f3);
    ASSERT_TRUE(mb_receipt.active());

    sp::Usage usage;
    usage.stage = sp::UsageStage::Final;
    usage.quality = sp::UsageQuality::Consistent;
    usage.input_total = sp::Count{3, sp::Evidence::Derived};
    usage.output_total = sp::Count{2, sp::Evidence::Derived};
    usage.total = sp::Count{5, sp::Evidence::Derived};

    neograph::UsageAccumulator acc;
    ASSERT_TRUE(acc.try_reserve(10, mb_scope.original_ceiling));
    ASSERT_TRUE(acc.remember_provider_effect("eff-1"));
    acc.settle_reservation(10, usage);
    const auto authority = acc.authority_snapshot();

    sp::Completion comp;
    comp.usage = usage;
    auto outcome = std::make_shared<const sp::Outcome>(std::move(comp));

    EXPECT_THROW(store->settle_managed_budget_effect(mb_lease, mb_receipt, outcome, authority, f2),
                 CheckpointWriteFenceError);
    EXPECT_NO_THROW(
        store->settle_managed_budget_effect(mb_lease, mb_receipt, outcome, authority, f3));

    Checkpoint mb_cp = make_state_cp(mb_scope.thread_id, 1, {{"x", {1, 1}}});
    mb_cp.parent_id = "";
    mb_cp.channel_values["provider_managed_budget"] = json{
        {"data", json{
            {"schema", "neograph.graph-managed-bank/v1"},
            {"charged", authority.charged},
            {"reserved", authority.reserved},
            {"provider_effects", json(authority.provider_effects)},
            {"reports", neograph::provider_codec::encode_usage(authority.reports)},
            {"has_report", authority.has_report},
            {"ceiling", mb_scope.original_ceiling},
            {"owner_scope", mb_scope.owner_scope},
            {"thread_id", mb_scope.thread_id},
            {"graph_identity", mb_scope.graph_identity},
        }},
    };

    EXPECT_THROW(store->publish_managed_budget_checkpoint(mb_lease, mb_cp, f2),
                 CheckpointWriteFenceError);
    EXPECT_NO_THROW(store->publish_managed_budget_checkpoint(mb_lease, mb_cp, f3));

    EXPECT_THROW(store->release_managed_budget_lease(mb_lease, f2), CheckpointWriteFenceError);
    EXPECT_NO_THROW(store->release_managed_budget_lease(mb_lease, f3));
}

TEST(SqliteCheckpointFenceConcurrency, T3a_WriteGuardHoldsTransactionUntilReleasedBeforeRaiseCommits) {
    const test_support::UniqueTempDir dir("neograph-t3a-sqlite-");

    for (const char* op_kind : {"save", "put_writes", "managed_budget"}) {
        SCOPED_TRACE(op_kind);
        const auto path = dir.path() / (std::string(op_kind) + ".sqlite");
        const std::string owner = "scope-t3a";
        const std::string run_id = "run-t3a";
        const CheckpointWriteFence f1{owner, run_id, 1};

        std::promise<void> at_write_guard;
        std::shared_future<void> release_write_guard = std::promise<void>().get_future().share();
        std::promise<void> release_promise;
        release_write_guard = release_promise.get_future().share();
        std::atomic<bool> guard_active{false};

        SqliteCheckpointStore conn1(
            path.string(), std::chrono::seconds(5),
            [&](sqlite3*, const std::string&) {
                if (guard_active.exchange(false)) {
                    at_write_guard.set_value();
                    release_write_guard.wait();
                }
            });
        SqliteCheckpointStore conn2(path.string(), std::chrono::seconds(5));

        ManagedBudgetLeaseScope mb_scope;
        mb_scope.owner_scope = owner;
        mb_scope.thread_id = "t";
        mb_scope.graph_identity = "g";
        mb_scope.original_ceiling = 100;

        guard_active.store(true);
        auto writer_fut = std::async(std::launch::async, [&] {
            if (std::string(op_kind) == "save") {
                conn1.save(make_state_cp("t", 1, {{"x", {1, 1}}}), f1);
            } else if (std::string(op_kind) == "put_writes") {
                PendingWrite pw;
                pw.task_id = "task-1";
                pw.node_name = "n";
                pw.writes = json::array();
                conn1.put_writes("t", "p0", pw, f1);
            } else {
                (void)conn1.acquire_managed_budget_lease(mb_scope, "", "", f1);
            }
        });

        at_write_guard.get_future().wait();

        std::promise<void> c2_started;
        auto raiser_fut = std::async(std::launch::async, [&] {
            c2_started.set_value();
            return conn2.raise_fence(owner, run_id, 2);
        });
        c2_started.get_future().wait();
        EXPECT_EQ(raiser_fut.wait_for(std::chrono::milliseconds(50)),
                  std::future_status::timeout);
        release_promise.set_value();

        EXPECT_NO_THROW(writer_fut.get());
        EXPECT_EQ(raiser_fut.get(), 2u);
        EXPECT_EQ(conn2.load_fence(owner, run_id), 2u);
        EXPECT_THROW(conn1.save(make_state_cp("t", 2, {{"x", {2, 2}}}), f1),
                     CheckpointWriteFenceError);
    }
}

TEST(SqliteCheckpointFenceConcurrency, T3b_RaiseGuardBeforeCommitRefusesConcurrentStaleWriter) {
    const test_support::UniqueTempDir dir("neograph-t3b-sqlite-");

    for (const char* op_kind : {"save", "put_writes", "managed_budget"}) {
        SCOPED_TRACE(op_kind);
        const auto path = dir.path() / (std::string(op_kind) + ".sqlite");
        const std::string owner = "scope-t3b";
        const std::string run_id = "run-t3b";
        const CheckpointWriteFence f1{owner, run_id, 1};

        SqliteCheckpointStore conn1(path.string(), std::chrono::seconds(5));
        SqliteCheckpointStore conn2(path.string(), std::chrono::seconds(5));

        ManagedBudgetLeaseScope mb_scope;
        mb_scope.owner_scope = owner;
        mb_scope.thread_id = "t";
        mb_scope.graph_identity = "g";
        mb_scope.original_ceiling = 100;

        std::promise<void> at_raise_guard;
        std::promise<void> release_raise_promise;
        auto release_raise = release_raise_promise.get_future().share();
        conn1.set_raise_guard([&](const std::string&, const std::string&, std::uint64_t) {
            at_raise_guard.set_value();
            release_raise.wait();
        });

        std::promise<void> c2_entering_write;
        conn2.set_before_write_hook([&](const std::string&, const CheckpointWriteFence&) {
            c2_entering_write.set_value();
        });

        auto raiser_fut = std::async(std::launch::async, [&] {
            return conn1.raise_fence(owner, run_id, 2);
        });
        at_raise_guard.get_future().wait();

        auto writer_fut = std::async(std::launch::async, [&] {
            if (std::string(op_kind) == "save") {
                conn2.save(make_state_cp("t", 1, {{"x", {1, 1}}}), f1);
            } else if (std::string(op_kind) == "put_writes") {
                PendingWrite pw;
                pw.task_id = "task-1";
                pw.node_name = "n";
                pw.writes = json::array();
                conn2.put_writes("t", "p0", pw, f1);
            } else {
                (void)conn2.acquire_managed_budget_lease(mb_scope, "", "", f1);
            }
        });

        c2_entering_write.get_future().wait();
        release_raise_promise.set_value();

        EXPECT_EQ(raiser_fut.get(), 2u);
        try {
            writer_fut.get();
            FAIL() << "Expected CheckpointWriteFenceError";
        } catch (const CheckpointWriteFenceError& err) {
            EXPECT_EQ(err.refusal().owner_scope, owner);
            EXPECT_EQ(err.refusal().run_id, run_id);
            EXPECT_EQ(err.refusal().writer_fence, 1u);
            EXPECT_EQ(err.refusal().stored_fence, 2u);
        }
        EXPECT_FALSE(conn1.load_latest("t").has_value());
        EXPECT_TRUE(conn1.get_writes("t", "p0").empty());
        EXPECT_FALSE(conn1.requires_managed_budget("t"));
        if (std::string(op_kind) == "managed_budget") {
            auto fresh_lease = conn1.acquire_managed_budget_lease(
                mb_scope, "", "", CheckpointWriteFence{owner, run_id, 2});
            ASSERT_NE(fresh_lease, nullptr);
            EXPECT_FALSE(fresh_lease->bank_generation().empty());
            EXPECT_EQ(fresh_lease->revision(), 1u);
        }
    }
}

// ── Portable provider history opt-in without NativeArchive ─────────────────

namespace {

json portable_history_interrupt_graph() {
    return {
        {"name", "portable-history-checkpoint"},
        {"channels", {{"messages", {{"reducer", "append"}}}}},
        {"nodes", {{"first", {{"type", "llm_call"}}}, {"second", {{"type", "llm_call"}}}}},
        {"edges", json::array({
            {{"from", "__start__"}, {"to", "first"}},
            {{"from", "first"}, {"to", "second"}},
            {{"from", "second"}, {"to", "__end__"}}})},
        {"interrupt_after", json::array({"first"})}};
}

sp::Message genuine_portable_chat_message(const sp::descriptor::ValidatedDescriptor& descriptor) {
    sp::chat::Request request = sp::chat::Request::simple("fixture-model", "message");
    auto encoded              = sp::chat::encode(descriptor, request, false);
    if (const auto* error = std::get_if<sp::Error>(&encoded))
        throw std::logic_error(error->safe_message);
    sp::Accumulator accumulator;
    sp::chat::Codec codec(descriptor, sp::chat::Mode::Buffered, accumulator, {},
                          std::get<sp::chat::EncodedRequest>(std::move(encoded)).context);
    codec.buffered(
        R"({"id":"c1","object":"chat.completion","created":1,"model":"fixture-model",
            "choices":[{"index":0,"message":{"role":"assistant","content":"hello"},"finish_reason":"stop"}]})",
        {});
    codec.finish();
    auto outcome = accumulator.take_outcome();
    if (!outcome || !std::holds_alternative<sp::Completion>(*outcome))
        throw std::logic_error("portable chat fixture response was not admitted");
    auto messages = std::get<sp::Completion>(std::move(*outcome)).messages;
    if (messages.size() != 1 || !messages.front().native)
        throw std::logic_error("portable chat fixture response lacked native state");
    return std::move(messages.front());
}

struct PortableHistoryProbe {
    unsigned                       provider_calls = 0;
    std::vector<sp::chat::Request> requests;
};

EngineConfig portable_history_config(const std::shared_ptr<neograph::Provider>&      provider,
                                     const std::shared_ptr<SqliteCheckpointStore>& checkpoints,
                                     bool                                          portable_without_archive) {
    EngineConfig config;
    config.node_context.provider                     = provider;
    config.node_context.model                        = "fixture-model";
    config.checkpoint_store                          = checkpoints;
    config.native_history_archive                    = nullptr;
    config.portable_provider_history_without_archive = portable_without_archive;
    return config;
}

}  // namespace

TEST(SqliteCheckpointPortableHistory, DefaultFlagRefusesPlainTextNativeMessageWithoutArchive) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-portable-default-");
    const auto db_path    = dir.file("checkpoint.sqlite");
    const auto descriptor = neograph::test::descriptor("openai.chat");
    const auto msg        = genuine_portable_chat_message(descriptor);

    auto probe    = std::make_shared<PortableHistoryProbe>();
    auto outcome  = neograph::test::success(std::vector<sp::Message>{msg});
    auto provider = std::make_shared<neograph::test::LocalProvider>(
        [probe, outcome](neograph::ProviderRequest request, const neograph::PreparedProviderRequest&,
                         const neograph::test::LocalProvider::EventCallback&)
            -> asio::awaitable<sp::runtime::Result> {
            ++probe->provider_calls;
            probe->requests.push_back(std::get<sp::chat::Request>(std::move(request.payload)));
            co_return outcome;
        },
        "portable-default", neograph::test::make_client(descriptor));
    auto checkpoints = std::make_shared<SqliteCheckpointStore>(db_path);
    auto engine      = GraphEngine::build(portable_history_interrupt_graph(),
                                          portable_history_config(provider, checkpoints, false));

    RunConfig run;
    run.thread_id = "portable-default-thread";
    run.input     = {{"messages", json::array({{{"role", "user"}, {"content", "hi"}}})}};
    run.usage     = std::make_shared<neograph::UsageAccumulator>();

    EXPECT_THROW((void)engine->run(run), std::exception);
    if (const auto saved = checkpoints->load_latest(run.thread_id)) {
        EXPECT_FALSE(saved->channel_values.contains("provider_histories"));
        EXPECT_FALSE(saved->channel_values.contains("provider_outcomes"));
    }
}

TEST(SqliteCheckpointPortableHistory, OptInPersistsStrictlyPortableHistoryAndRestoresWithoutArchive) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-portable-optin-");
    const auto db_path    = dir.file("checkpoint.sqlite");
    const auto descriptor = neograph::test::descriptor("openai.chat");
    const auto msg        = genuine_portable_chat_message(descriptor);
    ASSERT_TRUE(msg.native);

    std::string checkpoint_id;
    {
        auto probe    = std::make_shared<PortableHistoryProbe>();
        auto outcome  = neograph::test::success(std::vector<sp::Message>{msg});
        auto provider = std::make_shared<neograph::test::LocalProvider>(
            [probe, outcome](neograph::ProviderRequest request, const neograph::PreparedProviderRequest&,
                             const neograph::test::LocalProvider::EventCallback&)
                -> asio::awaitable<sp::runtime::Result> {
                ++probe->provider_calls;
                probe->requests.push_back(std::get<sp::chat::Request>(std::move(request.payload)));
                co_return outcome;
            },
            "portable-optin-1", neograph::test::make_client(descriptor));
        auto checkpoints = std::make_shared<SqliteCheckpointStore>(db_path);
        auto engine      = GraphEngine::build(portable_history_interrupt_graph(),
                                              portable_history_config(provider, checkpoints, true));

        RunConfig run;
        run.thread_id = "portable-optin-thread";
        run.input     = {{"messages", json::array({{{"role", "user"}, {"content", "hi"}}})}};
        run.usage     = std::make_shared<neograph::UsageAccumulator>();

        const auto interrupted = engine->run(run);
        ASSERT_TRUE(interrupted.interrupted);
        checkpoint_id = interrupted.checkpoint_id;
        EXPECT_EQ(probe->provider_calls, 1u);

        const auto saved = checkpoints->load_by_id(checkpoint_id);
        ASSERT_TRUE(saved);
        ASSERT_TRUE(saved->channel_values.contains("provider_history_native_retained"));
        EXPECT_FALSE(saved->channel_values.at("provider_history_native_retained").get<bool>());
        EXPECT_TRUE(saved->channel_values.at("provider_histories")
                        .at("messages")
                        .at("outcome")
                        .at("native_archive_reference")
                        .is_null());
    }

    auto probe2    = std::make_shared<PortableHistoryProbe>();
    auto final_out = neograph::test::success("done");
    auto provider2 = std::make_shared<neograph::test::LocalProvider>(
        [probe2, final_out](neograph::ProviderRequest request, const neograph::PreparedProviderRequest&,
                            const neograph::test::LocalProvider::EventCallback&)
            -> asio::awaitable<sp::runtime::Result> {
            ++probe2->provider_calls;
            probe2->requests.push_back(std::get<sp::chat::Request>(std::move(request.payload)));
            co_return final_out;
        },
        "portable-optin-2", neograph::test::make_client(descriptor));
    auto checkpoints2 = std::make_shared<SqliteCheckpointStore>(db_path);
    auto engine2      = GraphEngine::build(portable_history_interrupt_graph(),
                                           portable_history_config(provider2, checkpoints2, true));

    RunConfig resume_cfg;
    resume_cfg.thread_id = "portable-optin-thread";
    resume_cfg.usage     = std::make_shared<neograph::UsageAccumulator>();
    const auto completed = engine2->resume_from(resume_cfg, checkpoint_id);
    EXPECT_FALSE(completed.interrupted);
    EXPECT_EQ(probe2->provider_calls, 1u);
    ASSERT_EQ(probe2->requests.size(), 1u);
    const auto& replayed = probe2->requests.front().canonical_messages;
    ASSERT_GE(replayed.size(), 2u);
    EXPECT_EQ(replayed[0].joined_text(), "hi");
    EXPECT_EQ(replayed[1].joined_text(), "hello");
    EXPECT_FALSE(replayed[1].native);
    ASSERT_FALSE(completed.native_messages.empty());
    EXPECT_EQ(completed.native_messages.back().joined_text(), "done");
}

TEST(SqliteCheckpointPortableHistory, OptInStillRefusesAllNonPortableShapesWithNativeState) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-nonportable-");
    const auto descriptor = neograph::test::descriptor("openai.chat");
    const auto base_msg   = genuine_portable_chat_message(descriptor);
    ASSERT_TRUE(base_msg.native);

    auto make_case = [&](auto mutator) {
        sp::Message msg = base_msg;
        mutator(msg);
        return msg;
    };

    struct NonPortableCase {
        const char* name;
        sp::Message message;
    };
    std::vector<NonPortableCase> cases;
    cases.push_back({"wire_output", make_case([](sp::Message& m) {
                         m.wire_output = neograph::test::document(R"({"x":1})");
                     })});
    cases.push_back({"signed_thinking", make_case([](sp::Message& m) {
                         m.parts = {sp::Thinking{"inspect", std::string("fixture-sig")}};
                     })});
    cases.push_back({"redacted_thinking", make_case([](sp::Message& m) {
                         m.parts = {sp::RedactedThinking{"opaque-data"}};
                     })});
    cases.push_back({"reasoning", make_case([](sp::Message& m) {
                         m.parts = {sp::Reasoning{"rs-1", {"summary"}, {}, {}, {}}};
                     })});
    cases.push_back({"opaque", make_case([](sp::Message& m) {
                         m.parts = {sp::Opaque{"compaction", neograph::test::document(R"({"c":1})")}};
                     })});
    cases.push_back({"server_tool_result", make_case([](sp::Message& m) {
                         m.parts = {sp::ServerToolResult{
                             "srv-1", "web_search_tool_result", neograph::test::document(R"({"ok":true})")}};
                     })});
    cases.push_back({"thought", make_case([](sp::Message& m) {
                         m.parts = {sp::Thought{{"summary"}, std::nullopt}};
                     })});
    cases.push_back({"server_executed_tool_call", make_case([](sp::Message& m) {
                         sp::ToolCall tc;
                         tc.id    = "call-srv";
                         tc.name  = "web_search";
                         tc.kind  = sp::ToolCallKind::ServerExecuted;
                         tc.input = neograph::test::document(R"({"q":"x"})");
                         m.parts  = {std::move(tc)};
                     })});
    cases.push_back({"tool_result_with_opaque_part", make_case([](sp::Message& m) {
                         sp::ToolResult tr;
                         tr.tool_use_id = "call-1";
                         tr.content_parts.push_back(
                             sp::Opaque{"search_result", neograph::test::document(R"({"r":1})")});
                         m.parts = {std::move(tr)};
                     })});

    ASSERT_EQ(cases.size(), 9u);
    for (std::size_t idx = 0; idx < cases.size(); ++idx) {
        SCOPED_TRACE(cases[idx].name);
        const auto db_path  = dir.file("case-" + std::to_string(idx) + ".sqlite");
        auto       outcome  = neograph::test::success(std::vector<sp::Message>{cases[idx].message});
        auto       provider = std::make_shared<neograph::test::LocalProvider>(
            [outcome](neograph::ProviderRequest, const neograph::PreparedProviderRequest&,
                      const neograph::test::LocalProvider::EventCallback&)
                -> asio::awaitable<sp::runtime::Result> { co_return outcome; },
            "portable-reject-" + std::to_string(idx), neograph::test::make_client(descriptor));
        auto checkpoints = std::make_shared<SqliteCheckpointStore>(db_path);
        auto engine      = GraphEngine::build(portable_history_interrupt_graph(),
                                              portable_history_config(provider, checkpoints, true));

        RunConfig run;
        run.thread_id = "thread-" + std::to_string(idx);
        run.input     = {{"messages", json::array({{{"role", "user"}, {"content", "hi"}}})}};
        run.usage     = std::make_shared<neograph::UsageAccumulator>();

        EXPECT_THROW((void)engine->run(run), std::exception);
        if (const auto saved = checkpoints->load_latest(run.thread_id)) {
            EXPECT_FALSE(saved->channel_values.contains("provider_histories"));
            EXPECT_FALSE(saved->channel_values.contains("provider_outcomes"));
        }
    }
}

TEST(SqliteCheckpointPortableHistory, OptInStillRefusesManagedBudgetWithoutArchive) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-portable-budget-");
    const auto db_path    = dir.file("checkpoint.sqlite");
    const auto descriptor = neograph::test::descriptor("openai.chat");
    const auto msg        = genuine_portable_chat_message(descriptor);

    auto outcome  = neograph::test::success(std::vector<sp::Message>{msg});
    auto provider = std::make_shared<neograph::test::LocalProvider>(
        [outcome](neograph::ProviderRequest, const neograph::PreparedProviderRequest&,
                  const neograph::test::LocalProvider::EventCallback&)
            -> asio::awaitable<sp::runtime::Result> { co_return outcome; },
        "portable-budget", neograph::test::make_client(descriptor));
    auto checkpoints = std::make_shared<SqliteCheckpointStore>(db_path);
    auto engine      = GraphEngine::build(portable_history_interrupt_graph(),
                                          portable_history_config(provider, checkpoints, true));

    RunConfig run;
    run.thread_id          = "portable-budget-thread";
    run.model_token_budget = 1000;
    run.usage              = nullptr;
    run.input              = {{"messages", json::array({{{"role", "user"}, {"content", "hi"}}})}};

    EXPECT_THROW((void)engine->run(run), std::invalid_argument);
}

// ── The SQLite library a store opens on ────────────────────────────────────

namespace {

// Makes the stores opened in its scope see `version` as the loaded SQLite library.
class SeenLibraryVersion {
public:
    explicit SeenLibraryVersion(int version) {
        test_access::SqliteCheckpointStoreTestAccess::set_library_version_seen(version);
    }
    ~SeenLibraryVersion() { test_access::SqliteCheckpointStoreTestAccess::set_library_version_seen(0); }
    SeenLibraryVersion(const SeenLibraryVersion&)            = delete;
    SeenLibraryVersion& operator=(const SeenLibraryVersion&) = delete;
};

}  // namespace

TEST(SqliteCheckpointLibraryVersion, ALoadedLibraryOlderThanTheFloorIsRefusedWithBothNumbersAndNothingIsOpened) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-library-old-");
    const auto path     = dir.file("old.sqlite");
    const int  required = SqliteCheckpointStore::required_library_version();
    ASSERT_GT(required, 0);
    {
        SeenLibraryVersion older(required - 1);
        try {
            SqliteCheckpointStore store(path);
            ADD_FAILURE() << "a store opened on a library older than the floor";
        } catch (const SqliteLibraryTooOld& error) {
            EXPECT_EQ(error.loaded_version(), required - 1);
            EXPECT_EQ(error.required_version(), required);
        }
        // Every constructor reaches the check, the one with a commit queue too.
        SqliteCheckpointStore::CommitQueueOptions caps;
        caps.max_batch_members = 1;
        caps.max_batch_bytes   = 1;
        EXPECT_THROW(SqliteCheckpointStore(path, std::chrono::seconds(5), {}, {}, caps), SqliteLibraryTooOld);
    }
    EXPECT_FALSE(std::filesystem::exists(path)) << "the refused store created its database";
}

TEST(SqliteCheckpointLibraryVersion, AStoreOpensOnALibraryAtExactlyTheFloorAndOnTheLoadedOne) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-library-floor-");
    {
        SeenLibraryVersion at_floor(SqliteCheckpointStore::required_library_version());
        SqliteCheckpointStore store(dir.file("floor.sqlite"));
        EXPECT_EQ(store.blob_count(), 0u);
    }
    EXPECT_GE(sqlite3_libversion_number(), SqliteCheckpointStore::required_library_version())
        << "the library this test links is older than the floor the build checked";
    EXPECT_EQ(SqliteCheckpointStore::loaded_library_version(), sqlite3_libversion_number());
    EXPECT_GE(SqliteCheckpointStore::loaded_library_version(), SqliteCheckpointStore::required_library_version());
    SqliteCheckpointStore loaded(dir.file("loaded.sqlite"));
    EXPECT_EQ(loaded.blob_count(), 0u);
}

// ── Prepared statement caching ([8.O-C5]) ──────────────────────────────────

namespace {

class CheckpointCompileCounter {
public:
    explicit CheckpointCompileCounter(sqlite3* db) : db_(db) {
        sqlite3_set_authorizer(db_, &CheckpointCompileCounter::on_compile, this);
    }
    ~CheckpointCompileCounter() { sqlite3_set_authorizer(db_, nullptr, nullptr); }
    CheckpointCompileCounter(const CheckpointCompileCounter&)            = delete;
    CheckpointCompileCounter& operator=(const CheckpointCompileCounter&) = delete;

    [[nodiscard]] std::uint64_t calls() const noexcept { return calls_; }

private:
    static int on_compile(void* self, int, const char*, const char*, const char*, const char*) {
        auto* counter = static_cast<CheckpointCompileCounter*>(self);
        ++counter->calls_;
        return SQLITE_OK;
    }

    sqlite3*      db_    = nullptr;
    std::uint64_t calls_ = 0;
};

}  // namespace

TEST(SqliteCheckpointStatementCacheTest, SteadyStateOperationsCompileZeroStatementsAfterWarmup) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-cp-stmt-cache-");
    auto store = std::make_unique<SqliteCheckpointStore>(dir.file("checkpoint.sqlite"));
    CheckpointCompileCounter counter(test_access::SqliteCheckpointStoreTestAccess::connection(*store));

    const auto run_cycle = [&](const std::string& thread_id, int base_step) {
        const auto cp0 = make_state_cp(thread_id, base_step, {{"x", {base_step + 1, 1}}, {"y", {"alpha", 1}}});
        store->save(cp0);
        auto cp1      = make_state_cp(thread_id, base_step + 1, {{"x", {base_step + 2, 2}}, {"y", {"alpha", 1}}});
        cp1.parent_id = cp0.id;
        store->save(cp1);
        auto cp1_variant =
            make_state_cp(thread_id, base_step + 1, {{"x", {base_step + 999, 2}}, {"y", {"alpha", 1}}});
        cp1_variant.parent_id = cp0.id;
        store->save(cp1_variant);

        ASSERT_TRUE(store->load_latest(thread_id).has_value());
        ASSERT_TRUE(store->load_by_id(cp0.id).has_value());
        ASSERT_TRUE(store->load_by_id(cp1_variant.id).has_value());
        EXPECT_EQ(store->list(thread_id, 10).size(), 3u);

        PendingWrite pw;
        pw.task_id   = "task-" + std::to_string(base_step);
        pw.task_path = "path";
        pw.node_name = "node";
        pw.writes    = json::array({{{"channel", "x"}, {"value", 9}}});
        pw.step      = base_step + 1;
        store->put_writes(thread_id, cp1.id, pw);
        EXPECT_EQ(store->get_writes(thread_id, cp1.id).size(), 1u);

        auto cp2      = make_state_cp(thread_id, base_step + 2, {{"x", {base_step + 3, 3}}, {"y", {"beta", 2}}});
        cp2.parent_id = cp1.id;
        store->commit_step(cp2, {}, cp1.id);
        EXPECT_TRUE(store->get_writes(thread_id, cp1.id).empty());
        store->clear_writes(thread_id, cp1.id);

        EXPECT_GT(store->blob_count(), 0u);
        EXPECT_EQ(store->load_fence("scope-a", thread_id), 0u);
        store->delete_thread(thread_id);
        EXPECT_FALSE(store->load_latest(thread_id).has_value());
    };

    run_cycle("warmup-thread", 0);
    EXPECT_GT(test_access::SqliteCheckpointStoreTestAccess::statement_prepare_count(*store), 0u);
    const auto compiles_after_warmup = counter.calls();
    test_access::SqliteCheckpointStoreTestAccess::reset_statement_prepare_count(*store);

    run_cycle("steady-thread", 10);
    EXPECT_EQ(counter.calls() - compiles_after_warmup, 0u)
        << "Steady-state SqliteCheckpointStore operations prepared uncached SQL statements";
    EXPECT_EQ(test_access::SqliteCheckpointStoreTestAccess::statement_prepare_count(*store), 0u);
}

TEST(SqliteCheckpointStatementCacheTest, DropSchemaClearsCacheAndRePreparesCleanly) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-cp-drop-cache-");
    auto store = std::make_unique<SqliteCheckpointStore>(dir.file("checkpoint.sqlite"));
    CheckpointCompileCounter counter(test_access::SqliteCheckpointStoreTestAccess::connection(*store));

    const auto run_basic = [&](const std::string& thread_id, int step) {
        const auto cp0 = make_state_cp(thread_id, step, {{"x", {step + 1, 1}}});
        store->save(cp0);
        ASSERT_TRUE(store->load_latest(thread_id).has_value());
        EXPECT_EQ(store->list(thread_id, 5).size(), 1u);
        PendingWrite pw;
        pw.task_id   = "task-" + std::to_string(step);
        pw.task_path = "path";
        pw.node_name = "node";
        pw.writes    = json::array({{{"channel", "x"}, {"value", 2}}});
        pw.step      = step;
        store->put_writes(thread_id, cp0.id, pw);
        EXPECT_EQ(store->get_writes(thread_id, cp0.id).size(), 1u);
        auto cp1      = make_state_cp(thread_id, step + 1, {{"x", {step + 2, 2}}});
        cp1.parent_id = cp0.id;
        store->commit_step(cp1, {}, cp0.id);
        EXPECT_GT(store->blob_count(), 0u);
    };

    run_basic("warm-before-drop", 0);
    const auto c_warm_before = counter.calls();
    test_access::SqliteCheckpointStoreTestAccess::reset_statement_prepare_count(*store);
    run_basic("steady-before-drop", 10);
    EXPECT_EQ(counter.calls() - c_warm_before, 0u);
    EXPECT_EQ(test_access::SqliteCheckpointStoreTestAccess::statement_prepare_count(*store), 0u);

    store->drop_schema();
    EXPECT_FALSE(store->load_latest("warm-before-drop").has_value());

    const auto c_before_rewarm = counter.calls();
    test_access::SqliteCheckpointStoreTestAccess::reset_statement_prepare_count(*store);
    run_basic("warm-after-drop", 20);
    EXPECT_GT(counter.calls() - c_before_rewarm, 0u);
    EXPECT_GT(test_access::SqliteCheckpointStoreTestAccess::statement_prepare_count(*store), 0u);

    const auto c_after_rewarm = counter.calls();
    test_access::SqliteCheckpointStoreTestAccess::reset_statement_prepare_count(*store);
    run_basic("steady-after-drop", 30);
    EXPECT_EQ(counter.calls() - c_after_rewarm, 0u);
    EXPECT_EQ(test_access::SqliteCheckpointStoreTestAccess::statement_prepare_count(*store), 0u);
}

TEST(SqliteCheckpointStatementCacheTest, FailedStatementResetsAndReusesCachedSlotCleanly) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-cp-err-cache-");
    auto store = std::make_unique<SqliteCheckpointStore>(dir.file("checkpoint.sqlite"));
    sqlite3* db = test_access::SqliteCheckpointStoreTestAccess::connection(*store);
    CheckpointCompileCounter counter(db);

    const auto cp0 = make_state_cp("t-err", 0, {{"x", {1, 1}}});
    store->save(cp0);
    PendingWrite pw;
    pw.task_id   = "t0";
    pw.task_path = "p";
    pw.node_name = "n";
    pw.writes    = json::array({{{"channel", "x"}, {"value", 1}}});
    pw.step      = 0;
    store->put_writes("t-err", cp0.id, pw);
    auto cp1      = make_state_cp("t-err", 1, {{"x", {2, 2}}});
    cp1.parent_id = cp0.id;
    store->commit_step(cp1, {}, cp0.id);
    ASSERT_TRUE(store->load_latest("t-err").has_value());

    const auto c_after_warm = counter.calls();
    test_access::SqliteCheckpointStoreTestAccess::reset_statement_prepare_count(*store);
    {
        const auto cp2 = make_state_cp("t-err", 2, {{"x", {3, 3}}});
        store->save(cp2);
        EXPECT_EQ(counter.calls() - c_after_warm, 0u);
    }

    // Force mid-transaction failure after InsertBlob succeeds without changing schema or flags, then clear fault.
    const auto stmt_limit = test_access::SqliteCheckpointStoreTestAccess::executed_write_statements(*store) + 1;
    test_access::SqliteCheckpointStoreTestAccess::stop_after_write_statements(*store, stmt_limit);
    const auto cp_fail = make_state_cp("t-err", 3, {{"x", {4, 4}}});
    EXPECT_THROW(store->save(cp_fail), std::runtime_error);
    test_access::SqliteCheckpointStoreTestAccess::clear_fault(*store);

    const auto c_before_retry = counter.calls();
    test_access::SqliteCheckpointStoreTestAccess::reset_statement_prepare_count(*store);
    {
        auto cp_ok      = make_state_cp("t-err", 4, {{"x", {5, 5}}});
        cp_ok.parent_id = cp1.id;
        store->save(cp_ok);
        PendingWrite pw2 = pw;
        pw2.task_id      = "t1";
        store->put_writes("t-err", cp_ok.id, pw2);
        auto loaded = store->load_latest("t-err");
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(loaded->id, cp_ok.id);
        EXPECT_EQ(counter.calls() - c_before_retry, 0u);
    }
    EXPECT_EQ(test_access::SqliteCheckpointStoreTestAccess::statement_prepare_count(*store), 0u);
}

namespace {

class DeltaSqliteStepNode final : public GraphNode {
public:
    explicit DeltaSqliteStepNode(std::string name) : name_(std::move(name)) {}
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

void register_delta_sqlite_node() {
    static const bool registered = [] {
        NodeFactory::instance().register_type(
            "delta_sqlite_test.inc",
            [](const std::string& name, const json&, const NodeContext&) {
                return std::make_unique<DeltaSqliteStepNode>(name);
            },
            json{{"type", "object"}});
        return true;
    }();
    (void)registered;
}

json make_sqlite_forty_channel_graph_def() {
    json channels = json::object();
    for (int i = 0; i < 40; ++i) {
        channels["c" + std::to_string(i)] = json{
            {"reducer", "overwrite"},
            {"initial", json{{"idx", i}, {"arr", json::array({i, i + 1})}, {"tag", "steady"}}}};
    }
    channels["counter"]  = json{{"reducer", "overwrite"}, {"initial", 0}};
    channels["bump_tag"] = json{{"reducer", "overwrite"}, {"initial", ""}};
    return json{
        {"name", "delta_sqlite_40"},
        {"channels", std::move(channels)},
        {"nodes", json{{"bump", json{{"type", "delta_sqlite_test.inc"}}}}},
        {"edges", json::array({json{{"from", "__start__"}, {"to", "bump"}},
                               json{{"from", "bump"}, {"to", "__end__"}}})}};
}

}  // namespace

TEST(SqliteCheckpointDeltaTest, DirectAndQueuedFortyUnchangedChannelsExecuteConstantWriteStatements) {
    register_delta_sqlite_node();
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-delta-40-");
    const json def = make_sqlite_forty_channel_graph_def();

    auto run_turns = [&](const std::shared_ptr<SqliteCheckpointStore>& store,
                         const std::string& tid,
                         std::vector<std::uint64_t>& write_deltas) {
        EngineConfig config;
        config.checkpoint_store = store;
        config.stderr_notices   = false;
        config.worker_count     = 1;
        auto engine = GraphEngine::build(def, config);
        for (const char* tag : {"t1", "t2", "t3"}) {
            const auto before =
                test_access::SqliteCheckpointStoreTestAccess::executed_write_statements(*store);
            RunConfig run;
            run.thread_id        = tid;
            run.resume_if_exists = true;
            run.input            = json{{"bump_tag", tag}};
            ASSERT_EQ(engine->run(run).status(), RunStatus::Completed);
            const auto after =
                test_access::SqliteCheckpointStoreTestAccess::executed_write_statements(*store);
            write_deltas.push_back(after - before);
        }
        const auto latest = store->load_latest(tid);
        ASSERT_TRUE(latest.has_value());
        const auto& chs = latest->channel_values.at("channels");
        EXPECT_EQ(chs.at("counter").at("value").get<int>(), 3);
        EXPECT_EQ(chs.at("bump_tag").at("value"), json("t3"));
        for (int i = 0; i < 40; ++i) {
            EXPECT_EQ(chs.at("c" + std::to_string(i)).at("value"),
                      json({{"idx", i}, {"arr", json::array({i, i + 1})}, {"tag", "steady"}}));
        }
    };

    {
        auto direct_store = std::make_shared<SqliteCheckpointStore>(
            dir.file("direct.sqlite"), SqliteCheckpointStore::CommitQueueOptions::off());
        std::vector<std::uint64_t> direct_writes;
        run_turns(direct_store, "direct-40", direct_writes);
        ASSERT_EQ(direct_writes.size(), 3u);
        EXPECT_GT(direct_writes[0], 40u);
        EXPECT_LE(direct_writes[1], 10u);
        EXPECT_LE(direct_writes[2], 10u);
    }

    {
        SqliteCheckpointStore::CommitQueueOptions caps;
        caps.max_batch_members = 64;
        caps.max_batch_bytes   = 1U << 20;
        auto queued_store = std::make_shared<SqliteCheckpointStore>(
            dir.file("queued.sqlite"), std::chrono::seconds(5),
            SqliteCheckpointStore::WriteGuard{}, SqliteCheckpointStore::RaiseGuard{}, caps);
        std::vector<std::uint64_t> queued_writes;
        run_turns(queued_store, "queued-40", queued_writes);
        ASSERT_EQ(queued_writes.size(), 3u);
        EXPECT_GT(queued_writes[0], 40u);
        EXPECT_LE(queued_writes[1], 10u);
        EXPECT_LE(queued_writes[2], 10u);
    }
}

TEST(SqliteCheckpointDeltaTest, SteadyStateDeltaRunCompilesZeroStatements) {
    register_delta_sqlite_node();
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-delta-0compile-");
    auto store = std::make_shared<SqliteCheckpointStore>(
        dir.file("zero-compile.sqlite"), SqliteCheckpointStore::CommitQueueOptions::off());

    EngineConfig config;
    config.checkpoint_store = store;
    config.stderr_notices   = false;
    config.worker_count     = 1;
    auto engine = GraphEngine::build(make_sqlite_forty_channel_graph_def(), config);

    for (const char* tag : {"t1", "t2"}) {
        RunConfig run;
        run.thread_id        = "zero-compile-40";
        run.resume_if_exists = true;
        run.input            = json{{"bump_tag", tag}};
        ASSERT_EQ(engine->run(run).status(), RunStatus::Completed);
    }

    test_access::SqliteCheckpointStoreTestAccess::reset_statement_prepare_count(*store);
    for (const char* tag : {"t3", "t4"}) {
        RunConfig run;
        run.thread_id        = "zero-compile-40";
        run.resume_if_exists = true;
        run.input            = json{{"bump_tag", tag}};
        ASSERT_EQ(engine->run(run).status(), RunStatus::Completed);
    }
    EXPECT_EQ(test_access::SqliteCheckpointStoreTestAccess::statement_prepare_count(*store), 0u);
}

TEST(SqliteCheckpointDeltaTest, ExternalConnectionModificationTriggersPragmaDataVersionFallback) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-delta-ext-");
    const std::string db_path = dir.file("ext.sqlite");
    const json orig_c0 = json{{"idx", 0}, {"arr", json::array({0, 1})}, {"tag", "steady"}};

    auto store = std::make_shared<SqliteCheckpointStore>(
        db_path, SqliteCheckpointStore::CommitQueueOptions::off());
    const std::string tid = "ext-t";
    CheckpointCoordinator coord(store, tid);
    auto overwrite_fn = ReducerRegistry::instance().get("overwrite");

    GraphState state;
    state.init_channel("c0", ReducerType::OVERWRITE, overwrite_fn, orig_c0);
    state.init_channel("bump_tag", ReducerType::OVERWRITE, overwrite_fn, json("t1"));
    const std::string cp0_id =
        coord.save_super_step(state, "n0", {"n1"}, CheckpointPhase::Completed, 0, "", {});
    ASSERT_FALSE(cp0_id.empty());

    // Modify stored blob on an independent SQLite connection so store's PRAGMA data_version increments.
    {
        sqlite3* ext = nullptr;
        ASSERT_EQ(sqlite3_open(db_path.c_str(), &ext), SQLITE_OK);
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> guard(ext, &sqlite3_close);
        ASSERT_EQ(sqlite3_busy_timeout(ext, 5000), SQLITE_OK);
        char* err = nullptr;
        const int rc = sqlite3_exec(
            ext,
            "BEGIN IMMEDIATE;"
            "UPDATE neograph_checkpoint_blobs "
            "   SET blob_data = '\"external-tamper\"' "
            " WHERE thread_id = 'ext-t' AND channel = 'c0';"
            "COMMIT;",
            nullptr, nullptr, &err);
        const std::string err_msg = err ? err : "";
        if (err) sqlite3_free(err);
        ASSERT_EQ(rc, SQLITE_OK) << err_msg;
    }

    // In-memory state still holds orig_c0 unchanged: PRAGMA data_version mismatch must disable
    // trusted lineage skip, compare/detect the external change, and preserve orig_c0 via variant.
    state.write("bump_tag", json("t2"));
    const std::string cp1_id =
        coord.save_super_step(state, "n1", {"n2"}, CheckpointPhase::Completed, 1, cp0_id, {});
    ASSERT_FALSE(cp1_id.empty());

    // Following step inherits the refreshed data_version and variant digest cleanly.
    state.write("bump_tag", json("t3"));
    const std::string cp2_id =
        coord.save_super_step(state, "n2", {"__end__"}, CheckpointPhase::Completed, 2, cp1_id, {});
    ASSERT_FALSE(cp2_id.empty());

    const auto latest = store->load_latest(tid);
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, cp2_id);
    const auto& chs = latest->channel_values.at("channels");
    EXPECT_EQ(chs.at("c0").at("value"), orig_c0);
    EXPECT_EQ(chs.at("bump_tag").at("value"), json("t3"));
}

namespace {

std::mutex& delta_tamper_hook_mutex() {
    static std::mutex m;
    return m;
}

std::function<void()>& delta_tamper_hook_fn() {
    static std::function<void()> fn;
    return fn;
}

class DeltaSqliteHookStepNode final : public GraphNode {
public:
    explicit DeltaSqliteHookStepNode(std::string name) : name_(std::move(name)) {}
    asio::awaitable<NodeOutput> run(NodeInput in) override {
        std::function<void()> hook;
        {
            std::lock_guard lock(delta_tamper_hook_mutex());
            hook = delta_tamper_hook_fn();
        }
        if (hook) hook();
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

void register_delta_sqlite_hook_node() {
    static const bool registered = [] {
        NodeFactory::instance().register_type(
            "delta_sqlite_test.inc_hook",
            [](const std::string& name, const json&, const NodeContext&) {
                return std::make_unique<DeltaSqliteHookStepNode>(name);
            },
            json{{"type", "object"}});
        return true;
    }();
    (void)registered;
}

}  // namespace

TEST(SqliteCheckpointDeltaTest,
     ExternalConnectionModificationTriggersPragmaDataVersionFallbackWithCommitQueue) {
    register_delta_sqlite_hook_node();
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-delta-ext-cq-");
    const std::string db_path = dir.file("ext-cq.sqlite");
    const std::string tid     = "ext-cq-t";
    const json orig_c0        = json{{"idx", 0}, {"arr", json::array({0, 1})}, {"tag", "steady"}};

    json def = make_sqlite_forty_channel_graph_def();
    def["name"] = "delta_sqlite_40_hook";
    def["nodes"]["bump"]["type"] = "delta_sqlite_test.inc_hook";

    SqliteCheckpointStore::CommitQueueOptions caps;
    caps.max_batch_members = 64;
    caps.max_batch_bytes   = 1U << 20;

    // Turn 1 populates WAL checkpoint history on disk.
    {
        auto store1 = std::make_shared<SqliteCheckpointStore>(
            db_path, std::chrono::seconds(5),
            SqliteCheckpointStore::WriteGuard{}, SqliteCheckpointStore::RaiseGuard{}, caps);
        EngineConfig cfg1;
        cfg1.checkpoint_store = store1;
        cfg1.stderr_notices   = false;
        cfg1.worker_count     = 1;
        auto engine1 = GraphEngine::build(def, cfg1);

        RunConfig run1;
        run1.thread_id        = tid;
        run1.resume_if_exists = true;
        run1.input            = json{{"bump_tag", "t1"}};
        ASSERT_EQ(engine1->run(run1).status(), RunStatus::Completed);
    }

    // Resume on a fresh CommitQueue-enabled store: load_latest_with_token caches data_version,
    // then during the resumed step an independent WAL connection modifies c0 before CommitQueue
    // commits the resumed step delta.
    auto store2 = std::make_shared<SqliteCheckpointStore>(
        db_path, std::chrono::seconds(5),
        SqliteCheckpointStore::WriteGuard{}, SqliteCheckpointStore::RaiseGuard{}, caps);
    EngineConfig cfg2;
    cfg2.checkpoint_store = store2;
    cfg2.stderr_notices   = false;
    cfg2.worker_count     = 1;
    auto engine2 = GraphEngine::build(def, cfg2);

    std::atomic<int> tampered{0};
    struct HookReset {
        ~HookReset() {
            std::lock_guard lock(delta_tamper_hook_mutex());
            delta_tamper_hook_fn() = nullptr;
        }
    } hook_reset;
    {
        std::lock_guard lock(delta_tamper_hook_mutex());
        delta_tamper_hook_fn() = [&] {
            if (tampered.exchange(1, std::memory_order_acq_rel) != 0) return;
            sqlite3* ext = nullptr;
            ASSERT_EQ(sqlite3_open(db_path.c_str(), &ext), SQLITE_OK);
            std::unique_ptr<sqlite3, decltype(&sqlite3_close)> guard(ext, &sqlite3_close);
            ASSERT_EQ(sqlite3_busy_timeout(ext, 5000), SQLITE_OK);
            char* err = nullptr;
            const int rc = sqlite3_exec(
                ext,
                "BEGIN IMMEDIATE;"
                "UPDATE neograph_checkpoint_blobs "
                "   SET blob_data = '\"external-tamper\"' "
                " WHERE thread_id = 'ext-cq-t' AND channel = 'c0';"
                "COMMIT;",
                nullptr, nullptr, &err);
            const std::string err_msg = err ? err : "";
            if (err) sqlite3_free(err);
            ASSERT_EQ(rc, SQLITE_OK) << err_msg;
        };
    }

    RunConfig run2;
    run2.thread_id        = tid;
    run2.resume_if_exists = true;
    run2.input            = json{{"bump_tag", "t2"}};
    ASSERT_EQ(engine2->run(run2).status(), RunStatus::Completed);
    EXPECT_EQ(tampered.load(std::memory_order_acquire), 1);

    // Steady-state Turn 3 inherits the refreshed data_version and variant digest cleanly.
    const auto writes_before =
        test_access::SqliteCheckpointStoreTestAccess::executed_write_statements(*store2);
    RunConfig run3;
    run3.thread_id        = tid;
    run3.resume_if_exists = true;
    run3.input            = json{{"bump_tag", "t3"}};
    ASSERT_EQ(engine2->run(run3).status(), RunStatus::Completed);
    const auto writes_delta =
        test_access::SqliteCheckpointStoreTestAccess::executed_write_statements(*store2) -
        writes_before;
    EXPECT_LE(writes_delta, 10u);

    const auto latest = store2->load_latest(tid);
    ASSERT_TRUE(latest.has_value());
    const auto& chs = latest->channel_values.at("channels");
    EXPECT_EQ(chs.at("counter").at("value").get<int>(), 3);
    EXPECT_EQ(chs.at("bump_tag").at("value"), json("t3"));
    EXPECT_EQ(chs.at("c0").at("value"), orig_c0);
    for (int i = 1; i < 40; ++i) {
        EXPECT_EQ(chs.at("c" + std::to_string(i)).at("value"),
                  json({{"idx", i}, {"arr", json::array({i, i + 1})}, {"tag", "steady"}}));
    }
}

TEST(SqliteCheckpointDeltaTest, CommitQueueRefusalDoesNotPolluteLineageCache) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-delta-cq-refusal-");
    std::atomic<bool> refuse{false};
    SqliteCheckpointStore::CommitQueueOptions caps;
    caps.max_batch_members = 64;
    caps.max_batch_bytes   = 1U << 20;
    auto store = std::make_shared<SqliteCheckpointStore>(
        dir.file("cq-refusal.sqlite"), std::chrono::seconds(5),
        [&](sqlite3*, const std::string& thread_id) {
            if (refuse.load(std::memory_order_acquire) && thread_id == "t-cq-refusal") {
                throw std::runtime_error("injected commit-queue refusal");
            }
        },
        SqliteCheckpointStore::RaiseGuard{}, caps);

    auto cp0 = make_state_cp("t-cq-refusal", 0, {{"c0", {json("orig-0"), 1}}, {"c1", {json("v0"), 1}}});
    const auto tok0 = neograph::async::run_sync(
        detail::CheckpointDeltaAccess::commit_step_with_delta_async(
            store, cp0, nullptr, "", nullptr));
    ASSERT_NE(tok0, 0u);

    auto cp_refused = make_state_cp("t-cq-refusal", 1, {{"c0", {json("orig-0"), 1}}, {"c1", {json("refused"), 2}}});
    cp_refused.parent_id = cp0.id;
    auto delta_to_refused = std::make_shared<detail::CheckpointSaveDelta>();
    delta_to_refused->parent_id    = cp0.id;
    delta_to_refused->parent_token = tok0;
    delta_to_refused->inherited_channels.insert("c0");

    refuse.store(true, std::memory_order_release);
    EXPECT_THROW(
        (void)neograph::async::run_sync(
            detail::CheckpointDeltaAccess::commit_step_with_delta_async(
                store, cp_refused, nullptr, "", delta_to_refused)),
        std::runtime_error);
    refuse.store(false, std::memory_order_release);

    EXPECT_FALSE(store->load_by_id(cp_refused.id).has_value());

    // Even if a caller claims parent_id = cp_refused.id with a forged token, no lineage was published
    // from the rolled-back savepoint, so full save stores exact values.
    auto delta_after = std::make_shared<detail::CheckpointSaveDelta>();
    delta_after->parent_id    = cp_refused.id;
    delta_after->parent_token = tok0;
    delta_after->inherited_channels.insert("c1");
    auto cp_ok = make_state_cp("t-cq-refusal", 2, {{"c0", {json("after-refusal-0"), 1}}, {"c1", {json("kept-c1"), 2}}});
    cp_ok.parent_id = cp_refused.id;
    const auto tok_ok = neograph::async::run_sync(
        detail::CheckpointDeltaAccess::commit_step_with_delta_async(
            store, cp_ok, nullptr, "", delta_after));
    EXPECT_NE(tok_ok, 0u);

    const auto loaded = store->load_latest("t-cq-refusal");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->channel_values.at("channels").at("c0").at("value"), json("after-refusal-0"));
    EXPECT_EQ(loaded->channel_values.at("channels").at("c1").at("value"), json("kept-c1"));
}

TEST(SqliteCheckpointDeltaTest, DirectSaveOverwriteEvictsStaleParentLineage) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-delta-evict-");
    auto store = std::make_shared<SqliteCheckpointStore>(
        dir.file("evict.sqlite"), SqliteCheckpointStore::CommitQueueOptions::off());

    const auto cp1 = make_state_cp("t-evict", 0, {{"c0", {json("orig"), 1}}, {"counter", {json(1), 1}}});
    const auto tok1 = detail::CheckpointDeltaAccess::save_with_delta(*store, cp1, nullptr);
    ASSERT_NE(tok1, 0u);

    // Direct save overwrites cp1.id with the SAME version=1 but DIFFERENT value (#604).
    auto direct_overwrite = make_state_cp(
        "t-evict", 0, {{"c0", {json("direct-overwrite"), 1}}, {"counter", {json(1), 1}}});
    direct_overwrite.id = cp1.id;
    store->save(direct_overwrite);

    // Claiming cp1 as inherited parent using pre-overwrite tok1 must NOT skip c0 ("direct-overwrite").
    detail::CheckpointSaveDelta stale_delta;
    stale_delta.parent_id    = cp1.id;
    stale_delta.parent_token = tok1;
    stale_delta.inherited_channels.insert("c0");

    auto cp2 = make_state_cp("t-evict", 1, {{"c0", {json("orig"), 1}}, {"counter", {json(2), 2}}});
    cp2.parent_id = cp1.id;
    const auto tok2 = detail::CheckpointDeltaAccess::commit_step_with_delta(
        *store, cp2, nullptr, "", &stale_delta);
    EXPECT_NE(tok2, 0u);

    const auto loaded = store->load_latest("t-evict");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->channel_values.at("channels").at("c0").at("value"), json("orig"));
    EXPECT_EQ(loaded->channel_values.at("channels").at("counter").at("value").get<int>(), 2);
}

TEST(SqliteCheckpointDeltaTest, FencedAndManagedBudgetDeltaRunOnSqlite) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-delta-fenced-mb-");
    auto backend = std::make_shared<SqliteCheckpointStore>(
        dir.file("fenced-mb.sqlite"), SqliteCheckpointStore::CommitQueueOptions::off());
    const std::string owner  = "sq-mb-owner";
    const std::string run_id = "sq-mb-run";
    auto fenced = std::make_shared<FencedCheckpointStore>(backend, owner, run_id, std::uint64_t{2});

    ManagedBudgetLeaseScope mb_scope;
    mb_scope.owner_scope      = owner;
    mb_scope.thread_id        = "sq-mb-thread";
    mb_scope.graph_identity   = "sq-mb-graph";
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

    chs["step_val"] = {json(2), 2};
    Checkpoint cp1 = make_state_cp(mb_scope.thread_id, 1, chs);
    cp1.parent_id = cp0.id;
    cp1.channel_values["provider_managed_budget"] = json{{"data", authority_data}};

    detail::CheckpointSaveDelta delta;
    delta.parent_id    = cp0.id;
    delta.parent_token = tok0;
    for (int i = 0; i < 20; ++i) delta.inherited_channels.insert("k" + std::to_string(i));

    const auto writes_before =
        test_access::SqliteCheckpointStoreTestAccess::executed_write_statements(*backend);
    const auto tok1 = detail::CheckpointDeltaAccess::publish_managed_budget_with_delta(
        *fenced, lease, cp1, &delta);
    const auto writes_delta =
        test_access::SqliteCheckpointStoreTestAccess::executed_write_statements(*backend) -
        writes_before;

    EXPECT_NE(tok1, 0u);
    EXPECT_LE(writes_delta, 10u);

    const auto latest = fenced->load_latest(mb_scope.thread_id);
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, cp1.id);
    EXPECT_EQ(latest->channel_values.at("channels").at("step_val").at("value").get<int>(), 2);
    for (int i = 0; i < 20; ++i) {
        EXPECT_EQ(latest->channel_values.at("channels").at("k" + std::to_string(i)).at("value"),
                  json({{"k", i}, {"v", "unchanged"}}));
    }
}

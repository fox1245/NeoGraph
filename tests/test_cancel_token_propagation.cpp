// v0.3.1: verify CancelToken propagates into
// every fan-out worker (run_parallel_async + run_sends_async).
//
// Historical v0.3.0 path wired the token through GraphState →
// PyGraphNode::execute_full_async
// for the single-node path. Static parallel fan-out shares the parent
// state by reference so it inherits the token automatically. Send-driven
// dynamic fan-out, however, builds an *isolated* GraphState per worker
// from a serialize/restore round-trip — and serialize() does not include
// the per-run cancel token. These tests pin both paths down and catch
// the regression where the multi-Send isolated state silently dropped
// the token (the gap that closed in this same patch).

#include <gtest/gtest.h>
#include <neograph/neograph.h>
#include <neograph/graph/cancel.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <memory>
#include <string>
#include <thread>

#include <asio/associated_cancellation_slot.hpp>
#include <asio/associated_executor.hpp>
#include <asio/async_result.hpp>
#include <asio/cancellation_type.hpp>
#include <asio/error.hpp>
#include <asio/post.hpp>
#include <asio/use_awaitable.hpp>

using namespace neograph;
using namespace neograph::graph;

namespace {

// Records the cancel-token pointer it observed on `state` and writes
// the node name into a "saw_token" channel so we can assert post-run
// that every fan-out branch saw the same operation child.
class CancelObserverNode : public GraphNode {
public:
    explicit CancelObserverNode(std::string n,
                                 std::atomic<int>* observed_count,
                                 std::atomic<CancelToken*>* operation,
                                 CancelToken* parent)
        : n_(std::move(n)), count_(observed_count), operation_(operation),
          parent_(parent) {}

    asio::awaitable<NodeOutput> run(NodeInput in) override {
        auto* token = in.ctx.cancel_token.get();
        CancelToken* unset = nullptr;
        operation_->compare_exchange_strong(unset, token);
        if (token && token != parent_ && token == operation_->load()) {
            count_->fetch_add(1, std::memory_order_relaxed);
        }
        // Emit a small write so the engine has something to commit.
        NodeOutput out;
        out.writes.push_back(ChannelWrite{"saw_token", json::array({n_})});
        co_return out;
    }

    std::string get_name() const override { return n_; }

private:
    std::string n_;
    std::atomic<int>* count_;
    std::atomic<CancelToken*>* operation_;
    CancelToken* parent_;
};

// Send-fan-out source that emits N Sends pointing at a worker target.
class SendFanOutNode : public GraphNode {
public:
    explicit SendFanOutNode(std::string n, std::string target, int width)
        : n_(std::move(n)), target_(std::move(target)), width_(width) {}

    asio::awaitable<NodeOutput> run(NodeInput) override {
        NodeOutput out;
        for (int i = 0; i < width_; ++i) {
            json input;
            input["i"] = i;
            out.sends.push_back(Send{target_, input});
        }
        co_return out;
    }

    std::string get_name() const override { return n_; }

private:
    std::string n_, target_;
    int width_;
};

// State + counter pair needed by the factory closures.
struct TestFixture {
    std::atomic<int> observed_count{0};
    std::atomic<CancelToken*> operation_token{nullptr};
    std::shared_ptr<CancelToken> token;
};

// Fresh-per-test factory registration — node types use a unique
// suffix so two TEST cases don't reuse the previous test's counter.
void register_observer_factory(const std::string& type_name,
                               TestFixture* fix) {
    NodeFactory::instance().register_type(type_name,
        [fix](const std::string& name, const json&, const NodeContext&)
            -> std::unique_ptr<GraphNode> {
            return std::make_unique<CancelObserverNode>(
                name, &fix->observed_count, &fix->operation_token,
                fix->token.get());
        });
}

void register_fanout_factory(const std::string& type_name,
                             const std::string& target,
                             int width) {
    NodeFactory::instance().register_type(type_name,
        [target, width](const std::string& name, const json&,
                        const NodeContext&) -> std::unique_ptr<GraphNode> {
            return std::make_unique<SendFanOutNode>(name, target, width);
        });
}

} // namespace

// =========================================================================
// Static parallel fan-out: a → {b, c, d} via plain edges. All three
// workers share one operation child by reference. The caller's parent
// remains a fan-out handle and is never bound directly to this run.
// =========================================================================
TEST(CancelTokenPropagation, StaticParallelFanOutSeesOperationChild) {
    TestFixture fix;
    fix.token = std::make_shared<CancelToken>();

    register_observer_factory("cobs_par_a", &fix);
    register_observer_factory("cobs_par_b", &fix);
    register_observer_factory("cobs_par_c", &fix);

    json graph = {
        {"name", "par_fan"},
        {"channels", {{"saw_token", {{"reducer", "append"}}}}},
        {"nodes", {
            {"a", {{"type", "cobs_par_a"}}},
            {"b", {{"type", "cobs_par_b"}}},
            {"c", {{"type", "cobs_par_c"}}}
        }},
        {"edges", json::array({
            {{"from", "__start__"}, {"to", "a"}},
            {{"from", "a"}, {"to", "b"}},
            {{"from", "a"}, {"to", "c"}},
            {{"from", "b"}, {"to", "__end__"}},
            {{"from", "c"}, {"to", "__end__"}}
        })}
    };

    auto engine = GraphEngine::compile(graph, NodeContext{});
    RunConfig cfg;
    cfg.thread_id = "par-fan-001";
    cfg.cancel_token = fix.token;
    auto result = engine->run(cfg);

    // a, b, c each saw the token = 3.
    EXPECT_EQ(fix.observed_count.load(), 3);
    EXPECT_NE(fix.operation_token.load(), fix.token.get());
    EXPECT_FALSE(result.interrupted);
}

// =========================================================================
// Multi-Send dynamic fan-out: dispatcher emits 4 Sends targeting a
// shared worker type. Each Send runs on an isolated GraphState built
// from serialize() + restore(); without the v0.3.1 fix, run_cancel_token
// is null in the worker's state. The observer node only increments
// when every branch sees the operation child, so a null or parent token
// leaves count below 4 and the assertion fails.
// =========================================================================
TEST(CancelTokenPropagation, MultiSendFanOutSeesOperationChild) {
    TestFixture fix;
    fix.token = std::make_shared<CancelToken>();

    register_observer_factory("cobs_send_worker", &fix);
    register_fanout_factory("cobs_send_dispatcher",
                            "worker", 4);

    json graph = {
        {"name", "send_fan"},
        {"channels", {{"saw_token", {{"reducer", "append"}}}}},
        {"nodes", {
            {"dispatcher", {{"type", "cobs_send_dispatcher"}}},
            {"worker",     {{"type", "cobs_send_worker"}}}
        }},
        {"edges", json::array({
            {{"from", "__start__"}, {"to", "dispatcher"}}
            // worker has no outgoing edge — Send target resolves to
            // implicit __end__ after one execution per Send.
        })}
    };

    auto engine = GraphEngine::compile(graph, NodeContext{});
    RunConfig cfg;
    cfg.thread_id = "send-fan-001";
    cfg.cancel_token = fix.token;
    auto result = engine->run(cfg);

    // 4 send-spawned workers all read the operation child from RunContext.
    // The dispatcher is a different node type so it does not contribute.
    EXPECT_EQ(fix.observed_count.load(), 4);
    EXPECT_NE(fix.operation_token.load(), fix.token.get());
    EXPECT_FALSE(result.interrupted);
}

// =========================================================================
// End-to-end cancel: trip the token mid-fan-out and verify that no
// extra workers run after the trip. Uses a small sleep in each worker
// so the test has time to set the cancel flag while the parallel
// group is still in flight.
//
// We don't need to assert exact thread interleaving — the contract is
// "no NEW node start_async runs after cancel is observed at a super-
// step boundary". So we record dispatch order and assert that the
// run aborts (CancelledException at the next super-step poll), not
// that all workers complete.
// =========================================================================
TEST(CancelTokenPropagation, CancelMidFanOutHaltsLoop) {
    TestFixture fix;
    fix.token = std::make_shared<CancelToken>();

    // Slow-ish observer so we can race the cancel against the loop.
    class SlowObserver : public GraphNode {
    public:
        SlowObserver(std::string n, std::atomic<int>* started,
                     std::shared_ptr<CancelToken> tok)
            : n_(std::move(n)), started_(started), tok_(std::move(tok)) {}
        asio::awaitable<NodeOutput> run(NodeInput in) override {
            started_->fetch_add(1, std::memory_order_relaxed);
            // First node: trip the cancel before returning, so the
            // engine's super-step boundary observes it before the
            // next step starts.
            if (n_ == "first") {
                tok_->cancel();
            } else {
                // Cooperative: if cancel is set, throw the same way
                // the engine does at super-step boundaries.
                if (auto* t = in.ctx.cancel_token.get()) {
                    t->throw_if_cancelled("worker " + n_);
                }
            }
            NodeOutput out;
            out.writes.push_back(ChannelWrite{"saw_token", json::array({n_})});
            co_return out;
        }
        std::string get_name() const override { return n_; }
    private:
        std::string n_;
        std::atomic<int>* started_;
        std::shared_ptr<CancelToken> tok_;
    };

    std::atomic<int> started{0};
    auto& nf = NodeFactory::instance();
    nf.register_type("cobs_first",
        [&started, tok = fix.token](const std::string& name, const json&,
                                    const NodeContext&) {
            return std::unique_ptr<GraphNode>(
                new SlowObserver(name, &started, tok));
        });
    nf.register_type("cobs_second",
        [&started, tok = fix.token](const std::string& name, const json&,
                                    const NodeContext&) {
            return std::unique_ptr<GraphNode>(
                new SlowObserver(name, &started, tok));
        });

    json graph = {
        {"name", "cancel_chain"},
        {"channels", {{"saw_token", {{"reducer", "append"}}}}},
        {"nodes", {
            {"first",  {{"type", "cobs_first"}}},
            {"second", {{"type", "cobs_second"}}}
        }},
        {"edges", json::array({
            {{"from", "__start__"}, {"to", "first"}},
            {{"from", "first"},     {"to", "second"}},
            {{"from", "second"},    {"to", "__end__"}}
        })}
    };

    auto engine = GraphEngine::compile(graph, NodeContext{});
    RunConfig cfg;
    cfg.thread_id    = "cancel-chain-001";
    cfg.cancel_token = fix.token;

    EXPECT_THROW({
        engine->run(cfg);
    }, neograph::graph::CancelledException);

    // First ran (and tripped). Second must NOT have started — the
    // super-step boundary check after first observes the cancel and
    // bails.
    EXPECT_EQ(started.load(), 1);
}

// =========================================================================
// End-to-end cancel ACROSS Send-spawned siblings.
//
// This is the test that proves the v0.3.1 multi-Send fix actually
// closes the cost-leak — not just that the token pointer reaches
// each isolated state, but that a cancel tripped from inside ONE
// Send branch is observed by SIBLING Send branches via the shared
// token, and that those siblings can cooperatively abort instead of
// running to completion.
//
// Shape:
//   dispatcher → 8 Sends to "race_worker"
//   First worker to run records started++, trips cancel, returns.
//   Every other worker checks `state.run_cancel_token()->is_cancelled()`
//   on entry; if set, throws cooperatively.
//
// Expected:
//   - CancelledException propagates out of engine->run().
//   - completed_count < 8: at least one sibling aborted instead of
//     finishing. With the v0.3.1 fix, siblings see the same cancel
//     flag the dispatcher set; without the fix (token dropped at
//     restore), siblings see is_cancelled()=false and all 8
//     complete normally — the cost-leak case.
// =========================================================================
TEST(CancelTokenPropagation, MidFlightCancelAbortsSendSiblings) {
    auto token = std::make_shared<CancelToken>();
    std::atomic<int> entered{0};   // every worker bumps on entry
    std::atomic<int> completed{0}; // only non-aborted ones bump on exit
    std::atomic<bool> first_done{false};

    class RaceWorker : public GraphNode {
    public:
        RaceWorker(std::string n,
                   std::shared_ptr<CancelToken> tok,
                   std::atomic<int>* entered,
                   std::atomic<int>* completed,
                   std::atomic<bool>* first_done)
            : n_(std::move(n)), tok_(std::move(tok)),
              entered_(entered), completed_(completed),
              first_done_(first_done) {}

        asio::awaitable<NodeOutput> run(NodeInput in) override {
            entered_->fetch_add(1, std::memory_order_relaxed);

            // The first worker to win the race trips cancel. Use a CAS
            // so exactly one worker takes this path regardless of how
            // the parallel_group schedules them.
            bool expected = false;
            const bool won = first_done_->compare_exchange_strong(expected, true);

            if (won) {
                // Tiny sleep so siblings have a window to be polling
                // for cancel before we set the flag.
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                tok_->cancel();
                completed_->fetch_add(1, std::memory_order_relaxed);
                NodeOutput out;
                out.writes.push_back(ChannelWrite{"saw_token", json::array({n_})});
                co_return out;
            }

            // Siblings: simulate "in-flight long work" by polling cancel
            // for up to 200 ms. This mirrors the real-world LLM HTTP
            // case the cost-leak test guards — a node mid-call must
            // observe a sibling's cancel and abort, not run to
            // completion. Without the v0.3.1 fix, run_cancel_token() is
            // null on the isolated send_state and the loop polls
            // forever (until the deadline) → completed_ bumps as if
            // nothing happened.
            auto* t = in.ctx.cancel_token.get();
            const auto deadline =
                std::chrono::steady_clock::now() +
                std::chrono::milliseconds(200);
            while (std::chrono::steady_clock::now() < deadline) {
                if (t && t->is_cancelled()) {
                    t->throw_if_cancelled("sibling " + n_);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }

            // Reaching here means we never observed the cancel within
            // the 200 ms window — the propagation is broken.
            completed_->fetch_add(1, std::memory_order_relaxed);
            NodeOutput out;
            out.writes.push_back(ChannelWrite{"saw_token", json::array({n_})});
            co_return out;
        }
        std::string get_name() const override { return n_; }
    private:
        std::string n_;
        std::shared_ptr<CancelToken> tok_;
        std::atomic<int>* entered_;
        std::atomic<int>* completed_;
        std::atomic<bool>* first_done_;
    };

    NodeFactory::instance().register_type("race_worker",
        [tok = token, &entered, &completed, &first_done](
            const std::string& name, const json&, const NodeContext&) {
            return std::unique_ptr<GraphNode>(
                new RaceWorker(name, tok, &entered, &completed, &first_done));
        });

    register_fanout_factory("race_dispatcher", "race_worker", 8);

    json graph = {
        {"name", "race_cancel"},
        {"channels", {{"saw_token", {{"reducer", "append"}}}}},
        {"nodes", {
            {"dispatcher",  {{"type", "race_dispatcher"}}},
            {"race_worker", {{"type", "race_worker"}}}
        }},
        {"edges", json::array({
            {{"from", "__start__"}, {"to", "dispatcher"}}
        })}
    };

    auto engine = GraphEngine::compile(graph, NodeContext{});
    RunConfig cfg;
    cfg.thread_id    = "race-001";
    cfg.cancel_token = token;

    EXPECT_THROW({
        engine->run(cfg);
    }, neograph::graph::CancelledException);

    const int e = entered.load();
    const int c = completed.load();

    // At least one worker must have entered and tripped cancel.
    EXPECT_GE(e, 1);

    // Critical assertion: at least one sibling observed the cancel
    // and aborted before completion. completed < entered iff some
    // worker bumped entered_ then threw before bumping completed_.
    // With the v0.3.1 fix, siblings see is_cancelled()=true and
    // throw — completed stays strictly below entered. Without the
    // fix, siblings see a null/wrong token and all run to completion
    // (entered == completed).
    EXPECT_LT(c, e)
        << "expected at least one Send sibling to observe cancel and "
        << "abort, but all " << c << " entered workers completed — "
        << "the cancel signal did not propagate through the isolated "
        << "send_state.";
}

// =========================================================================
// Fan-out on the engine pool: cancellation must stay serial with the branch.
//
// `set_worker_count(N >= 2)` runs fan-out branches on an engine-owned thread
// pool. The parallel group forwards a cancellation to a branch by dispatching
// the emit on that branch's executor. When the branch runs on the bare pool
// executor, the emit can land on one pool thread while the same branch's
// continuation (which installs and clears the cancellation handlers of its
// awaited operations) runs on another; Asio's cancellation slots are not
// thread-safe, so a handler can then fire mid-way through the very operation
// completion it belongs to. Each branch therefore needs its own strand over
// the pool executor: static fan-out got one in 654bcd0, multi-Send in #344.
//
// The node below awaits a hand-written operation that does what any real
// cancellable operation (timer, socket, provider call) does: assign a
// cancellation handler on the awaiting coroutine's slot, complete on the
// coroutine's executor, clear the slot, resume. The operation marks the span
// in which it is completing, and its cancellation handler records whether it
// ran inside that span. It must never.
// =========================================================================
namespace pool_cancel {

// Upper limit for waits on events; it is reached only when something hangs.
constexpr std::chrono::seconds kEventBound{600};

constexpr std::size_t kBranches    = 3;
constexpr std::size_t kPoolThreads = 4;
constexpr int         kIterations  = 30;

struct Branch {
    std::atomic<int>  completing{0};  // operation completions in progress
    std::atomic<bool> cancelled{false};
};

struct Probe {
    std::array<Branch, kBranches> branch;
    std::atomic<std::size_t>      entered{0};
    std::atomic<std::size_t>      aborted{0};
    std::atomic<int>              handler_calls{0};
    std::atomic<int>              overlaps{0};  // handler ran while its operation completed

    void reset() {
        for (auto& b : branch) {
            b.completing.store(0);
            b.cancelled.store(false);
        }
        entered.store(0);
        aborted.store(0);
    }
};

// Widens the completion span so a concurrent emit has something to hit.
inline void spin_for(std::chrono::microseconds duration) {
    const auto end = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < end) {
    }
}

template <typename CompletionToken>
auto async_tick(Probe& probe, Branch& branch, CompletionToken&& token) {
    return asio::async_initiate<CompletionToken, void(asio::error_code)>(
        [&probe, &branch](auto handler) {
            auto slot = asio::get_associated_cancellation_slot(handler);
            auto ex   = asio::get_associated_executor(handler);
            if (slot.is_connected()) {
                slot.assign([&probe, &branch](asio::cancellation_type_t) {
                    probe.handler_calls.fetch_add(1, std::memory_order_relaxed);
                    if (branch.completing.load(std::memory_order_acquire) > 0) {
                        probe.overlaps.fetch_add(1, std::memory_order_relaxed);
                    }
                    branch.cancelled.store(true, std::memory_order_release);
                });
            }
            asio::post(ex, [&branch, slot, handler = std::move(handler)]() mutable {
                branch.completing.fetch_add(1, std::memory_order_acq_rel);
                spin_for(std::chrono::microseconds(25));
                if (slot.is_connected()) slot.clear();
                const bool cancelled = branch.cancelled.load(std::memory_order_acquire);
                // Resuming the coroutine runs its next initiation inline.
                handler(cancelled ? asio::error::operation_aborted : asio::error_code{});
                branch.completing.fetch_sub(1, std::memory_order_acq_rel);
            });
        },
        token);
}

class Waiter final : public GraphNode {
public:
    Waiter(std::string name, Probe* probe, bool send_branch)
        : name_(std::move(name)), probe_(probe), send_branch_(send_branch) {}

    asio::awaitable<NodeOutput> run(NodeInput in) override {
        const std::size_t index =
            send_branch_ ? in.state.get("i").get<std::size_t>()
                         : static_cast<std::size_t>(name_.back() - '0');
        probe_->entered.fetch_add(1);
        // A branch that is never cancelled ends the run instead of hanging it. It gives up only after the same bound
        // as the test's own waits, so a slow start of its siblings cannot end it before the test cancels.
        const auto give_up = std::chrono::steady_clock::now() + kEventBound;
        try {
            while (std::chrono::steady_clock::now() < give_up) {
                co_await async_tick(*probe_, probe_->branch[index], asio::use_awaitable);
            }
        } catch (const asio::system_error& error) {
            if (error.code() == asio::error::operation_aborted) probe_->aborted.fetch_add(1);
            throw;
        }
        throw std::runtime_error("fan-out branch " + name_ + " was never cancelled");
    }

    std::string get_name() const override { return name_; }

private:
    std::string name_;
    Probe*      probe_;
    bool        send_branch_;
};

class Start final : public GraphNode {
public:
    explicit Start(std::string name) : name_(std::move(name)) {}
    asio::awaitable<NodeOutput> run(NodeInput) override { co_return NodeOutput{}; }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

// Compile `graph`, give it the engine pool, then cancel it `kIterations`
// times while every branch sits in a cancellable operation.
void cancel_pooled_fan_out(const json& graph, Probe& probe) {
    auto engine = GraphEngine::compile(graph, NodeContext{});
    engine->set_worker_count(kPoolThreads);

    int total_handler_calls = 0;
    for (int iteration = 0; iteration < kIterations; ++iteration) {
        SCOPED_TRACE("iteration " + std::to_string(iteration));
        probe.reset();
        probe.handler_calls.store(0);
        probe.overlaps.store(0);

        RunConfig cfg;
        cfg.thread_id    = "pool-cancel-" + std::to_string(iteration);
        cfg.cancel_token = std::make_shared<CancelToken>();
        auto run = std::async(std::launch::async, [&engine, cfg] {
            try {
                engine->run(cfg);
            } catch (const CancelledException&) {
                return true;
            }
            return false;
        });

        const auto entered_deadline = std::chrono::steady_clock::now() + kEventBound;
        while (probe.entered.load() < kBranches &&
               std::chrono::steady_clock::now() < entered_deadline) {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
        if (probe.entered.load() != kBranches) cfg.cancel_token->cancel();
        ASSERT_EQ(probe.entered.load(), kBranches)
            << "waited for all fan-out branches to start before kEventBound";
        // Vary where in the branches' operation loop the cancellation lands.
        std::this_thread::sleep_for(std::chrono::microseconds(100 * (iteration % 5)));
        cfg.cancel_token->cancel();

        ASSERT_EQ(run.wait_for(kEventBound), std::future_status::ready)
            << "waited for the cancelled fan-out run to finish before kEventBound";
        EXPECT_TRUE(run.get()) << "run completed instead of being cancelled";
        EXPECT_EQ(probe.aborted.load(), kBranches)
            << "every branch must observe the cancellation";
        EXPECT_EQ(probe.overlaps.load(), 0)
            << "a branch's cancellation handler ran while that branch's operation was "
               "completing: its executor is not serial";
        total_handler_calls += probe.handler_calls.load();
    }
    // Guards against a vacuous pass: the handlers must actually have been reached.
    EXPECT_GT(total_handler_calls, 0);
}

}  // namespace pool_cancel

TEST(CancelTokenPropagation, MultiSendOnEnginePoolCancelsWithoutOverlappingBranchCompletion) {
    // NodeFactory registrations are process-wide and outlive this test, so the
    // factory owns the probe instead of referring to a local.
    const auto probe_owner = std::make_shared<pool_cancel::Probe>();
    pool_cancel::Probe& probe = *probe_owner;
    NodeFactory::instance().register_type(
        "pool_cancel_send_waiter",
        [probe_owner](const std::string& name, const json&, const NodeContext&)
            -> std::unique_ptr<GraphNode> {
            return std::make_unique<pool_cancel::Waiter>(name, probe_owner.get(), /*send_branch=*/true);
        });
    register_fanout_factory("pool_cancel_send_dispatcher", "waiter",
                            static_cast<int>(pool_cancel::kBranches));

    const json graph = {
        {"name", "pool_cancel_send"},
        {"channels", {{"i", {{"reducer", "overwrite"}}}}},
        {"nodes", {
            {"dispatcher", {{"type", "pool_cancel_send_dispatcher"}}},
            {"waiter",     {{"type", "pool_cancel_send_waiter"}}}
        }},
        {"edges", json::array({
            {{"from", "__start__"}, {"to", "dispatcher"}}
        })}
    };
    pool_cancel::cancel_pooled_fan_out(graph, probe);
}

// Static fan-out has had its per-branch strands since 654bcd0. This is the
// same scenario through run_parallel_async, kept as the control that shows
// the probe above is sensitive to a bare pool executor.
TEST(CancelTokenPropagation, StaticFanOutOnEnginePoolCancelsWithoutOverlappingBranchCompletion) {
    const auto probe_owner = std::make_shared<pool_cancel::Probe>();
    pool_cancel::Probe& probe = *probe_owner;
    NodeFactory::instance().register_type(
        "pool_cancel_static_waiter",
        [probe_owner](const std::string& name, const json&, const NodeContext&)
            -> std::unique_ptr<GraphNode> {
            return std::make_unique<pool_cancel::Waiter>(name, probe_owner.get(), /*send_branch=*/false);
        });
    NodeFactory::instance().register_type(
        "pool_cancel_static_start",
        [](const std::string& name, const json&, const NodeContext&)
            -> std::unique_ptr<GraphNode> {
            return std::make_unique<pool_cancel::Start>(name);
        });

    const json graph = {
        {"name", "pool_cancel_static"},
        {"channels", {{"unused", {{"reducer", "overwrite"}}}}},
        {"nodes", {
            {"start", {{"type", "pool_cancel_static_start"}}},
            {"w0",    {{"type", "pool_cancel_static_waiter"}}},
            {"w1",    {{"type", "pool_cancel_static_waiter"}}},
            {"w2",    {{"type", "pool_cancel_static_waiter"}}}
        }},
        {"edges", json::array({
            {{"from", "__start__"}, {"to", "start"}},
            {{"from", "start"},     {"to", "w0"}},
            {{"from", "start"},     {"to", "w1"}},
            {{"from", "start"},     {"to", "w2"}},
            {{"from", "w0"},        {"to", "__end__"}},
            {{"from", "w1"},        {"to", "__end__"}},
            {{"from", "w2"},        {"to", "__end__"}}
        })}
    };
    pool_cancel::cancel_pooled_fan_out(graph, probe);
}

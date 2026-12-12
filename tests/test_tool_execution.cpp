#include <gtest/gtest.h>

#include <neograph/async/run_sync.h>
#include <neograph/tool_dispatch.h>
#include <neograph/tool_execution.h>
#include <neograph/graph/types.h>

#include "../src/core/canonical_json.h"

#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <functional>
#include <future>
#include <system_error>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include "../src/core/pipe_write.h"

#include <cerrno>
#include <sys/resource.h>
#include <unistd.h>
#endif

using namespace std::chrono_literals;
using namespace neograph;

namespace {

class BlockingProbeTool final : public Tool {
public:
    explicit BlockingProbeTool(std::chrono::milliseconds delay)
        : delay_(delay) {}

    ChatTool get_definition() const override {
        return {"probe", "bounded blocking probe",
                json{{"type", "object"}, {"properties", json::object()}}};
    }

    std::string execute(const json&) override {
        calls_.fetch_add(1, std::memory_order_acq_rel);
        const int active = active_.fetch_add(1, std::memory_order_acq_rel) + 1;
        int observed = max_active_.load(std::memory_order_acquire);
        while (observed < active
               && !max_active_.compare_exchange_weak(observed, active,
                                                     std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {
        }
        std::this_thread::sleep_for(delay_);
        active_.fetch_sub(1, std::memory_order_acq_rel);
        return "ok";
    }

    std::string get_name() const override { return "probe"; }
    [[nodiscard]] int max_active() const {
        return max_active_.load(std::memory_order_acquire);
    }
    [[nodiscard]] int calls() const {
        return calls_.load(std::memory_order_acquire);
    }

private:
    std::chrono::milliseconds delay_;
    std::atomic<int> active_{0};
    std::atomic<int> calls_{0};
    std::atomic<int> max_active_{0};
};

class FlakyProbeTool final : public Tool {
public:
    ChatTool get_definition() const override {
        return {"flaky", "retry probe",
                json{{"type", "object"}, {"properties", json::object()}}};
    }

    std::string execute(const json&) override {
        const auto call = calls_.fetch_add(1, std::memory_order_acq_rel);
        if (call == 0) throw std::runtime_error("transient");
        return "recovered";
    }

    std::string get_name() const override { return "flaky"; }
    [[nodiscard]] int calls() const {
        return calls_.load(std::memory_order_acquire);
    }

private:
    std::atomic<int> calls_{0};
};

// Throws an exception with the given text, as a tool that embeds a response
// body or a payload in its error does.
class ThrowingTextTool final : public Tool {
public:
    explicit ThrowingTextTool(std::string text) : text_(std::move(text)) {}

    ChatTool get_definition() const override {
        return {"thrower", "error text probe",
                json{{"type", "object"}, {"properties", json::object()}}};
    }

    std::string execute(const json&) override { throw std::runtime_error(text_); }

    std::string get_name() const override { return "thrower"; }

private:
    std::string text_;
};

class SlowContextualTool final : public Tool, public ContextualAsyncTool {
public:
    ChatTool get_definition() const override {
        return {"slow", "deadline probe",
                json{{"type", "object"}, {"properties", json::object()}}};
    }

    std::string execute(const json&) override { return "sync"; }

    asio::awaitable<std::string> execute_async(
        const json&, ToolExecutionContext) override {
        ++calls_;
        auto executor = co_await asio::this_coro::executor;
        asio::steady_timer timer(executor);
        timer.expires_after(5s);
        co_await timer.async_wait(asio::use_awaitable);
        co_return "late";
    }

    std::string get_name() const override { return "slow"; }
    [[nodiscard]] int calls() const {
        return calls_.load(std::memory_order_acquire);
    }

private:
    std::atomic<int> calls_{0};
};

#if defined(__unix__) || defined(__APPLE__)
class ProcessProbeTool final : public Tool, public ProcessTool {
public:
    ChatTool get_definition() const override {
        return {"process-probe", "process bridge probe",
                json{{"type", "object"}, {"properties", json::object()}}};
    }

    std::string execute(const json&) override { return "sync-not-used"; }
    std::string get_name() const override { return "process-probe"; }

    ToolProcessSpec prepare_process(
        const json& arguments, const ToolExecutionContext&) const override {
        const auto mode = arguments.value("mode", "echo");
        if (mode == "echo") return ToolProcessSpec{{"/bin/echo", "process-ok"}};
        if (mode == "sleep") return ToolProcessSpec{{"/bin/sleep", "5"}};
        if (mode == "fail") {
            return ToolProcessSpec{{"/bin/sh", "-c", "printf partial; exit 7"}};
        }
        if (mode == "input") {
            ToolProcessSpec spec;
            spec.argv = {"/bin/cat"};
            spec.interactive = true;
            return spec;
        }
        if (mode == "flood") return ToolProcessSpec{{"/usr/bin/yes", "flood"}};
        if (mode == "closed-input") {
            // Closes stdin before reading it: more input than a pipe holds
            // fails with EPIPE (#495).
            ToolProcessSpec spec;
            spec.argv = {"/bin/sh", "-c", "exec 0<&-; sleep 0.5; printf done"};
            spec.stdin_data.assign(1024 * 1024, 'x');
            return spec;
        }
        throw std::invalid_argument("unknown process probe mode");
    }
};
#endif

ResourceRequest exclusive_request(std::chrono::milliseconds timeout = 80ms) {
    ResourceRequest request;
    request.resource_key = "test:exclusive";
    request.owner_scope = "tenant-a";
    request.capacity = 1;
    request.max_pending = 8;
    request.queue_timeout = timeout;
    return request;
}

} // namespace

TEST(ToolExecutionPolicy, RejectsUnsafeOrAmbiguousResourceTemplates) {
    ToolExecutionPolicy policy;
    policy.resource_key_template = "workspace:{arg:../../escape}";
    EXPECT_THROW(policy.validate(), std::invalid_argument);

    policy.resource_key_template = "workspace:{arg:workspace_id}";
    EXPECT_NO_THROW(policy.validate());

    policy.concurrency = ToolConcurrency::KeyedExclusive;
    policy.capacity = 2;
    EXPECT_THROW(policy.validate(), std::invalid_argument);
}

TEST(ResourceArbiter, TimeoutRemovesWaiterAndPreservesCapacity) {
    auto arbiter = std::make_shared<ResourceArbiter>();
    auto first = neograph::async::run_sync(arbiter->acquire_async(exclusive_request()));
    ASSERT_TRUE(first.held());

    try {
        (void)neograph::async::run_sync(arbiter->acquire_async(exclusive_request(40ms)));
        FAIL() << "queued resource acquisition unexpectedly succeeded";
    } catch (const asio::system_error& error) {
        EXPECT_EQ(error.code(), asio::error::timed_out);
    }

    // The timed-out waiter must be gone: after the first lease releases, a new
    // request receives the only capacity rather than being stuck behind a ghost.
    first.release();
    auto recovered = neograph::async::run_sync(arbiter->acquire_async(exclusive_request()));
    EXPECT_TRUE(recovered.held());
}

TEST(ResourceArbiter, CancellationRemovesQueuedWaiter) {
    auto arbiter = std::make_shared<ResourceArbiter>();
    auto first = neograph::async::run_sync(arbiter->acquire_async(exclusive_request()));
    auto cancel = std::make_shared<graph::CancelToken>();
    std::promise<std::exception_ptr> completion;
    auto done = completion.get_future();

    std::thread waiter([&] {
        try {
            (void)neograph::async::run_sync(
                arbiter->acquire_async(exclusive_request(2s), cancel));
            completion.set_value(nullptr);
        } catch (...) {
            completion.set_value(std::current_exception());
        }
    });

    std::this_thread::sleep_for(15ms);
    cancel->cancel();
    ASSERT_EQ(done.wait_for(250ms), std::future_status::ready);
    const auto error = done.get();
    waiter.join();
    ASSERT_NE(error, nullptr);
    EXPECT_THROW(std::rethrow_exception(error), graph::CancelledException);

    first.release();
    auto recovered = neograph::async::run_sync(arbiter->acquire_async(exclusive_request()));
    EXPECT_TRUE(recovered.held());
}

TEST(ToolExecutionController, HostCanWidenOnlyDeclaredResourceCapacity) {
    constexpr auto kDelay = 150ms;
    BlockingProbeTool tool(kDelay);
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.concurrency = ToolConcurrency::Capacity;
    policy.capacity = 2;
    policy.resource_key_template = "workspace:{arg:workspace_id}";
    policies->upsert("probe", policy);
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>()});

    std::vector<ToolCall> calls;
    for (int index = 0; index < 2; ++index) {
        ToolCall call;
        call.id = "call-" + std::to_string(index);
        call.name = "probe";
        call.arguments = R"({"workspace_id":"w-1"})";
        calls.push_back(std::move(call));
    }
    ToolExecutionContext execution;
    execution.controller = controller;
    const auto results = neograph::async::run_sync(
        dispatch_tool_calls(std::move(calls), std::vector<Tool*>{&tool}, {}, {}, execution));

    ASSERT_EQ(results.size(), 2U);
    EXPECT_EQ(results[0].content, "ok");
    EXPECT_EQ(results[1].content, "ok");
    EXPECT_EQ(tool.max_active(), 2)
        << "capacity was widened only by the host-declared policy";
}

TEST(ToolExecutionController, HostAdmissionBoundsReentrantTools) {
    constexpr auto kDelay = 100ms;
    BlockingProbeTool tool(kDelay);
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.implementation = ToolExecutionImplementation::BlockingThread;
    policy.concurrency = ToolConcurrency::Reentrant;
    policy.host_resources.tool_slots = 1;
    policy.queue_timeout = 1s;
    policies->upsert("probe", policy);

    HostResourceVector capacity;
    capacity.tool_slots = 1;
    HostResourceProfileData profile_data;
    profile_data.profile_id = "tool-host-v1";
    profile_data.capacity = capacity;
    profile_data.evidence = {"test", HostResourceConfidence::Measured, 1, false};
    auto host_admission = std::make_shared<HostAdmissionController>(
        HostAdmissionControllerConfig{HostResourceProfile::create(std::move(profile_data)), 8, 2ms});
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>(), host_admission});

    std::vector<ToolCall> calls;
    for (int index = 0; index < 2; ++index) {
        calls.push_back({"host-call-" + std::to_string(index), "probe", "{}"});
    }
    ToolExecutionContext execution;
    execution.controller = controller;
    const auto results = neograph::async::run_sync(
        dispatch_tool_calls(std::move(calls), std::vector<Tool*>{&tool}, {}, {}, execution));

    ASSERT_EQ(results.size(), 2U);
    EXPECT_EQ(results[0].content, "ok");
    EXPECT_EQ(results[1].content, "ok");
    EXPECT_EQ(tool.max_active(), 1)
        << "a host-installed admission controller must constrain reentrant tool calls";
}

TEST(ToolExecutionController, PropagatesPolicyPriorityToHostAdmission) {
    BlockingProbeTool tool(1ms);
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.implementation = ToolExecutionImplementation::BlockingThread;
    policy.concurrency = ToolConcurrency::Reentrant;
    policy.host_resources.tool_slots = 1;
    policy.host_priority = 77;
    policy.queue_timeout = 1s;
    policies->upsert("probe", policy);

    HostResourceVector capacity;
    capacity.tool_slots = 1;
    HostResourceProfileData profile_data;
    profile_data.profile_id = "tool-priority-host-v1";
    profile_data.capacity = capacity;
    profile_data.evidence = {"test", HostResourceConfidence::Measured, 1, false};
    auto host_admission = std::make_shared<HostAdmissionController>(
        HostAdmissionControllerConfig{HostResourceProfile::create(std::move(profile_data)), 8, 2ms});
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>(), host_admission});

    HostAdmissionRequest holder_request;
    holder_request.owner_scope = "tenant-a";
    holder_request.operation_id = "holder";
    holder_request.resources.tool_slots = 1;
    holder_request.priority = 3;
    holder_request.queue_timeout = 1s;
    auto holder = neograph::async::run_sync(host_admission->reserve_async(std::move(holder_request)));

    std::promise<std::exception_ptr> completion;
    auto done = completion.get_future();
    std::thread waiter([&] {
        try {
            ToolExecutionContext context;
            const auto result = neograph::async::run_sync(
                controller->execute_async(tool, json::object(), std::move(context)));
            if (result != "ok") throw std::runtime_error("unexpected tool result");
            completion.set_value(nullptr);
        } catch (...) {
            completion.set_value(std::current_exception());
        }
    });

    std::this_thread::sleep_for(20ms);
    EXPECT_GE(holder.priority_hint(), 77U)
        << "the host controller did not receive the tool policy's priority";

    holder.release();
    const auto status = done.wait_for(1s);
    if (status != std::future_status::ready) {
        waiter.join();
        FAIL() << "host-admitted tool did not complete after the holder released";
    }
    const auto error = done.get();
    waiter.join();
    EXPECT_EQ(error, nullptr);
}

TEST(ToolExecutionController, WaitingForToolResourceDoesNotHoldHostSlots) {
    constexpr auto kDelay = 200ms;
    BlockingProbeTool tool(kDelay);
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.implementation = ToolExecutionImplementation::BlockingThread;
    policy.concurrency = ToolConcurrency::KeyedExclusive;
    policy.host_resources.tool_slots = 1;
    policy.queue_timeout = 1s;
    policies->upsert("probe", policy);

    HostResourceVector capacity;
    capacity.tool_slots = 2;
    HostResourceProfileData profile_data;
    profile_data.profile_id = "tool-wait-host-v1";
    profile_data.capacity = capacity;
    profile_data.evidence = {"test", HostResourceConfidence::Measured, 1, false};
    auto host_admission = std::make_shared<HostAdmissionController>(
        HostAdmissionControllerConfig{HostResourceProfile::create(std::move(profile_data)), 8, 2ms});
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>(), host_admission});

    std::vector<ToolCall> calls{
        {"waiting-host-call-1", "probe", "{}"},
        {"waiting-host-call-2", "probe", "{}"},
    };
    ToolExecutionContext execution;
    execution.controller = controller;
    std::promise<std::exception_ptr> completion;
    auto done = completion.get_future();
    std::thread worker([&] {
        try {
            const auto results = neograph::async::run_sync(
                dispatch_tool_calls(std::move(calls), std::vector<Tool*>{&tool}, {}, {}, execution));
            if (results.size() != 2U || results[0].content != "ok" || results[1].content != "ok") {
                throw std::runtime_error("unexpected tool dispatch result");
            }
            completion.set_value(nullptr);
        } catch (...) {
            completion.set_value(std::current_exception());
        }
    });

    bool started = false;
    for (int index = 0; index < 100; ++index) {
        if (tool.max_active() == 1) {
            started = true;
            break;
        }
        std::this_thread::sleep_for(2ms);
    }
    if (!started) {
        worker.join();
        FAIL() << "the first keyed tool invocation did not start";
    }

    std::this_thread::sleep_for(20ms);
    EXPECT_EQ(host_admission->snapshot().reserved.tool_slots, 1U)
        << "a request waiting for a tool-specific resource retained a host slot";

    const auto status = done.wait_for(2s);
    if (status != std::future_status::ready) {
        worker.join();
        FAIL() << "keyed tool calls did not complete";
    }
    const auto error = done.get();
    worker.join();
    EXPECT_EQ(error, nullptr);
}


TEST(ToolExecutionController, TypedResultDistinguishesSuccessAndOutputFailure) {
    BlockingProbeTool tool(1ms);
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.implementation = ToolExecutionImplementation::BlockingThread;
    policy.effect = ToolEffectClass::ReadOnly;
    policy.output_limit_bytes = 2;
    policies->upsert("probe", policy);
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>()});

    ToolExecutionContext context;
    const auto success = neograph::async::run_sync(
        controller->execute_result_async(tool, json::object(), context));
    ASSERT_TRUE(success.succeeded());
    EXPECT_EQ(success.status, ToolTerminalStatus::Succeeded);
    EXPECT_EQ(success.output, "ok");
    EXPECT_TRUE(success.error.empty());

    policy.output_limit_bytes = 1;
    policies->upsert("probe", policy);
    const auto failure = neograph::async::run_sync(
        controller->execute_result_async(tool, json::object(), context));
    EXPECT_EQ(failure.status, ToolTerminalStatus::Failed);
    EXPECT_FALSE(failure.succeeded());
    EXPECT_FALSE(failure.error.empty());
}

// An output over output_limit_bytes arrives after the tool ran. Only a read,
// or an idempotent call, rules out an effect: any other call's effect is
// uncertain (reconciliation_required), as for every failure after it started.
TEST(ToolExecutionController, OutputOverTheLimitOfAnEffectfulToolIsEffectUncertain) {
    struct Case {
        const char* name;
        ToolEffectClass effect;
        ToolIdempotency idempotency;
        ToolTerminalStatus status;
        bool uncertain;
    };
    const std::vector<Case> cases{
        {"read-only", ToolEffectClass::ReadOnly, ToolIdempotency::Unknown,
         ToolTerminalStatus::Failed, false},
        {"external-read", ToolEffectClass::ExternalRead, ToolIdempotency::Unknown,
         ToolTerminalStatus::Failed, false},
        {"idempotent-write", ToolEffectClass::ExternalWrite, ToolIdempotency::Idempotent,
         ToolTerminalStatus::Failed, false},
        {"non-idempotent-write", ToolEffectClass::ExternalWrite, ToolIdempotency::NonIdempotent,
         ToolTerminalStatus::ReconciliationRequired, true},
        {"unknown-effect", ToolEffectClass::Unknown, ToolIdempotency::Unknown,
         ToolTerminalStatus::ReconciliationRequired, true},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        BlockingProbeTool tool(1ms);
        auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
        ToolExecutionPolicy policy;
        policy.implementation = ToolExecutionImplementation::BlockingThread;
        policy.effect = c.effect;
        policy.idempotency = c.idempotency;
        policy.output_limit_bytes = 1;
        policies->upsert("probe", policy);
        auto controller = std::make_shared<ToolExecutionController>(
            ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>()});
        const auto result = neograph::async::run_sync(
            controller->execute_result_async(tool, json::object(), {}));
        EXPECT_EQ(result.status, c.status) << result.error;
        EXPECT_EQ(result.effect_uncertain, c.uncertain);
        EXPECT_NE(result.error.find("output_limit_bytes"), std::string::npos) << result.error;
    }
}

// The text a failed call carries is what the model reads, and a tool's exception
// can embed a response body or a payload (#545): it is cut to the policy's
// error_limit_bytes, on a code-point boundary, and says so.
ToolExecutionResult run_throwing_tool(const std::string& text, std::optional<std::size_t> limit) {
    ThrowingTextTool tool(text);
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    if (limit) {
        ToolExecutionPolicy policy;
        policy.implementation = ToolExecutionImplementation::BlockingThread;
        policy.error_limit_bytes = *limit;
        policies->upsert("thrower", policy);
    }
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>()});
    return neograph::async::run_sync(
        controller->execute_result_async(tool, json::object(), {}));
}

TEST(ToolExecutionController, ErrorTextIsCutToTheDefaultLimit) {
    EXPECT_EQ(ToolExecutionPolicy{}.error_limit_bytes, ToolExecutionPolicy::DEFAULT_ERROR_LIMIT_BYTES);
    const auto result = run_throwing_tool(std::string(100'000, 'x'), std::nullopt);
    EXPECT_EQ(result.status, ToolTerminalStatus::ReconciliationRequired);
    EXPECT_EQ(result.error.size(), ToolExecutionPolicy::DEFAULT_ERROR_LIMIT_BYTES);
    EXPECT_EQ(result.error.compare(0, 8, "xxxxxxxx"), 0);
    EXPECT_NE(result.error.find("[truncated]"), std::string::npos) << result.error;
}

TEST(ToolExecutionController, ErrorTextWithinTheLimitIsKeptWhole) {
    const std::string text(ToolExecutionPolicy::DEFAULT_ERROR_LIMIT_BYTES, 'y');
    EXPECT_EQ(run_throwing_tool(text, std::nullopt).error, text);
    EXPECT_EQ(run_throwing_tool("short", 5).error, "short");
}

TEST(ToolExecutionController, ErrorLimitIsThePolicysAndCutsOnACodePointBoundary) {
    // Two-byte code points: a cut at an odd byte would split one.
    std::string text;
    for (int i = 0; i < 500; ++i) text += "\xC3\xA9";
    for (const std::size_t limit : {64U, 63U, 31U, 16U, 15U, 2U, 1U}) {
        SCOPED_TRACE(limit);
        const auto result = run_throwing_tool(text, limit);
        EXPECT_LE(result.error.size(), limit);
        EXPECT_NO_THROW(detail::validate_utf8(result.error)) << "a code point was split";
        if (limit > 16) {
            EXPECT_GE(result.error.size(), limit - 1) << "more than a byte was cut";
            EXPECT_NE(result.error.find("[truncated]"), std::string::npos) << result.error;
        }
    }
}

TEST(ToolExecutionController, RejectsAnErrorLimitOutsideItsRange) {
    ToolExecutionPolicy policy;
    EXPECT_NO_THROW(policy.validate());
    policy.error_limit_bytes = 1;
    EXPECT_NO_THROW(policy.validate());
    policy.error_limit_bytes = 1024U * 1024U;
    EXPECT_NO_THROW(policy.validate());
    policy.error_limit_bytes = 0;
    EXPECT_THROW(policy.validate(), std::invalid_argument);
    policy.error_limit_bytes = 1024U * 1024U + 1;
    EXPECT_THROW(policy.validate(), std::invalid_argument);

    // A registry refuses such a policy, so the controller never meets one.
    ToolExecutionPolicyRegistry registry;
    EXPECT_THROW(registry.upsert("thrower", policy), std::invalid_argument);
    EXPECT_THROW(registry.set_default(policy), std::invalid_argument);
}

TEST(ToolExecutionController, RejectsUnsafeSingleFlightPolicies) {
    ToolExecutionPolicy policy;
    policy.concurrency = ToolConcurrency::SingleFlight;
    policy.effect = ToolEffectClass::ExternalWrite;
    policy.idempotency = ToolIdempotency::Idempotent;
    EXPECT_THROW(policy.validate(), std::invalid_argument);

    policy.effect = ToolEffectClass::ReadOnly;
    policy.idempotency = ToolIdempotency::Idempotent;
    EXPECT_NO_THROW(policy.validate());
    EXPECT_EQ(tool_terminal_status_from_string(std::string(to_string(
                  ToolTerminalStatus::ReconciliationRequired))),
              ToolTerminalStatus::ReconciliationRequired);
}

#if defined(__unix__) || defined(__APPLE__)
TEST(ToolExecutionController, ProcessBridgePreservesTypedTerminalDetails) {
    ProcessProbeTool tool;
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.implementation = ToolExecutionImplementation::BlockingProcess;
    policy.effect = ToolEffectClass::ReadOnly;
    policy.idempotency = ToolIdempotency::Idempotent;
    // Allow headroom under parallel CI load so the flood probe tests Killed + output_truncated rather than timing out.
    policy.execution_timeout = 10s;
    policy.output_limit_bytes = 4096;
    policies->upsert("process-probe", policy);
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>()});

    const auto success = neograph::async::run_sync(
        controller->execute_result_async(tool, json{{"mode", "echo"}}, {}));
    EXPECT_EQ(success.output, "process-ok\n");
    ASSERT_TRUE(success.exit_code.has_value());
    EXPECT_EQ(*success.exit_code, 0);

    const auto failure = neograph::async::run_sync(
        controller->execute_result_async(tool, json{{"mode", "fail"}}, {}));
    EXPECT_EQ(failure.status, ToolTerminalStatus::Failed);
    EXPECT_EQ(failure.output, "partial");
    ASSERT_TRUE(failure.exit_code.has_value());
    EXPECT_EQ(*failure.exit_code, 7);

    const auto input = neograph::async::run_sync(
        controller->execute_result_async(tool, json{{"mode", "input"}}, {}));
    EXPECT_EQ(input.status, ToolTerminalStatus::InputRequired);

    policy.output_limit_bytes = 256;
    policies->upsert("process-probe", policy);
    const auto flood = neograph::async::run_sync(
        controller->execute_result_async(tool, json{{"mode", "flood"}}, {}));
    EXPECT_EQ(flood.status, ToolTerminalStatus::Killed);
    EXPECT_TRUE(flood.output_truncated);
}

// SIGPIPE's default action for the scope of a test. cpp-httplib's Server
// sets SIG_IGN for the whole process, which would hide a SIGPIPE from every
// test that runs after one; a host does not have to ignore it.
class DefaultSigpipe {
public:
    DefaultSigpipe() : previous_(std::signal(SIGPIPE, SIG_DFL)) {}
    ~DefaultSigpipe() { std::signal(SIGPIPE, previous_); }
    DefaultSigpipe(const DefaultSigpipe&) = delete;
    DefaultSigpipe& operator=(const DefaultSigpipe&) = delete;

private:
    void (*previous_)(int);
};

double cpu_seconds() {
    rusage usage{};
    ::getrusage(RUSAGE_SELF, &usage);
    const auto seconds = [](const timeval& value) {
        return static_cast<double>(value.tv_sec) + static_cast<double>(value.tv_usec) / 1e6;
    };
    return seconds(usage.ru_utime) + seconds(usage.ru_stime);
}

TEST(PipeWrite, AWriteToAPipeWithoutAReaderFailsWithEpipeAndNoSignal) {
    // #495: with SIGPIPE's default action, a plain write here ends the process.
    DefaultSigpipe default_action;
    int ends[2] = {-1, -1};
    ASSERT_EQ(::pipe(ends), 0);
    neograph::detail::no_sigpipe_on(ends[1]);
    ::close(ends[0]);
    const char byte = 'x';
    errno = 0;
    EXPECT_EQ(neograph::detail::write_without_sigpipe(ends[1], &byte, 1), -1);
    EXPECT_EQ(errno, EPIPE);
    sigset_t pending;
    sigemptyset(&pending);
    ASSERT_EQ(::sigpending(&pending), 0);
    EXPECT_EQ(sigismember(&pending, SIGPIPE), 0) << "the write left a SIGPIPE pending";
    ::close(ends[1]);
}

TEST(ToolExecutionController, AProcessThatClosesItsInputEndsNormally) {
    // #495: once the child closes its stdin, the bridge's write fails with
    // EPIPE instead of raising SIGPIPE. A full pipe whose reader is gone
    // polls as POLLERR only, which the bridge did not handle: it polled again
    // at once until the child exited, spending CPU the whole time.
    DefaultSigpipe default_action;
    ProcessProbeTool tool;
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.implementation = ToolExecutionImplementation::BlockingProcess;
    policy.effect = ToolEffectClass::ReadOnly;
    policy.idempotency = ToolIdempotency::Idempotent;
    policy.execution_timeout = 5s;
    policy.output_limit_bytes = 4096;
    policies->upsert("process-probe", policy);
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>()});
    const auto cpu_before = cpu_seconds();
    const auto result = neograph::async::run_sync(
        controller->execute_result_async(tool, json{{"mode", "closed-input"}}, {}));
    const auto cpu_spent = cpu_seconds() - cpu_before;
    EXPECT_TRUE(result.succeeded()) << to_string(result.status) << ": " << result.error;
    EXPECT_EQ(result.output, "done");
    // The child sleeps 0.5 s. Polling a pipe that reports POLLERR spent
    // nearly all of it.
    EXPECT_LT(cpu_spent, 0.2) << "the bridge kept polling a pipe without a reader";
}

TEST(ToolExecutionController, ProcessBridgeKillsTheProcessGroupOnCancellation) {
    ProcessProbeTool tool;
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.implementation = ToolExecutionImplementation::BlockingProcess;
    policy.effect = ToolEffectClass::WorkspaceWrite;
    policy.idempotency = ToolIdempotency::Unknown;
    policy.execution_timeout = 10s;
    policies->upsert("process-probe", policy);
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>()});
    auto cancel = std::make_shared<graph::CancelToken>();
    std::promise<ToolExecutionResult> completed;
    auto result = completed.get_future();
    std::thread worker([&] {
        completed.set_value(neograph::async::run_sync(
            controller->execute_result_async(tool, json{{"mode", "sleep"}},
                                              ToolExecutionContext{cancel})));
    });
    std::this_thread::sleep_for(40ms);
    cancel->cancel();
    ASSERT_EQ(result.wait_for(1s), std::future_status::ready);
    const auto terminal = result.get();
    worker.join();
    EXPECT_EQ(terminal.status, ToolTerminalStatus::CancellationRequested);
    EXPECT_TRUE(terminal.effect_uncertain);
}
#endif

TEST(ToolDispatch, EmitsTypedTerminalStatusInToolMessages) {
    BlockingProbeTool tool(1ms);
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.implementation = ToolExecutionImplementation::BlockingThread;
    policies->upsert("probe", policy);
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>()});
    ToolExecutionContext context;
    context.controller = controller;
    const auto messages = neograph::async::run_sync(dispatch_tool_calls(
        {ToolCall{"call-typed", "probe", "{}"}}, {&tool}, {}, {}, context));
    ASSERT_EQ(messages.size(), 1U);
    EXPECT_EQ(messages.front().tool_status, "succeeded");
    EXPECT_EQ(messages.front().content, "ok");

    json serialized;
    to_json(serialized, messages.front());
    EXPECT_EQ(serialized.at("tool_status"), "succeeded");
}

// A throwing get_name() is the failure of the call being resolved, in one
// call or a batch. Its message must stay valid JSON.
TEST(ToolDispatch, BatchFallbackErrorIsEscapedJson) {
    static const std::string message =
        "tool said \"no\" at C:\\tools\\probe\nsecond line\ttab";
    class ThrowingNameTool final : public Tool {
    public:
        ChatTool get_definition() const override {
            return {"probe", "throws on lookup", json{{"type", "object"}}};
        }
        std::string execute(const json&) override { return "unreachable"; }
        std::string get_name() const override { throw std::runtime_error(message); }
    };
    ThrowingNameTool tool;
    const auto messages = neograph::async::run_sync(dispatch_tool_calls(
        {ToolCall{"call-a", "probe", "{}"}, ToolCall{"call-b", "probe", "{}"}},
        {&tool}, {}, {}, {}));
    ASSERT_EQ(messages.size(), 2U);
    for (const auto& item : messages) {
        SCOPED_TRACE(item.tool_call_id);
        const auto content = json::parse(item.content);
        ASSERT_TRUE(content.is_object()) << item.content;
        EXPECT_EQ(content.at("error").get<std::string>(), message);
    }
    EXPECT_EQ(messages[0].tool_call_id, "call-a");
    EXPECT_EQ(messages[1].tool_call_id, "call-b");
}

TEST(ToolExecutionController, RetriesOnlyAfterPolicyAllowsIdempotentCalls) {
    FlakyProbeTool tool;
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.implementation = ToolExecutionImplementation::BlockingThread;
    policy.effect = ToolEffectClass::ExternalRead;
    policy.idempotency = ToolIdempotency::Idempotent;
    policy.retry_max_attempts = 2;
    policy.retry_backoff = 1ms;
    policies->upsert("flaky", policy);
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>()});

    const auto result = neograph::async::run_sync(
        controller->execute_result_async(tool, json::object(), {}));
    ASSERT_TRUE(result.succeeded());
    EXPECT_EQ(result.output, "recovered");
    EXPECT_EQ(tool.calls(), 2);
}

TEST(ToolExecutionController, NativeAsyncExecutionTimeoutIsTyped) {
    SlowContextualTool tool;
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.execution_timeout = 10ms;
    policy.queue_timeout = 1s;
    policies->upsert("slow", policy);
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>()});

    const auto started = std::chrono::steady_clock::now();
    const auto result = neograph::async::run_sync(
        controller->execute_result_async(tool, json::object(), {}));
    const auto elapsed = std::chrono::steady_clock::now() - started;

    EXPECT_EQ(result.status, ToolTerminalStatus::TimedOut);
    EXPECT_FALSE(result.succeeded());
    EXPECT_EQ(tool.calls(), 1);
    // The tool would run for 5 s, so finishing well under that shows the 10 ms deadline cut it; the bound leaves
    // room for slow, loaded CI runners.
    EXPECT_LT(elapsed, 2s);
}

TEST(ToolExecutionController, SingleFlightSharesOneInFlightResultPerKey) {
    BlockingProbeTool tool(40ms);
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.implementation = ToolExecutionImplementation::BlockingThread;
    policy.concurrency = ToolConcurrency::SingleFlight;
    policy.effect = ToolEffectClass::ReadOnly;
    policy.idempotency = ToolIdempotency::Idempotent;
    policy.max_pending = 8;
    policy.queue_timeout = 1s;
    policies->upsert("probe", policy);
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>()});

    std::vector<ToolCall> calls{
        {"single-flight-1", "probe", "{}"},
        {"single-flight-2", "probe", "{}"},
    };
    ToolExecutionContext context;
    context.controller = controller;
    const auto results = neograph::async::run_sync(
        dispatch_tool_calls(std::move(calls), std::vector<Tool*>{&tool}, {}, {}, context));

    ASSERT_EQ(results.size(), 2U);
    EXPECT_EQ(results[0].content, "ok");
    EXPECT_EQ(results[1].content, "ok");
    EXPECT_EQ(tool.calls(), 1)
        << "single-flight callers with the same derived key must share one invocation";
}

TEST(ToolExecutionController, CancellationBeforeAdmissionIsTyped) {
    BlockingProbeTool tool(1ms);
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.implementation = ToolExecutionImplementation::BlockingThread;
    policies->upsert("probe", policy);
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>()});
    auto cancel = std::make_shared<graph::CancelToken>();
    cancel->cancel();

    ToolExecutionContext context;
    context.cancel_token = std::move(cancel);
    const auto result = neograph::async::run_sync(
        controller->execute_result_async(tool, json::object(), std::move(context)));
    EXPECT_EQ(result.status, ToolTerminalStatus::CancelledBeforeStart);
    EXPECT_FALSE(result.retryable);
    EXPECT_FALSE(result.effect_uncertain);
}

// ── One contract at the execution boundary (normalization follow-ups) ─────

namespace {

class ScriptedTool final : public Tool {
public:
    explicit ScriptedTool(std::function<std::string()> body, std::string name = "scripted")
        : body_(std::move(body)), name_(std::move(name)) {}
    ChatTool get_definition() const override { return {name_, "", json::object()}; }
    std::string get_name() const override { return name_; }
    std::string execute(const json&) override {
        ++runs;
        return body_();
    }
    std::atomic<int> runs{0};

private:
    std::function<std::string()> body_;
    std::string name_;
};

}  // namespace

// A call that would start after the run's deadline does not start, on every
// entry: the controller and dispatch (one call or a batch) report the same
// `expired` outcome, and no Hook or tool runs.
TEST(ToolExecutionContract, NoCallStartsAfterTheRunDeadline) {
    ScriptedTool tool([] { return std::string("ran"); });
    auto controller = std::make_shared<ToolExecutionController>();
    ToolExecutionContext context;
    context.controller = controller;
    context.deadline = std::chrono::steady_clock::now() - 1ms;
    const auto result = neograph::async::run_sync(
        controller->execute_result_async(tool, json::object(), context));
    EXPECT_EQ(result.status, ToolTerminalStatus::Expired);
    EXPECT_EQ(result.error, "run deadline elapsed before the tool started");
    EXPECT_FALSE(result.effect_uncertain);
    for (const bool batch : {false, true}) {
        std::vector<ToolCall> calls{{"a", "scripted", "{}"}};
        if (batch) calls.push_back({"b", "scripted", "{}"});
        const auto messages = neograph::async::run_sync(
            dispatch_tool_calls(calls, {&tool}, {}, {}, context));
        ASSERT_EQ(messages.size(), calls.size());
        for (const auto& message : messages) {
            EXPECT_EQ(message.tool_status, "expired");
            EXPECT_EQ(json::parse(message.content).value("error", ""),
                      "run deadline elapsed before the tool started");
        }
    }
    EXPECT_EQ(tool.runs.load(), 0);
}

// The deadline also bounds a queue wait: a call waiting for its resource when
// the deadline passes expires with the same outcome.
TEST(ToolExecutionContract, TheRunDeadlineBoundsTheQueueWait) {
    std::promise<void> release;
    auto released = release.get_future().share();
    std::promise<void> entered;
    ScriptedTool holder([&] {
        entered.set_value();
        released.wait();
        return std::string("held");
    }, "shared");
    auto controller = std::make_shared<ToolExecutionController>();
    std::thread first([&] {
        ToolExecutionContext context;
        context.controller = controller;
        (void)neograph::async::run_sync(
            controller->execute_result_async(holder, json::object(), context));
    });
    entered.get_future().wait();
    ToolExecutionContext waiting;
    waiting.controller = controller;
    waiting.deadline = std::chrono::steady_clock::now() + 100ms;
    const auto started = std::chrono::steady_clock::now();
    const auto result = neograph::async::run_sync(
        controller->execute_result_async(holder, json::object(), waiting));
    EXPECT_LT(std::chrono::steady_clock::now() - started, 5s);
    EXPECT_EQ(result.status, ToolTerminalStatus::Expired);
    EXPECT_EQ(result.error, "run deadline elapsed before the tool started");
    release.set_value();
    first.join();
}

// A system error raised by tool code after it started is the tool's own
// failure, like any other exception, not an admission verdict (`rejected`).
TEST(ToolExecutionContract, ASystemErrorFromToolCodeIsAnOrdinaryFailure) {
    ScriptedTool tool([]() -> std::string {
        throw std::system_error(std::make_error_code(std::errc::no_such_file_or_directory),
                                "open report.csv");
    });
    auto controller = std::make_shared<ToolExecutionController>();
    const auto result = neograph::async::run_sync(
        controller->execute_result_async(tool, json::object(), {}));
    // Started under a policy that does not rule out an effect.
    EXPECT_EQ(result.status, ToolTerminalStatus::ReconciliationRequired);
    EXPECT_NE(result.error.find("report.csv"), std::string::npos);
}

// Tool text leaves the boundary as well-formed UTF-8: each maximal ill-formed
// subpart becomes U+FFFD, in a result and in a failure, instead of the message
// turning into an empty string.
TEST(ToolExecutionContract, IllFormedUtf8IsReplacedNotEmptied) {
    ScriptedTool output_tool([] { return std::string("ok \xff end"); }, "output");
    ScriptedTool failing_tool([]() -> std::string {
        throw std::runtime_error("bad \xc3 byte");
    }, "failing");
    const auto messages = neograph::async::run_sync(dispatch_tool_calls(
        {{"a", "output", "{}"}, {"b", "failing", "{}"}}, {&output_tool, &failing_tool}));
    ASSERT_EQ(messages.size(), 2u);
    EXPECT_EQ(messages[0].content, "ok \xEF\xBF\xBD end");
    ASSERT_FALSE(messages[1].content.empty()) << "a failure with ill-formed text became empty";
    EXPECT_EQ(json::parse(messages[1].content).value("error", ""), "bad \xEF\xBF\xBD byte");
}

// json::dump of a string that is not UTF-8 writes U+FFFD instead of
// returning an empty document; a well-formed document's bytes do not change.
TEST(ToolExecutionContract, JsonDumpReplacesIllFormedUtf8) {
    json value{{"text", std::string("a\xff" "b")}, {std::string("k\xe2\x82"), "v"},
               {"ok", "caf\xC3\xA9"}};
    const auto dumped = value.dump();
    ASSERT_FALSE(dumped.empty());
    const auto parsed = json::parse(dumped);
    EXPECT_EQ(parsed.value("text", ""), "a\xEF\xBF\xBD" "b");
    EXPECT_EQ(parsed.value("ok", ""), "caf\xC3\xA9");
    EXPECT_TRUE(parsed.contains("k\xEF\xBF\xBD"));
    const json valid{{"ok", "caf\xC3\xA9"}, {"n", 1}};
    EXPECT_EQ(valid.dump(), R"({"ok":"café","n":1})");
}

// The throwing facade keeps the whole typed result (it used to merge
// TimedOut with Expired, and report every other status as runtime_error).
TEST(ToolExecutionContract, TheThrowingFacadeKeepsTheTypedResult) {
    ScriptedTool tool([]() -> std::string { throw std::runtime_error("remote refused"); });
    auto controller = std::make_shared<ToolExecutionController>();
    try {
        (void)neograph::async::run_sync(controller->execute_async(tool, json::object(), {}));
        FAIL() << "a failed call must throw";
    } catch (const ToolExecutionError& error) {
        EXPECT_EQ(error.status(), ToolTerminalStatus::ReconciliationRequired);
        EXPECT_TRUE(error.result().effect_uncertain);
        EXPECT_EQ(error.result().error, "remote refused");
        // An uncertain effect is never retried by a node retry policy.
        EXPECT_EQ(graph::classify_failure(std::current_exception()).code, "NG.EffectUncertain");
    }
    ToolExecutionContext expired;
    expired.deadline = std::chrono::steady_clock::now() - 1ms;
    try {
        (void)neograph::async::run_sync(controller->execute_async(tool, json::object(), expired));
        FAIL() << "an expired call must throw";
    } catch (const ToolExecutionError& error) {
        EXPECT_EQ(error.status(), ToolTerminalStatus::Expired);
        EXPECT_EQ(graph::classify_failure(std::current_exception()).code, "NG.Timeout");
    }
}

// A build without threads (NEOGRAPH_THREADS=OFF) refuses a synchronous tool with this type: the default
// Tool::execute_async and the BlockingThread policy run Tool::execute on a pool of worker threads that such a build
// does not have. A threaded build runs the tool there, so the refusal itself is exercised by the WebAssembly checks
// (wasm/store_checks.cpp, wasm/test/js_stores_test.mjs); here the type is what a caller sees, and what the controller
// makes of it: the tool did not run, so the call failed without an uncertain effect.
TEST(SynchronousTool, RefusalIsATypedConfigurationFailureOfACallThatDidNotRun) {
    const SynchronousToolUnavailable refusal;
    EXPECT_NE(dynamic_cast<const graph::ConfigurationFailure*>(&refusal), nullptr)
        << "a deterministic verdict is never retried and never routed to a failure handler";
    const auto* request_refusal = dynamic_cast<const ToolRequestRefusal*>(&refusal);
    ASSERT_NE(request_refusal, nullptr);
    EXPECT_FALSE(request_refusal->retryable());

    ScriptedTool tool([]() -> std::string { throw SynchronousToolUnavailable(); });
    auto controller = std::make_shared<ToolExecutionController>();
    const auto result = neograph::async::run_sync(controller->execute_result_async(tool, json::object(), {}));
    EXPECT_EQ(result.status, ToolTerminalStatus::Failed);
    EXPECT_TRUE(result.refused);
    EXPECT_FALSE(result.effect_uncertain);
    EXPECT_FALSE(result.retryable);
    EXPECT_EQ(result.error, std::string(SynchronousToolUnavailable().what()));
    EXPECT_EQ(graph::classify_failure(std::make_exception_ptr(SynchronousToolUnavailable())).code, "NG.ConfigError");
}

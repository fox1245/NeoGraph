// Provider calls that a host-registered custom node makes itself, and what the
// run's budget sees of them (#86).
//
// A built-in llm_call node sends its call through the run's provider broker (or
// RuntimeInterpositionConsumer::invoke_provider under a bounded token ceiling),
// which reserves the call's bound before it is sent and settles it from the
// outcome. A host-registered node holds the bound Provider too:
//  - Calling Provider directly (invoke/invoke_async/dispatch/dispatch_async/
//    complete_endpoint/complete_endpoint_async) inside GraphNode::run() under
//    an active provider broker or an enforced model-token ceiling is refused
//    BEFORE preparing or sending (Misuse, RetrySafety::NotSent, NG.ConfigError).
//  - Calling through RuntimeInterpositionConsumer::invoke_provider with
//    provider_call_broker(in.ctx) and make_provider_call_identity(in.ctx, name)
//    is mediated, accounted, and journaled across both Program and bounded Core
//    runs.
//  - Unbounded generic Core runs (model_token_budget == 0 &&
//    !model_token_budget_bounded && !broker && !managed_budget_lease) continue to
//    allow direct Provider calls + record_usage.
// Every provider is a local or loopback double; nothing leaves the host.
#include <neograph/async/run_sync.h>
#include <neograph/controlled_provider.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/node.h>
#include <neograph/graph/types.h>
#include <neograph/program/program.h>
#include <neograph/runtime_interposition_consumer.h>
#include <neograph/runtime_interposition_controller.h>
#include <neograph/runtime_turn_assembler.h>

#include "fixtures/typed_provider.h"
#include "fixtures/unique_temp_dir.h"
#include "provider_binding.h"

#ifdef NEOGRAPH_TESTS_HAVE_SQLITE
#include <neograph/graph/sqlite_checkpoint.h>
#include <neograph/program/sqlite_provider_call_broker.h>
#include <neograph/program/sqlite_store.h>
#include <neograph/program/sqlite_transition_store.h>
#include <sqlite3.h>
#endif

#ifdef NEOGRAPH_TESTS_HAVE_ENDPOINT_PEER
#include "fixtures/endpoint_peer.h"
#endif

#ifdef NEOGRAPH_TESTS_HAVE_HARNESS
#include <neograph/mcp/harness.h>
#include <neograph/mcp/harness_host_agent.h>
#ifdef __linux__
#include <sys/stat.h>
#endif
#endif

#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/use_awaitable.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace neograph;
using namespace neograph::program;

constexpr std::string_view kOpenRouter  = "https://openrouter.ai";
constexpr std::string_view kModel       = "deepseek/deepseek-v4-flash-0731";
constexpr std::uint64_t    kInputLimit  = 100'000;
constexpr std::uint64_t    kOutputCap   = 64;
const std::string          kOwner       = "tenant:custom-node";

// Default reply metrics: 21 input and 3 output tokens, and provider cost
// 1,234,567 nano-USD -> settles at 1,235 microunits.
constexpr std::uint64_t kReplyInput    = 21;
constexpr std::uint64_t kReplyOutput   = 3;
constexpr std::uint64_t kReplyNanoUsd  = 1'234'567;
constexpr std::uint64_t kReplyMicro    = 1'235;
constexpr std::uint64_t kReplyTokens   = kReplyInput + kReplyOutput;
constexpr std::uint64_t kGrantedMoney  = 1'000'000;
constexpr std::uint64_t kGrantedTokens = 1'000'000;

std::string digest(char c) { return "sha256:" + std::string(64, c); }

std::string hex_digest(unsigned index) {
    constexpr char kHex[] = "0123456789abcdef";
    std::string    out    = "sha256:" + std::string(62, '0');
    out.push_back(kHex[(index >> 4) & 0xfU]);
    out.push_back(kHex[index & 0xfU]);
    return out;
}

// ---------------------------------------------------------------------------
// Provider doubles
// ---------------------------------------------------------------------------

neograph::test::FixtureModel priced_model(std::optional<std::uint64_t> input_limit) {
    neograph::test::FixtureModel fixture{"openai.chat", std::string(kModel), input_limit};
    fixture.pricing = json{{"input", "0.000000018"}, {"cache_read", "0.000000018"}, {"output", "0.00000064"},
                           {"ceiling_input", "0.00000044"}, {"ceiling_output", "0.00000132"}};
    fixture.origins = {std::string(kOpenRouter)};
    return fixture;
}

std::shared_ptr<sp::runtime::Client> priced_client(std::uint64_t input_limit) {
    auto policy = json::parse(sp::config_defaults::descriptor_policy_json);
    return std::make_shared<sp::runtime::Client>(neograph::test::descriptor(
        "openai.chat", std::string(kOpenRouter),
        neograph::test::policy_with_models(policy, {priced_model(input_limit)})));
}

sp::Usage reported_usage() {
    auto usage = neograph::test::usage(kReplyInput, kReplyOutput, kReplyTokens);
    usage.provider_cost.source    = sp::CostSource::OpenRouterUsd;
    usage.provider_cost.total     = sp::UsdAmount{kReplyNanoUsd};
    usage.provider_cost.status[0] = sp::CostStatus::Available;
    return usage;
}

struct Peer {
    std::atomic<int>                  transport{0};
    std::atomic<int>                  prepare_calls{0};
    std::optional<ProviderMode>       last_mode;
    std::mutex                        mutex;
};

std::shared_ptr<Provider> make_provider(std::shared_ptr<Peer> peer, std::shared_ptr<sp::runtime::Client> client) {
    return std::make_shared<neograph::test::LocalProvider>(
        [peer](ProviderRequest, const PreparedProviderRequest& prepared, const auto&)
            -> asio::awaitable<sp::runtime::Result> {
            ++peer->transport;
            {
                std::lock_guard lock(peer->mutex);
                peer->last_mode = prepared.mode();
            }
            co_return neograph::test::success("answer", reported_usage());
        },
        "upstream-descriptor", std::move(client));
}

// Wraps an inner Provider to observe whether Provider::prepare() was entered.
class CountingPrepareProvider final : public Provider {
public:
    CountingPrepareProvider(std::shared_ptr<Provider> inner, std::shared_ptr<Peer> peer)
        : inner_(std::move(inner)), peer_(std::move(peer)) {}

    std::string get_name() const override { return inner_->get_name(); }
    std::string_view family() const noexcept override { return inner_->family(); }
    PreparedProviderRequest prepare(ProviderRequest request) override {
        ++peer_->prepare_calls;
        return inner_->prepare(std::move(request));
    }

protected:
    std::shared_ptr<sp::runtime::Client> endpoint_runtime() const override {
        return endpoint_runtime_of(*inner_);
    }

private:
    std::shared_ptr<Provider> inner_;
    std::shared_ptr<Peer>     peer_;
};

// ---------------------------------------------------------------------------
// Host nodes and observation structures
// ---------------------------------------------------------------------------

struct Seen {
    std::atomic<int>           runs{0};
    std::atomic<bool>          had_provider{false};
    std::atomic<bool>          had_broker{false};
    std::atomic<bool>          had_usage{false};
    std::atomic<std::uint64_t> model_token_budget{0};

    std::mutex                        mutex;
    std::optional<sp::ErrorKind>      last_error_kind;
    std::optional<sp::RetrySafety>    last_retry_safety;
    std::string                       last_error_reason;

    void note(const graph::RunContext& ctx, bool provider) {
        ++runs;
        had_provider       = provider;
        had_broker         = graph::provider_call_broker(ctx) != nullptr;
        had_usage          = ctx.usage != nullptr;
        model_token_budget = ctx.model_token_budget;
    }

    void note_outcome(const sp::runtime::Result& outcome) {
        if (!outcome) return;
        if (const auto* failed = std::get_if<sp::Failure>(outcome.get())) {
            std::lock_guard lock(mutex);
            last_error_kind   = failed->error.kind;
            last_retry_safety = failed->error.retry_safety;
            last_error_reason = failed->error.reason;
        }
    }

    template <class Outcome>
    void note_typed_outcome(const Outcome& outcome) {
        if (const auto* failed = std::get_if<sp::Failure>(&outcome)) {
            std::lock_guard lock(mutex);
            last_error_kind   = failed->error.kind;
            last_retry_safety = failed->error.retry_safety;
            last_error_reason = failed->error.reason;
        }
    }
};

// Calls provider_->invoke_async directly with model and controls, then record_usage.
class DirectCall final : public graph::GraphNode {
public:
    DirectCall(std::string name, const graph::NodeContext& context, std::shared_ptr<Seen> seen)
        : name_(std::move(name)), provider_(context.provider), model_(context.model),
          controls_(context.provider_controls), seen_(std::move(seen)) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        seen_->note(in.ctx, provider_ != nullptr);
        if (!provider_) throw std::logic_error("the host node was given no provider");
        auto request = make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_);
        auto outcome = co_await provider_->invoke_async(std::move(request));
        seen_->note_outcome(outcome);
        graph::record_usage(in.ctx, outcome);
        outcome_or_throw(outcome);
        graph::NodeOutput out;
        out.writes.push_back(graph::provider_messages_write(outcome));
        co_return out;
    }

private:
    std::string               name_;
    std::shared_ptr<Provider> provider_;
    std::string               model_;
    ProviderControls          controls_;
    std::shared_ptr<Seen>     seen_;
};

// Literal original direct call example without controls.
class ExampleCall final : public graph::GraphNode {
public:
    ExampleCall(std::string name, const graph::NodeContext& context, std::shared_ptr<Seen> seen)
        : name_(std::move(name)), provider_(context.provider), model_(context.model), seen_(std::move(seen)) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        seen_->note(in.ctx, provider_ != nullptr);
        if (!provider_) throw std::logic_error("the host node was given no provider");
        auto request = make_provider_request(*provider_, model_, in.state.get_provider_messages());
        auto outcome = co_await provider_->invoke_async(std::move(request));
        seen_->note_outcome(outcome);
        graph::record_usage(in.ctx, outcome);
        outcome_or_throw(outcome);
        graph::NodeOutput out;
        out.writes.push_back(graph::provider_messages_write(outcome));
        co_return out;
    }

private:
    std::string               name_;
    std::shared_ptr<Provider> provider_;
    std::string               model_;
    std::shared_ptr<Seen>     seen_;
};

// Mediated call via RuntimeInterpositionConsumer::invoke_provider + broker + call identity.
class BrokerCall final : public graph::GraphNode, public RuntimeInterpositionConsumer {
public:
    BrokerCall(std::string name, const graph::NodeContext& context, std::shared_ptr<Seen> seen,
               ProviderMode mode = ProviderMode::Collect)
        : name_(std::move(name)), provider_(context.provider), model_(context.model),
          controls_(context.provider_controls), seen_(std::move(seen)), mode_(mode) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        seen_->note(in.ctx, provider_ != nullptr);
        if (!provider_) throw std::logic_error("the host node was given no provider");
        auto request = make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_, mode_);
        auto result  = co_await graph::observe_provider_result(
            in.ctx, invoke_provider(provider_, std::move(request), {}, {}, graph::provider_call_broker(in.ctx),
                                    graph::make_provider_call_identity(in.ctx, name_)));
        seen_->note_outcome(result);
        graph::record_usage(in.ctx, result);
        outcome_or_throw(result);
        graph::NodeOutput out;
        out.writes.push_back(graph::provider_messages_write(result));
        co_return out;
    }

private:
    std::string               name_;
    std::shared_ptr<Provider> provider_;
    std::string               model_;
    ProviderControls          controls_;
    std::shared_ptr<Seen>     seen_;
    ProviderMode              mode_;
};

// Selects which direct Provider entry point to test in Edge Case 2.
enum class DirectEntryPoint {
    DispatchAsyncPrepared,
    InvokeSync,
    DispatchSyncPrepared,
    CompleteEndpointSyncRequest,
    CompleteEndpointSyncPrepared,
    CompleteEndpointAsyncRequest,
    CompleteEndpointAsyncPrepared,
};

#ifdef NEOGRAPH_TESTS_HAVE_ENDPOINT_PEER
sp::embeddings::Request sample_embed() {
    sp::embeddings::Request req;
    req.model = "fixture-embed";
    req.inputs.push_back({"hello"});
    return req;
}

template <class Outcome>
void throw_if_endpoint_failed(const Outcome& outcome) {
    if (const auto* failed = std::get_if<sp::Failure>(&outcome)) {
        throw ProviderFailure(std::make_shared<const sp::Outcome>(*failed));
    }
}
#endif

class DirectEntryNode final : public graph::GraphNode {
public:
    DirectEntryNode(std::string name, const graph::NodeContext& context, std::shared_ptr<Seen> seen,
                    DirectEntryPoint entry)
        : name_(std::move(name)), provider_(context.provider), model_(context.model),
          controls_(context.provider_controls), seen_(std::move(seen)), entry_(entry) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        seen_->note(in.ctx, provider_ != nullptr);
        if (!provider_) throw std::logic_error("the host node was given no provider");
        auto chat_req = make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_);
        sp::runtime::Result outcome;
        switch (entry_) {
            case DirectEntryPoint::DispatchAsyncPrepared: {
                auto prepared = provider_->prepare(std::move(chat_req));
                outcome       = co_await provider_->dispatch_async(std::move(prepared));
                break;
            }
            case DirectEntryPoint::InvokeSync:
                outcome = provider_->invoke(std::move(chat_req));
                break;
            case DirectEntryPoint::DispatchSyncPrepared: {
                auto prepared = provider_->prepare(std::move(chat_req));
                outcome       = provider_->dispatch(std::move(prepared));
                break;
            }
#ifdef NEOGRAPH_TESTS_HAVE_ENDPOINT_PEER
            case DirectEntryPoint::CompleteEndpointSyncRequest: {
                auto ep = provider_->complete_endpoint(sample_embed());
                seen_->note_typed_outcome(ep);
                throw_if_endpoint_failed(ep);
                co_return graph::NodeOutput{};
            }
            case DirectEntryPoint::CompleteEndpointSyncPrepared: {
                auto prepared = provider_->prepare_endpoint(sample_embed());
                auto ep       = provider_->complete_endpoint(std::move(prepared));
                seen_->note_typed_outcome(ep);
                throw_if_endpoint_failed(ep);
                co_return graph::NodeOutput{};
            }
            case DirectEntryPoint::CompleteEndpointAsyncRequest: {
                auto ep = co_await provider_->complete_endpoint_async(sample_embed());
                seen_->note_typed_outcome(ep);
                throw_if_endpoint_failed(ep);
                co_return graph::NodeOutput{};
            }
            case DirectEntryPoint::CompleteEndpointAsyncPrepared: {
                auto prepared = provider_->prepare_endpoint(sample_embed());
                auto ep       = co_await provider_->complete_endpoint_async(std::move(prepared));
                seen_->note_typed_outcome(ep);
                throw_if_endpoint_failed(ep);
                co_return graph::NodeOutput{};
            }
#else
            default:
                throw std::logic_error("endpoint peer disabled");
#endif
        }
        seen_->note_outcome(outcome);
        outcome_or_throw(outcome);
        graph::NodeOutput out;
        out.writes.push_back(graph::provider_messages_write(outcome));
        co_return out;
    }

private:
    std::string               name_;
    std::shared_ptr<Provider> provider_;
    std::string               model_;
    ProviderControls          controls_;
    std::shared_ptr<Seen>     seen_;
    DirectEntryPoint          entry_;
};

// Edge Case 3: co_awaits a coroutine hop and optionally completes a mediated
// call BEFORE attempting a direct invoke_async in the same GraphNode::run().
class PostAwaitThenDirectNode final : public graph::GraphNode, public RuntimeInterpositionConsumer {
public:
    PostAwaitThenDirectNode(std::string name, const graph::NodeContext& context, std::shared_ptr<Seen> seen,
                            bool mediated_first)
        : name_(std::move(name)), provider_(context.provider), model_(context.model),
          controls_(context.provider_controls), seen_(std::move(seen)), mediated_first_(mediated_first) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        seen_->note(in.ctx, provider_ != nullptr);
        co_await asio::post(co_await asio::this_coro::executor, asio::use_awaitable);
        if (mediated_first_) {
            auto req0 = make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_);
            auto res0 = co_await graph::observe_provider_result(
                in.ctx, invoke_provider(provider_, std::move(req0), {}, {}, graph::provider_call_broker(in.ctx),
                                        graph::make_provider_call_identity(in.ctx, name_, 0)));
            graph::record_usage(in.ctx, res0);
            outcome_or_throw(res0);
        }
        auto req1    = make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_);
        auto outcome = co_await provider_->invoke_async(std::move(req1));
        seen_->note_outcome(outcome);
        outcome_or_throw(outcome);
        graph::NodeOutput out;
        out.writes.push_back(graph::provider_messages_write(outcome));
        co_return out;
    }

private:
    std::string               name_;
    std::shared_ptr<Provider> provider_;
    std::string               model_;
    ProviderControls          controls_;
    std::shared_ptr<Seen>     seen_;
    bool                      mediated_first_;
};

// Edge Case 4 helpers: attempt to bypass broker or forge identity.
class OmittedBrokerCallNode final : public graph::GraphNode, public RuntimeInterpositionConsumer {
public:
    OmittedBrokerCallNode(std::string name, const graph::NodeContext& context, std::shared_ptr<Seen> seen)
        : name_(std::move(name)), provider_(context.provider), model_(context.model),
          controls_(context.provider_controls), seen_(std::move(seen)) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        seen_->note(in.ctx, provider_ != nullptr);
        auto req = make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_);
        auto out = co_await invoke_provider(provider_, std::move(req), {}, {}, nullptr,
                                            graph::make_provider_call_identity(in.ctx, name_));
        seen_->note_outcome(out);
        outcome_or_throw(out);
        co_return graph::NodeOutput{};
    }

private:
    std::string               name_;
    std::shared_ptr<Provider> provider_;
    std::string               model_;
    ProviderControls          controls_;
    std::shared_ptr<Seen>     seen_;
};

class FakeBroker final : public graph::ProviderCallBroker {
public:
    asio::awaitable<sp::runtime::Result> invoke(
        graph::ProviderCallIdentity, std::shared_ptr<Provider> provider, ProviderRequest request) override {
        co_return co_await provider->invoke_async(std::move(request));
    }
};

class FakeBrokerCallNode final : public graph::GraphNode, public RuntimeInterpositionConsumer {
public:
    FakeBrokerCallNode(std::string name, const graph::NodeContext& context, std::shared_ptr<Seen> seen)
        : name_(std::move(name)), provider_(context.provider), model_(context.model),
          controls_(context.provider_controls), seen_(std::move(seen)) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        seen_->note(in.ctx, provider_ != nullptr);
        auto req  = make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_);
        auto fake = std::make_shared<FakeBroker>();
        auto out  = co_await invoke_provider(provider_, std::move(req), {}, {}, fake,
                                             graph::make_provider_call_identity(in.ctx, name_));
        seen_->note_outcome(out);
        outcome_or_throw(out);
        co_return graph::NodeOutput{};
    }

private:
    std::string               name_;
    std::shared_ptr<Provider> provider_;
    std::string               model_;
    ProviderControls          controls_;
    std::shared_ptr<Seen>     seen_;
};

enum class IdentityForgery { FakeUsage, ZeroCeiling, InflatedCeiling };

class ForgedIdentityNode final : public graph::GraphNode, public RuntimeInterpositionConsumer {
public:
    ForgedIdentityNode(std::string name, const graph::NodeContext& context, std::shared_ptr<Seen> seen,
                       IdentityForgery forgery)
        : name_(std::move(name)), provider_(context.provider), model_(context.model),
          controls_(context.provider_controls), seen_(std::move(seen)), forgery_(forgery) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        seen_->note(in.ctx, provider_ != nullptr);
        auto req      = make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_);
        auto identity = graph::make_provider_call_identity(in.ctx, name_);
        switch (forgery_) {
            case IdentityForgery::FakeUsage:
                identity.usage = std::make_shared<UsageAccumulator>();
                break;
            case IdentityForgery::ZeroCeiling:
                identity.model_token_budget         = 0;
                identity.model_token_budget_bounded = false;
                break;
            case IdentityForgery::InflatedCeiling:
                identity.model_token_budget         = 1'000'000;
                identity.model_token_budget_bounded = true;
                break;
        }
        auto out = co_await invoke_provider(provider_, std::move(req), {}, {}, graph::provider_call_broker(in.ctx),
                                            std::move(identity));
        seen_->note_outcome(out);
        outcome_or_throw(out);
        co_return graph::NodeOutput{};
    }

private:
    std::string               name_;
    std::shared_ptr<Provider> provider_;
    std::string               model_;
    ProviderControls          controls_;
    std::shared_ptr<Seen>     seen_;
    IdentityForgery           forgery_;
};

class SealObservationForgeryNode final : public graph::GraphNode, public RuntimeInterpositionConsumer {
public:
    SealObservationForgeryNode(std::string name, const graph::NodeContext& context, std::shared_ptr<Seen> seen)
        : name_(std::move(name)), provider_(context.provider), model_(context.model),
          controls_(context.provider_controls), seen_(std::move(seen)) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        seen_->note(in.ctx, provider_ != nullptr);
        if (in.ctx.usage) in.ctx.usage->seal_observation();
        auto req = make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_);
        auto out = co_await invoke_provider(provider_, std::move(req), {}, {}, graph::provider_call_broker(in.ctx),
                                            graph::make_provider_call_identity(in.ctx, name_));
        seen_->note_outcome(out);
        outcome_or_throw(out);
        co_return graph::NodeOutput{};
    }

private:
    std::string               name_;
    std::shared_ptr<Provider> provider_;
    std::string               model_;
    ProviderControls          controls_;
    std::shared_ptr<Seen>     seen_;
};

class DirectStreamCall final : public graph::GraphNode {
public:
    DirectStreamCall(std::string name, const graph::NodeContext& context, std::shared_ptr<Seen> seen)
        : name_(std::move(name)), provider_(context.provider), model_(context.model),
          controls_(context.provider_controls), seen_(std::move(seen)) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        seen_->note(in.ctx, provider_ != nullptr);
        auto req = make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_,
                                         ProviderMode::Stream);
        auto out = co_await provider_->invoke_async(std::move(req));
        seen_->note_outcome(out);
        graph::record_usage(in.ctx, out);
        outcome_or_throw(out);
        co_return graph::NodeOutput{{graph::provider_messages_write(out)}};
    }

private:
    std::string               name_;
    std::shared_ptr<Provider> provider_;
    std::string               model_;
    ProviderControls          controls_;
    std::shared_ptr<Seen>     seen_;
};

#ifdef NEOGRAPH_TESTS_HAVE_ENDPOINT_PEER
class MediatedEndpointNode final : public graph::GraphNode, public RuntimeInterpositionConsumer {
public:
    MediatedEndpointNode(std::string name, const graph::NodeContext& context, std::shared_ptr<Seen> seen)
        : name_(std::move(name)), provider_(context.provider), seen_(std::move(seen)) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        seen_->note(in.ctx, provider_ != nullptr);
        auto req = make_endpoint_request(sample_embed());
        auto res = co_await graph::observe_provider_result(
            in.ctx, invoke_provider(provider_, std::move(req), {}, {}, graph::provider_call_broker(in.ctx),
                                    graph::make_provider_call_identity(in.ctx, name_)));
        seen_->note_outcome(res);
        outcome_or_throw(res);
        co_return graph::NodeOutput{};
    }

private:
    std::string               name_;
    std::shared_ptr<Provider> provider_;
    std::shared_ptr<Seen>     seen_;
};
#endif

// Node for Edge Case 8 that reads channel "mode" ("direct" or "mediated") so
// a single GraphEngine instance can execute both shapes concurrently.
class DualModeNode final : public graph::GraphNode, public RuntimeInterpositionConsumer {
public:
    DualModeNode(std::string name, const graph::NodeContext& context)
        : name_(std::move(name)), provider_(context.provider), model_(context.model),
          controls_(context.provider_controls) {}
    std::string get_name() const override { return name_; }
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        const auto mode = in.state.has_channel("mode") ? in.state.get("mode").get<std::string>() : std::string("direct");
        auto req = make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_);
        sp::runtime::Result res;
        if (mode == "mediated") {
            res = co_await graph::observe_provider_result(
                in.ctx, invoke_provider(provider_, std::move(req), {}, {}, graph::provider_call_broker(in.ctx),
                                        graph::make_provider_call_identity(in.ctx, name_)));
        } else {
            res = co_await provider_->invoke_async(std::move(req));
        }
        graph::record_usage(in.ctx, res);
        outcome_or_throw(res);
        co_return graph::NodeOutput{{graph::provider_messages_write(res)}};
    }

private:
    std::string               name_;
    std::shared_ptr<Provider> provider_;
    std::string               model_;
    ProviderControls          controls_;
};

// ---------------------------------------------------------------------------
// One Program host: registry, provider binder, catalog, runtime
// ---------------------------------------------------------------------------

const ExecutableIdentity kProviderIdentity{ExecutableKind::Provider, "priced-provider", "1.0.0", digest('1')};

struct ProgramOptions {
    std::uint64_t monetary     = kGrantedMoney;
    std::uint64_t model_tokens = kGrantedTokens;
    bool          wrap_prepare = false;
#ifdef NEOGRAPH_TESTS_HAVE_ENDPOINT_PEER
    std::shared_ptr<Provider> override_provider;
#endif
#ifdef NEOGRAPH_TESTS_HAVE_SQLITE
    std::string sqlite_dir;
#endif
};

class Host {
public:
    Host(std::shared_ptr<Peer> peer, ProgramOptions options)
        : peer_(std::move(peer)), seen_(std::make_shared<Seen>()), options_(std::move(options)) {
        RegistrySnapshotBuilder builder;
        builder.add_provider(manifest(kProviderIdentity), ProviderMetadata{json::object(), json::object()});
        builder.add_core_llm_call(manifest({ExecutableKind::Node, "llm_call", "1.0.0", digest('2')},
                                           {kProviderIdentity}),
                                  {});
        const json effects{{"reads", json::array({"messages"})}, {"writes", json::array({"messages"})}};
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "direct_call", "1.0.0", digest('3')}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<DirectCall>(name, context, seen);
            },
            json{{"type", "object"}}, effects);
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "example_call", "1.0.0", digest('6')}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<ExampleCall>(name, context, seen);
            },
            json{{"type", "object"}}, effects);
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "broker_call", "1.0.0", digest('4')}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<BrokerCall>(name, context, seen, ProviderMode::Collect);
            },
            json{{"type", "object"}}, effects);
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "broker_stream_call", "1.0.0", digest('7')}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<BrokerCall>(name, context, seen, ProviderMode::Stream);
            },
            json{{"type", "object"}}, effects);
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "direct_stream_call", "1.0.0", digest('8')}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<DirectStreamCall>(name, context, seen);
            },
            json{{"type", "object"}}, effects);
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "post_await_direct", "1.0.0", digest('9')}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<PostAwaitThenDirectNode>(name, context, seen, false);
            },
            json{{"type", "object"}}, effects);
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "mediated_then_direct", "1.0.0", digest('a')}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<PostAwaitThenDirectNode>(name, context, seen, true);
            },
            json{{"type", "object"}}, effects);
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "omitted_broker_call", "1.0.0", digest('b')}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<OmittedBrokerCallNode>(name, context, seen);
            },
            json{{"type", "object"}}, effects);
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "fake_broker_call", "1.0.0", digest('c')}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<FakeBrokerCallNode>(name, context, seen);
            },
            json{{"type", "object"}}, effects);
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "direct_dispatch_async", "1.0.0", digest('d')}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<DirectEntryNode>(name, context, seen, DirectEntryPoint::DispatchAsyncPrepared);
            },
            json{{"type", "object"}}, effects);
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "direct_invoke_sync", "1.0.0", digest('e')}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<DirectEntryNode>(name, context, seen, DirectEntryPoint::InvokeSync);
            },
            json{{"type", "object"}}, effects);
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "direct_dispatch_sync", "1.0.0", digest('f')}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<DirectEntryNode>(name, context, seen, DirectEntryPoint::DispatchSyncPrepared);
            },
            json{{"type", "object"}}, effects);
        for (int idx = 0; idx < 6; ++idx) {
            const std::string node_name = "edge9_broker_forgery_" + std::to_string(idx);
            builder.add_host_brokered_node(
                manifest({ExecutableKind::Node, node_name, "1.0.0", hex_digest(0x20U + static_cast<unsigned>(idx))},
                         {kProviderIdentity}),
                [seen = seen_, idx](const std::string& name, const json&, const graph::NodeContext& context) {
                    struct ForgedBrokerNode final : public graph::GraphNode {
                        ForgedBrokerNode(std::string n, const graph::NodeContext& ctx, std::shared_ptr<Seen> s, int m)
                            : n_(std::move(n)), p_(ctx.provider), model_(ctx.model), controls_(ctx.provider_controls),
                              s_(std::move(s)), m_(m) {}
                        std::string get_name() const override { return n_; }
                        asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
                            s_->note(in.ctx, p_ != nullptr);
                            auto req      = make_provider_request(*p_, model_, in.state.get_provider_messages(), {}, controls_);
                            auto identity = graph::make_provider_call_identity(in.ctx, n_);
                            if (m_ == 0) identity.usage = std::make_shared<UsageAccumulator>();
                            else if (m_ == 1) identity.usage.reset();
                            else if (m_ == 2) {
                                identity.model_token_budget         = 0;
                                identity.model_token_budget_bounded = false;
                            } else if (m_ == 3) identity.model_token_budget = 999'999'999ULL;
                            else if (m_ == 4) identity.budget_exhausted = std::make_shared<std::atomic_bool>(false);
                            else if (m_ == 5) identity.budget_cancel_token = std::make_shared<graph::CancelToken>();
                            auto broker = graph::provider_call_broker(in.ctx);
                            auto out    = co_await broker->invoke(std::move(identity), p_, std::move(req));
                            s_->note_outcome(out);
                            outcome_or_throw(out);
                            co_return graph::NodeOutput{};
                        }
                        std::string               n_;
                        std::shared_ptr<Provider> p_;
                        std::string               model_;
                        ProviderControls          controls_;
                        std::shared_ptr<Seen>     s_;
                        int                       m_;
                    };
                    return std::make_unique<ForgedBrokerNode>(name, context, seen, idx);
                },
                json{{"type", "object"}}, effects);
        }
#ifdef NEOGRAPH_TESTS_HAVE_ENDPOINT_PEER
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "direct_ep_sync_req", "1.0.0", hex_digest(0x10)}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<DirectEntryNode>(
                    name, context, seen, DirectEntryPoint::CompleteEndpointSyncRequest);
            },
            json{{"type", "object"}}, effects);
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "direct_ep_sync_prep", "1.0.0", hex_digest(0x11)}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<DirectEntryNode>(
                    name, context, seen, DirectEntryPoint::CompleteEndpointSyncPrepared);
            },
            json{{"type", "object"}}, effects);
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "direct_ep_async_req", "1.0.0", hex_digest(0x12)}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<DirectEntryNode>(
                    name, context, seen, DirectEntryPoint::CompleteEndpointAsyncRequest);
            },
            json{{"type", "object"}}, effects);
        builder.add_host_brokered_node(
            manifest({ExecutableKind::Node, "direct_ep_async_prep", "1.0.0", hex_digest(0x13)}, {kProviderIdentity}),
            [seen = seen_](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<DirectEntryNode>(
                    name, context, seen, DirectEntryPoint::CompleteEndpointAsyncPrepared);
            },
            json{{"type", "object"}}, effects);
#endif
        builder.add_reducer(manifest({ExecutableKind::Reducer, "append", "1.0.0", digest('5')}),
                            [](const json& current, const json& incoming) {
                                json merged = current.is_array() ? current : json::array();
                                if (incoming.is_array())
                                    for (const auto& item : incoming) merged.push_back(item);
                                else
                                    merged.push_back(incoming);
                                return merged;
                            });
        registry_.emplace(std::move(builder).build());

        AdmissionProfileBuilder profile;
        profile.id("custom-node-profile").semantic_version("1.0.0").registry(*registry_)
            .mode(AdmissionMode::MultiTenant).max_program_schema_version(2)
            .allow_source_kind(SourceKind::CppBuilder).allow_effect_mode(EffectMode::Brokered);
        for (const auto& identity : registry_->identities()) profile.allow_executable(identity);
        profile_.emplace(std::move(profile).build());

        graph::NodeContext context;
#ifdef NEOGRAPH_TESTS_HAVE_ENDPOINT_PEER
        if (options_.override_provider) {
            context.provider = options_.override_provider;
        } else
#endif
        {
            auto base        = make_provider(peer_, priced_client(kInputLimit));
            context.provider = options_.wrap_prepare
                                   ? std::make_shared<CountingPrepareProvider>(std::move(base), peer_)
                                   : std::move(base);
        }
        context.model                                = std::string(kModel);
        context.provider_controls.max_output_tokens  = kOutputCap;

        std::shared_ptr<ProgramStore>           store       = std::make_shared<InMemoryProgramStore>();
        std::shared_ptr<ProgramTransitionStore> transitions = std::make_shared<InMemoryProgramTransitionStore>();
        std::shared_ptr<graph::CheckpointStore> checkpoints = std::make_shared<graph::InMemoryCheckpointStore>();
#ifdef NEOGRAPH_TESTS_HAVE_SQLITE
        if (!options_.sqlite_dir.empty()) {
            const auto prog_db = options_.sqlite_dir + "/program.sqlite";
            const auto cp_db   = options_.sqlite_dir + "/checkpoint.sqlite";
            const auto prov_db = options_.sqlite_dir + "/provider.sqlite";
            store       = std::make_shared<SQLiteProgramStore>(prog_db);
            transitions = std::make_shared<SQLiteProgramTransitionStore>(prog_db);
            checkpoints = std::make_shared<graph::SqliteCheckpointStore>(cp_db);
            journal_    = std::make_shared<SQLiteProgramProviderCallJournal>(prov_db);
        }
#endif

        CatalogConfig config{std::move(store), *registry_,
                             std::make_shared<EngineGenerationCache>(), "custom-node-test/v1"};
        config.worker_count      = 1;
        config.capability_binder = program::detail::single_provider_binder(context, "test-binding");
        catalog_ = std::make_shared<ProgramCatalog>(std::move(config));

        RuntimeConfig runtime;
        runtime.catalog                           = catalog_;
        runtime.checkpoints                       = std::move(checkpoints);
        runtime.transitions                       = std::move(transitions);
        runtime.scheduler_threads                 = 2;
        runtime.require_core_provider_call_broker = true;
#ifdef NEOGRAPH_TESTS_HAVE_SQLITE
        if (journal_) {
            runtime.core_provider_calls_journaled = true;
            runtime.core_provider_call_resolver =
                [journal = journal_, deployment = program::detail::provider_deployment_identity("test-binding")](
                    const ProgramCoreProviderCallContext& context) -> std::optional<ProgramCoreProviderCallBinding> {
                return journal->bind_priced(context, deployment);
            };
        } else
#endif
        {
            runtime.core_provider_call_resolver = [](const ProgramCoreProviderCallContext& context)
                -> std::optional<ProgramCoreProviderCallBinding> { return bind_priced_provider_call(context); };
        }
        runtime_ = std::make_unique<ProgramRuntime>(std::move(runtime));
    }

    ProgramResult run(const std::string& node_type, const std::string& run_id = "run-1") {
        json definition{{"schema_version", 1},
                        {"name", "main"},
                        {"channels", {{"messages", {{"reducer", "append"}}}}},
                        {"nodes", {{"work", {{"type", node_type}}}}},
                        {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                               json{{"from", "work"}, {"to", "__end__"}}})},
                        {"conditional_edges", json::array()}};
        json document{
            {"program_schema_version", 2U},
            {"input_contract", {{"schema_version", 1}, {"schema", json::object()}}},
            {"output_contract", {{"schema_version", 1}, {"schema", json::object()}}},
            {"root", {{"op", "call_core"}, {"name", "main"}, {"definition", std::move(definition)}}},
            {"declared_budget_requirements",
             json::array({json{{"resource", "wall_time_ms"}, {"minimum", 1}, {"maximum", 100000}},
                          json{{"resource", "model_tokens"}, {"minimum", 0}, {"maximum", 10000000}},
                          json{{"resource", "monetary_microunits"}, {"minimum", 0}, {"maximum", 1000000000}},
                          json{{"resource", "max_concurrency"}, {"minimum", 1}, {"maximum", 2}},
                          json{{"resource", "max_program_operations"}, {"minimum", 1}, {"maximum", 1}},
                          json{{"resource", "max_core_steps"}, {"minimum", 1}, {"maximum", 20}},
                          json{{"resource", "max_dynamic_compiles"}, {"minimum", 0}, {"maximum", 0}},
                          json{{"resource", "max_child_depth"}, {"minimum", 0}, {"maximum", 0}},
                          json{{"resource", "max_total_children"}, {"minimum", 0}, {"maximum", 0}}})}};
        ProgramCompiler compiler(*registry_, {"custom-node-test/v1"});
        const auto bundle = compiler.compile(ProgramSource::from_cpp_builder("custom-node", 2, std::move(document)));
        PolicySnapshotBuilder policy;
        policy.id("custom-node-policy").semantic_version("1.0.0").owner_scope(kOwner)
            .admission_profile(*profile_)
            .budget_ceiling(BudgetLimits{100000, 10000000, 1000000000, 2, 1, 20, 1, 0, 0});
        const auto version =
            catalog_->admit(bundle, ProgramAdmission{kOwner, *profile_, std::move(policy).build(), {}});
        ProgramInvocation invocation{
            json{{"messages", json::array({json{{"role", "user"}, {"content", "question"}}})}},
            RunBudget{10'000, options_.model_tokens, options_.monetary, 2, 1, 20, 0, 0, 0}, "trace-" + run_id, {}};
        invocation.requested_run_id = run_id;
        return runtime_->run(kOwner, version, std::move(invocation));
    }

    const Seen& seen() const { return *seen_; }

private:
    static ExecutableManifest manifest(ExecutableIdentity identity, std::vector<ExecutableIdentity> requires_ = {}) {
        return ExecutableManifest{std::move(identity), EffectMode::Brokered, "custom-node-test", {}, {},
                                  std::move(requires_)};
    }

    std::shared_ptr<Peer>                             peer_;
    std::shared_ptr<Seen>                             seen_;
    ProgramOptions                                    options_;
    std::optional<RegistrySnapshot>                   registry_;
    std::optional<AdmissionProfile>                   profile_;
#ifdef NEOGRAPH_TESTS_HAVE_SQLITE
    std::shared_ptr<SQLiteProgramProviderCallJournal> journal_;
#endif
    std::shared_ptr<ProgramCatalog>                   catalog_;
    std::unique_ptr<ProgramRuntime>                   runtime_;
};

struct Observed {
    ProgramTerminalStatus          status;
    int                            transport;
    std::uint64_t                  model_tokens;
    std::uint64_t                  monetary;
    std::size_t                    records;
    std::uint64_t                  remaining_monetary;
    std::uint64_t                  remaining_tokens;
    std::string                    failure_code;
    std::optional<sp::ErrorKind>   node_error_kind;
    std::optional<sp::RetrySafety> node_retry_safety;
    std::string                    node_error_reason;
};

Observed observe(const char* label, const ProgramResult& result, const Peer& peer, const Seen* node_seen = nullptr) {
    Observed seen{result.status(),
                  peer.transport.load(),
                  result.usage().model_tokens,
                  result.usage().monetary_microunits,
                  result.monetary_records().size(),
                  result.remaining_budget().monetary_microunits,
                  result.remaining_budget().model_tokens,
                  result.failure() ? result.failure()->code : std::string(),
                  std::nullopt,
                  std::nullopt,
                  {}};
    if (node_seen) {
        seen.node_error_kind   = node_seen->last_error_kind;
        seen.node_retry_safety = node_seen->last_retry_safety;
        seen.node_error_reason = node_seen->last_error_reason;
    }
    std::cout << "[observed] " << label << ": status=" << static_cast<int>(seen.status)
              << " transport=" << seen.transport << " usage.model_tokens=" << seen.model_tokens
              << " usage.monetary_microunits=" << seen.monetary << " monetary_records=" << seen.records
              << " remaining.monetary=" << seen.remaining_monetary << " remaining.tokens=" << seen.remaining_tokens
              << " failure=" << (result.failure() ? result.failure()->code + ": " + result.failure()->message
                                                  : std::string("none"))
              << '\n';
    return seen;
}

void expect_program_broker_refusal(const Observed& o, std::uint64_t expected_money = kGrantedMoney,
                                   std::uint64_t expected_tokens = kGrantedTokens) {
    EXPECT_EQ(o.status, ProgramTerminalStatus::Failed);
    EXPECT_EQ(o.failure_code, "NG.ConfigError");
    EXPECT_EQ(o.transport, 0);
    EXPECT_EQ(o.model_tokens, 0U);
    EXPECT_EQ(o.monetary, 0U);
    EXPECT_EQ(o.records, 0U);
    EXPECT_EQ(o.remaining_monetary, expected_money);
    EXPECT_EQ(o.remaining_tokens, expected_tokens);
    EXPECT_EQ(o.node_error_kind, sp::ErrorKind::Misuse);
    EXPECT_EQ(o.node_retry_safety, sp::RetrySafety::NotSent);
    EXPECT_EQ(o.node_error_reason, "neograph.provider.broker_required");
}

// ---------------------------------------------------------------------------
// 1. Control: the built-in llm_call node is charged
// ---------------------------------------------------------------------------

TEST(CustomNodeProviderAccounting, ControlLlmCallIsCharged) {
    auto       peer = std::make_shared<Peer>();
    Host       host(peer, {});
    const auto o = observe("control llm_call", host.run("llm_call"), *peer);
    EXPECT_EQ(o.status, ProgramTerminalStatus::Completed);
    EXPECT_EQ(o.transport, 1);
    EXPECT_EQ(o.model_tokens, kReplyTokens);
    EXPECT_EQ(o.monetary, kReplyMicro);
    EXPECT_EQ(o.records, 1U);
    EXPECT_EQ(o.remaining_monetary, kGrantedMoney - kReplyMicro);
}

// ---------------------------------------------------------------------------
// 2. Direct calls in GraphNode::run under a Program broker are refused
//    before preparing or sending
// ---------------------------------------------------------------------------

TEST(CustomNodeProviderAccounting, DirectInvokeUnderBrokerIsRefused) {
    auto           peer = std::make_shared<Peer>();
    ProgramOptions opts;
    opts.wrap_prepare = true;
    Host       host(peer, opts);
    const auto o = observe("direct invoke_async", host.run("direct_call"), *peer, &host.seen());
    EXPECT_EQ(host.seen().runs.load(), 1);
    EXPECT_TRUE(host.seen().had_provider.load());
    EXPECT_TRUE(host.seen().had_broker.load());
    EXPECT_TRUE(host.seen().had_usage.load());
    EXPECT_NE(host.seen().model_token_budget.load(), 0U);
    EXPECT_EQ(peer->prepare_calls.load(), 0);
    expect_program_broker_refusal(o);
}

TEST(CustomNodeProviderAccounting, NodeHeaderExampleUnderBrokerIsRefused) {
    auto       peer = std::make_shared<Peer>();
    Host       host(peer, {});
    const auto o = observe("node.h example, no controls", host.run("example_call"), *peer, &host.seen());
    EXPECT_TRUE(host.seen().had_broker.load());
    expect_program_broker_refusal(o);
}

// ---------------------------------------------------------------------------
// 3. A budget smaller than one call: both control and unbrokered direct call
//    are refused before anything reaches the provider
// ---------------------------------------------------------------------------

TEST(CustomNodeProviderAccounting, DirectInvokeBelowMonetaryBudgetIsRefused) {
    const ProgramOptions options{1'000, kGrantedTokens};
    {
        auto       peer = std::make_shared<Peer>();
        Host       host(peer, options);
        const auto o = observe("control llm_call, money below one call", host.run("llm_call"), *peer);
        EXPECT_EQ(o.status, ProgramTerminalStatus::BudgetExhausted);
        EXPECT_EQ(o.failure_code, "P_MONEY_BUDGET");
        EXPECT_EQ(o.transport, 0);
        EXPECT_EQ(o.monetary, 0U);
    }
    auto       peer = std::make_shared<Peer>();
    Host       host(peer, options);
    const auto o = observe("direct invoke_async, money below one call", host.run("direct_call"), *peer, &host.seen());
    expect_program_broker_refusal(o, 1'000U, kGrantedTokens);
}

TEST(CustomNodeProviderAccounting, DirectInvokeBelowModelTokenBudgetIsRefused) {
    const ProgramOptions options{kGrantedMoney, 10};
    {
        auto       peer = std::make_shared<Peer>();
        Host       host(peer, options);
        const auto o = observe("control llm_call, tokens below one call", host.run("llm_call"), *peer);
        EXPECT_EQ(o.status, ProgramTerminalStatus::BudgetExhausted);
        EXPECT_EQ(o.failure_code, "NG.BudgetExhausted");
        EXPECT_EQ(o.transport, 0);
        EXPECT_EQ(o.model_tokens, 0U);
    }
    auto       peer = std::make_shared<Peer>();
    Host       host(peer, options);
    const auto o = observe("direct invoke_async, tokens below one call", host.run("direct_call"), *peer, &host.seen());
    expect_program_broker_refusal(o, kGrantedMoney, 10U);
}

// ---------------------------------------------------------------------------
// 4. Mediated custom node via invoke_provider + broker is charged & bounded
// ---------------------------------------------------------------------------

TEST(CustomNodeProviderAccounting, BrokerPathFromCustomNodeIsCharged) {
    auto       peer = std::make_shared<Peer>();
    Host       host(peer, {});
    const auto o = observe("custom node through invoke_provider + broker", host.run("broker_call"), *peer);
    EXPECT_TRUE(host.seen().had_broker.load());
    EXPECT_EQ(o.status, ProgramTerminalStatus::Completed);
    EXPECT_EQ(o.transport, 1);
    EXPECT_EQ(o.model_tokens, kReplyTokens);
    EXPECT_EQ(o.monetary, kReplyMicro);
    EXPECT_EQ(o.records, 1U);
    EXPECT_EQ(o.remaining_monetary, kGrantedMoney - kReplyMicro);
}

TEST(CustomNodeProviderAccounting, BrokerPathFromCustomNodeBelowMonetaryBudgetIsRefused) {
    auto       peer = std::make_shared<Peer>();
    Host       host(peer, {1'000, kGrantedTokens});
    const auto o = observe("custom node through broker, money below one call", host.run("broker_call"), *peer);
    EXPECT_EQ(o.status, ProgramTerminalStatus::BudgetExhausted);
    EXPECT_EQ(o.failure_code, "P_MONEY_BUDGET");
    EXPECT_EQ(o.transport, 0);
    EXPECT_EQ(o.monetary, 0U);
}

// ---------------------------------------------------------------------------
// 5. Core only, no Program: model-token ceiling and no broker
// ---------------------------------------------------------------------------

struct CoreObserved {
    bool                           threw;
    std::string                    error;
    std::optional<sp::ErrorKind>   provider_error_kind;
    std::optional<sp::RetrySafety> error_retry_safety;
    std::string                    error_reason;
    int                            transport;
    int                            prepare_calls;
    std::optional<std::uint64_t>   accumulated_total;
    std::uint64_t                  charged;
    bool                           budget_exhausted;
};

struct CoreRunOptions {
    std::uint64_t             model_token_budget         = 0;
    bool                      model_token_budget_bounded = false;
    bool                      wrap_prepare               = false;
    std::shared_ptr<Provider> override_provider;
    std::shared_ptr<graph::ProviderCallBroker> broker;
};

CoreObserved run_core_custom(const char* label, const std::string& node_type, const CoreRunOptions& opts) {
    auto peer = std::make_shared<Peer>();
    graph::NodeContext context;
    if (opts.override_provider) {
        context.provider = opts.override_provider;
    } else {
        auto base        = make_provider(peer, priced_client(100));
        context.provider = opts.wrap_prepare
                               ? std::make_shared<CountingPrepareProvider>(std::move(base), peer)
                               : std::move(base);
    }
    context.model                               = std::string(kModel);
    context.provider_controls.max_output_tokens = 200;
    const json definition{{"name", "core_accounting"},
                          {"channels", {{"messages", {{"reducer", "append"}}}}},
                          {"nodes", {{"work", {{"type", node_type}}}}},
                          {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                                                 json{{"from", "work"}, {"to", "__end__"}}})}};
    auto engine = graph::GraphEngine::compile(definition, context);

    auto usage     = std::make_shared<UsageAccumulator>();
    auto exhausted = std::make_shared<std::atomic_bool>(false);
    graph::RunConfig config;
    config.thread_id                  = std::string("core-") + node_type;
    config.input                      = {{"messages", json::array({json{{"role", "user"}, {"content", "question"}}})}};
    config.usage                      = usage;
    config.model_token_budget         = opts.model_token_budget;
    config.model_token_budget_bounded = opts.model_token_budget_bounded;
    config.budget_exhausted           = exhausted;

    graph::RunResources resources;
    resources.provider_call_broker = opts.broker;

    CoreObserved seen{false, {}, std::nullopt, std::nullopt, {}, 0, 0, std::nullopt, 0, false};
    try {
        (void)async::run_sync(engine->run_async(config, {}, std::move(resources)));
    } catch (const graph::NodeExecutionError& error) {
        seen.threw = true;
        seen.error = error.what();
        try {
            if (error.cause()) std::rethrow_exception(error.cause());
        } catch (const ProviderFailure& failure) {
            const auto& err         = std::get<sp::Failure>(*failure.outcome()).error;
            seen.provider_error_kind = err.kind;
            seen.error_retry_safety  = err.retry_safety;
            seen.error_reason        = err.reason;
        } catch (...) {
        }
    } catch (const std::exception& error) {
        seen.threw = true;
        seen.error = error.what();
    }
    seen.transport     = peer->transport.load();
    seen.prepare_calls = peer->prepare_calls.load();
    if (const auto total = usage->snapshot().total) seen.accumulated_total = total->value;
    seen.charged          = usage->authority_snapshot().charged;
    seen.budget_exhausted = exhausted->load();
    std::cout << "[observed] " << label << ": threw=" << seen.threw << " error=\"" << seen.error << "\""
              << " provider_error_kind="
              << (seen.provider_error_kind ? std::to_string(static_cast<int>(*seen.provider_error_kind))
                                           : std::string("none"))
              << " reason=" << seen.error_reason << " transport=" << seen.transport
              << " accumulated.total="
              << (seen.accumulated_total ? std::to_string(*seen.accumulated_total) : std::string("unknown"))
              << " charged=" << seen.charged << " budget_exhausted=" << seen.budget_exhausted << '\n';
    return seen;
}

CoreObserved run_core(const char* label, const std::string& node_type, std::uint64_t model_token_budget) {
    CoreRunOptions opts;
    opts.model_token_budget = model_token_budget;
    return run_core_custom(label, node_type, opts);
}

void register_core_direct_call(const std::shared_ptr<Seen>& seen) {
    graph::NodeFactory::instance().register_type(
        "custom_node_accounting_direct_call",
        [seen](const std::string& name, const json&, const graph::NodeContext& context) {
            return std::make_unique<DirectCall>(name, context, seen);
        });
}

void register_core_broker_call(const std::shared_ptr<Seen>& seen) {
    graph::NodeFactory::instance().register_type(
        "custom_node_accounting_broker_call",
        [seen](const std::string& name, const json&, const graph::NodeContext& context) {
            return std::make_unique<BrokerCall>(name, context, seen);
        });
}

TEST(CustomNodeProviderAccounting, CoreLlmCallUnderTokenCeilingIsCounted) {
    const auto o = run_core("core llm_call, ceiling 1000", "llm_call", 1'000);
    EXPECT_FALSE(o.threw) << o.error;
    EXPECT_EQ(o.transport, 1);
    EXPECT_EQ(o.accumulated_total, kReplyTokens);
    EXPECT_EQ(o.charged, kReplyTokens);
    EXPECT_FALSE(o.budget_exhausted);
}

TEST(CustomNodeProviderAccounting, CoreLlmCallBelowTokenCeilingIsRefused) {
    const auto o = run_core("core llm_call, ceiling 10", "llm_call", 10);
    EXPECT_TRUE(o.threw);
    EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::QuotaExhausted) << o.error;
    EXPECT_EQ(o.transport, 0);
    EXPECT_TRUE(o.budget_exhausted);
}

TEST(CustomNodeProviderAccounting, CoreDirectInvokeUnderTokenCeilingIsRefused) {
    auto seen = std::make_shared<Seen>();
    register_core_direct_call(seen);
    CoreRunOptions opts;
    opts.model_token_budget = 1'000;
    opts.wrap_prepare       = true;
    const auto o = run_core_custom("core direct invoke_async, ceiling 1000", "custom_node_accounting_direct_call", opts);
    EXPECT_EQ(seen->runs.load(), 1);
    EXPECT_FALSE(seen->had_broker.load());
    EXPECT_EQ(seen->model_token_budget.load(), 1'000U);
    EXPECT_TRUE(o.threw);
    EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse) << o.error;
    EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
    EXPECT_EQ(o.error_reason, "neograph.provider.budget_mediation_required");
    EXPECT_EQ(o.transport, 0);
    EXPECT_EQ(o.prepare_calls, 0);
    EXPECT_FALSE(o.accumulated_total.has_value());
    EXPECT_EQ(o.charged, 0U);
    EXPECT_FALSE(o.budget_exhausted);
}

TEST(CustomNodeProviderAccounting, CoreDirectInvokeBelowTokenCeilingIsRefused) {
    auto seen = std::make_shared<Seen>();
    register_core_direct_call(seen);
    const auto o = run_core("core direct invoke_async, ceiling 10", "custom_node_accounting_direct_call", 10);
    EXPECT_TRUE(o.threw);
    EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse) << o.error;
    EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
    EXPECT_EQ(o.error_reason, "neograph.provider.budget_mediation_required");
    EXPECT_EQ(o.transport, 0);
    EXPECT_FALSE(o.accumulated_total.has_value());
    EXPECT_EQ(o.charged, 0U);
    EXPECT_FALSE(o.budget_exhausted);
}

TEST(CustomNodeProviderAccounting, CoreDirectInvokeWithoutCeilingIsCounted) {
    // Generic unbounded Core runs (model_token_budget == 0,
    // !model_token_budget_bounded, no broker) allow direct calls + record_usage.
    auto seen = std::make_shared<Seen>();
    register_core_direct_call(seen);
    const auto o = run_core("core direct invoke_async, no ceiling", "custom_node_accounting_direct_call", 0);
    EXPECT_FALSE(o.threw) << o.error;
    EXPECT_EQ(o.transport, 1);
    EXPECT_EQ(o.accumulated_total, kReplyTokens);
}

// ---------------------------------------------------------------------------
// 6. Edge Cases (#86)
// ---------------------------------------------------------------------------

// Edge Case 1: Bounded Core run via RuntimeInterpositionConsumer::invoke_provider.
TEST(CustomNodeProviderAccounting, EdgeCase1_CoreMediatedCustomNodeHonorsTokenCeiling) {
    auto seen = std::make_shared<Seen>();
    register_core_broker_call(seen);

    const auto ok = run_core("core mediated custom node, ceiling 1000", "custom_node_accounting_broker_call", 1'000);
    EXPECT_FALSE(ok.threw) << ok.error;
    EXPECT_EQ(ok.transport, 1);
    EXPECT_EQ(ok.accumulated_total, kReplyTokens);
    EXPECT_EQ(ok.charged, kReplyTokens);
    EXPECT_FALSE(ok.budget_exhausted);

    const auto refused = run_core("core mediated custom node, ceiling 10", "custom_node_accounting_broker_call", 10);
    EXPECT_TRUE(refused.threw);
    EXPECT_EQ(refused.provider_error_kind, sp::ErrorKind::QuotaExhausted) << refused.error;
    EXPECT_EQ(refused.transport, 0);
    EXPECT_EQ(refused.charged, 0U);
    EXPECT_TRUE(refused.budget_exhausted);
}

// Edge Case 2: All direct Provider entry points (dispatch_async, sync invoke,
// sync dispatch, complete_endpoint, complete_endpoint_async) are refused before
// sending under both a Program broker and a Core token ceiling.
TEST(CustomNodeProviderAccounting, EdgeCase2_AllDirectEntryPointsRefusedUnderBrokerAndTokenBudget) {
    struct CaseSpec {
        const char*      program_node;
        const char*      core_node;
        DirectEntryPoint entry;
        bool             check_zero_prepare;
    };
    const std::vector<CaseSpec> cases = {
        {"direct_dispatch_async", "edge2_dispatch_async", DirectEntryPoint::DispatchAsyncPrepared, false},
        {"direct_invoke_sync", "edge2_invoke_sync", DirectEntryPoint::InvokeSync, true},
        {"direct_dispatch_sync", "edge2_dispatch_sync", DirectEntryPoint::DispatchSyncPrepared, false},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.program_node);
        {
            auto           peer = std::make_shared<Peer>();
            ProgramOptions opts;
            opts.wrap_prepare = c.check_zero_prepare;
            Host       host(peer, opts);
            const auto o = observe(c.program_node, host.run(c.program_node), *peer, &host.seen());
            expect_program_broker_refusal(o);
            if (c.check_zero_prepare) EXPECT_EQ(peer->prepare_calls.load(), 0);
        }
        {
            auto seen = std::make_shared<Seen>();
            graph::NodeFactory::instance().register_type(
                c.core_node, [seen, entry = c.entry](const std::string& name, const json&,
                                                     const graph::NodeContext& context) {
                    return std::make_unique<DirectEntryNode>(name, context, seen, entry);
                });
            CoreRunOptions opts;
            opts.model_token_budget = 1'000;
            opts.wrap_prepare       = c.check_zero_prepare;
            const auto o            = run_core_custom(c.core_node, c.core_node, opts);
            EXPECT_TRUE(o.threw);
            EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse);
            EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
            EXPECT_EQ(o.error_reason, "neograph.provider.budget_mediation_required");
            EXPECT_EQ(o.transport, 0);
            if (c.check_zero_prepare) EXPECT_EQ(o.prepare_calls, 0);
        }
    }

#ifdef NEOGRAPH_TESTS_HAVE_ENDPOINT_PEER
    const std::vector<CaseSpec> endpoint_cases = {
        {"direct_ep_sync_req", "edge2_ep_sync_req", DirectEntryPoint::CompleteEndpointSyncRequest, true},
        {"direct_ep_sync_prep", "edge2_ep_sync_prep", DirectEntryPoint::CompleteEndpointSyncPrepared, false},
        {"direct_ep_async_req", "edge2_ep_async_req", DirectEntryPoint::CompleteEndpointAsyncRequest, true},
        {"direct_ep_async_prep", "edge2_ep_async_prep", DirectEntryPoint::CompleteEndpointAsyncPrepared, false},
    };
    for (const auto& c : endpoint_cases) {
        SCOPED_TRACE(c.program_node);
        {
            neograph::test::wire::Peer wire_peer(test::endpoints::embedding_body());
            auto                       ep_provider = test::endpoints::provider_at(wire_peer.origin());
            auto                       peer        = std::make_shared<Peer>();
            ProgramOptions             opts;
            opts.override_provider =
                c.check_zero_prepare
                    ? std::static_pointer_cast<Provider>(
                          std::make_shared<CountingPrepareProvider>(ep_provider, peer))
                    : std::static_pointer_cast<Provider>(ep_provider);
            Host       host(peer, std::move(opts));
            const auto o = observe(c.program_node, host.run(c.program_node), *peer, &host.seen());
            expect_program_broker_refusal(o);
            EXPECT_EQ(wire_peer.state->entered, 0U);
            if (c.check_zero_prepare) EXPECT_EQ(peer->prepare_calls.load(), 0);
        }
        {
            neograph::test::wire::Peer wire_peer(test::endpoints::embedding_body());
            auto                       ep_provider = test::endpoints::provider_at(wire_peer.origin());
            auto                       seen        = std::make_shared<Seen>();
            graph::NodeFactory::instance().register_type(
                c.core_node, [seen, entry = c.entry](const std::string& name, const json&,
                                                     const graph::NodeContext& context) {
                    return std::make_unique<DirectEntryNode>(name, context, seen, entry);
                });
            CoreRunOptions opts;
            opts.model_token_budget = 1'000;
            opts.override_provider  = ep_provider;
            const auto o            = run_core_custom(c.core_node, c.core_node, opts);
            EXPECT_TRUE(o.threw);
            EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse);
            EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
            EXPECT_EQ(o.error_reason, "neograph.provider.budget_mediation_required");
            EXPECT_EQ(wire_peer.state->entered, 0U);
        }
    }
#endif
}

// Edge Case 3: Resuming after an internal co_await OR after a mediated call
// in the same node still rejects a subsequent direct Provider call.
TEST(CustomNodeProviderAccounting, EdgeCase3_PostAwaitAndPostMediatedDirectCallStillRefused) {
    {
        auto       peer = std::make_shared<Peer>();
        Host       host(peer, {});
        const auto o = observe("post-co_await direct", host.run("post_await_direct"), *peer, &host.seen());
        expect_program_broker_refusal(o);
    }
    {
        auto       peer = std::make_shared<Peer>();
        Host       host(peer, {});
        const auto o = observe("mediated then direct", host.run("mediated_then_direct"), *peer, &host.seen());
        EXPECT_EQ(o.status, ProgramTerminalStatus::Failed);
        EXPECT_EQ(o.failure_code, "NG.ConfigError");
        // Only the mediated call hit transport and settled; the trailing direct call was blocked.
        EXPECT_EQ(o.transport, 1);
        EXPECT_EQ(host.seen().last_error_kind, sp::ErrorKind::Misuse);
        EXPECT_EQ(host.seen().last_retry_safety, sp::RetrySafety::NotSent);
        EXPECT_EQ(host.seen().last_error_reason, "neograph.provider.broker_required");
    }
    {
        auto seen = std::make_shared<Seen>();
        graph::NodeFactory::instance().register_type(
            "edge3_core_mediated_then_direct",
            [seen](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<PostAwaitThenDirectNode>(name, context, seen, true);
            });
        const auto o = run_core("core mediated then direct", "edge3_core_mediated_then_direct", 1'000);
        EXPECT_TRUE(o.threw);
        EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse);
        EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
        EXPECT_EQ(o.error_reason, "neograph.provider.budget_mediation_required");
        EXPECT_EQ(o.transport, 1);
        EXPECT_EQ(o.accumulated_total, kReplyTokens);
    }
}

// Edge Case 4: Bypass attempts (null broker, fake user-constructed broker, or
// forged ProviderCallIdentity in a bounded Core run) are refused before dispatch.
TEST(CustomNodeProviderAccounting, EdgeCase4_BypassAndForgeryAttemptsRefused) {
    {
        auto       peer = std::make_shared<Peer>();
        Host       host(peer, {});
        const auto o = observe("omitted broker", host.run("omitted_broker_call"), *peer, &host.seen());
        expect_program_broker_refusal(o);
    }
    {
        auto       peer = std::make_shared<Peer>();
        Host       host(peer, {});
        const auto o = observe("fake broker", host.run("fake_broker_call"), *peer, &host.seen());
        expect_program_broker_refusal(o);
    }

    const std::vector<std::pair<const char*, IdentityForgery>> forgeries = {
        {"edge4_forged_usage", IdentityForgery::FakeUsage},
        {"edge4_forged_zero_ceiling", IdentityForgery::ZeroCeiling},
        {"edge4_forged_inflated_ceiling", IdentityForgery::InflatedCeiling},
    };
    for (const auto& [node_name, forgery] : forgeries) {
        SCOPED_TRACE(node_name);
        auto seen = std::make_shared<Seen>();
        graph::NodeFactory::instance().register_type(
            node_name,
            [seen, forgery = forgery](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<ForgedIdentityNode>(name, context, seen, forgery);
            });
        const auto o = run_core(node_name, node_name, 10);
        EXPECT_TRUE(o.threw);
        EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse) << o.error;
        EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
        EXPECT_EQ(o.error_reason, "neograph.provider.budget_mediation_required");
        EXPECT_EQ(o.transport, 0);
        EXPECT_EQ(o.charged, 0U);
    }
    {
        auto seen = std::make_shared<Seen>();
        graph::NodeFactory::instance().register_type(
            "edge4_seal_observation_forgery",
            [seen](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<SealObservationForgeryNode>(name, context, seen);
            });
        const auto o = run_core("seal_observation forgery", "edge4_seal_observation_forgery", 10);
        EXPECT_TRUE(o.threw);
        EXPECT_EQ(o.transport, 0);
        EXPECT_EQ(o.charged, 0U);
    }
}

// Edge Case 5: Streaming mode succeeds via invoke_provider and is refused directly.
TEST(CustomNodeProviderAccounting, EdgeCase5_StreamingModeMediatedVsDirect) {
    {
        auto       peer = std::make_shared<Peer>();
        Host       host(peer, {});
        const auto o = observe("mediated stream", host.run("broker_stream_call"), *peer, &host.seen());
        EXPECT_EQ(o.status, ProgramTerminalStatus::Completed);
        EXPECT_EQ(o.transport, 1);
        EXPECT_EQ(o.model_tokens, kReplyTokens);
        EXPECT_EQ(o.monetary, kReplyMicro);
        EXPECT_EQ(o.records, 1U);
        std::lock_guard lock(peer->mutex);
        EXPECT_EQ(peer->last_mode, ProviderMode::Stream);
    }
    {
        auto       peer = std::make_shared<Peer>();
        Host       host(peer, {});
        const auto o = observe("direct stream", host.run("direct_stream_call"), *peer, &host.seen());
        expect_program_broker_refusal(o);
    }
}

#ifdef NEOGRAPH_TESTS_HAVE_SQLITE
// Edge Case 6: Durable SQLiteProgramProviderCallJournal records mediated calls
// and sees zero journal entries for rejected direct custom-node calls.
TEST(CustomNodeProviderAccounting, EdgeCase6_SqliteProviderJournalRecordsMediatedAndRejectsDirect) {
    const auto count_journal_rows = [](const std::string& db_path) {
        sqlite3* db = nullptr;
        if (sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            if (db) sqlite3_close_v2(db);
            throw std::runtime_error("cannot open provider journal db");
        }
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> guard(db, sqlite3_close_v2);
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT state FROM ng_program_provider_calls", -1, &stmt, nullptr) != SQLITE_OK)
            throw std::runtime_error(sqlite3_errmsg(db));
        const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> sguard(stmt, sqlite3_finalize);
        std::vector<std::string> states;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const auto* txt = sqlite3_column_text(stmt, 0);
            states.emplace_back(txt ? reinterpret_cast<const char*>(txt) : "");
        }
        return states;
    };

    {
        graph::test_support::UniqueTempDir dir("neograph-custom-node-journal-ok-");
        auto                               peer = std::make_shared<Peer>();
        ProgramOptions                     opts;
        opts.sqlite_dir = dir.path().string();
        Host       host(peer, opts);
        const auto o = observe("sqlite broker_call", host.run("broker_call", "run-sql-ok"), *peer, &host.seen());
        EXPECT_EQ(o.status, ProgramTerminalStatus::Completed);
        EXPECT_EQ(o.transport, 1);
        EXPECT_EQ(o.model_tokens, kReplyTokens);
        const auto states = count_journal_rows((dir.path() / "provider.sqlite").string());
        ASSERT_EQ(states.size(), 1U);
        EXPECT_EQ(states[0], "succeeded");
    }
    {
        graph::test_support::UniqueTempDir dir("neograph-custom-node-journal-direct-");
        auto                               peer = std::make_shared<Peer>();
        ProgramOptions                     opts;
        opts.sqlite_dir = dir.path().string();
        Host       host(peer, opts);
        const auto o = observe("sqlite direct_call", host.run("direct_call", "run-sql-bad"), *peer, &host.seen());
        expect_program_broker_refusal(o);
        const auto states = count_journal_rows((dir.path() / "provider.sqlite").string());
        EXPECT_TRUE(states.empty());
    }
}
#endif

// Edge Case 7: Zero-token bounded grant (`model_token_budget = 0`,
// `model_token_budget_bounded = true`): direct calls get Misuse, mediated chat
// gets QuotaExhausted (0 transport), and mediated endpoint calls succeed.
TEST(CustomNodeProviderAccounting, EdgeCase7_ZeroTokenBoundedGrantBehavior) {
    {
        auto seen = std::make_shared<Seen>();
        register_core_direct_call(seen);
        CoreRunOptions opts;
        opts.model_token_budget         = 0;
        opts.model_token_budget_bounded = true;
        const auto o                    = run_core_custom("zero bounded direct", "custom_node_accounting_direct_call", opts);
        EXPECT_TRUE(o.threw);
        EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse);
        EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
        EXPECT_EQ(o.error_reason, "neograph.provider.budget_mediation_required");
        EXPECT_EQ(o.transport, 0);
        EXPECT_FALSE(o.budget_exhausted);
    }
    {
        auto seen = std::make_shared<Seen>();
        register_core_broker_call(seen);
        CoreRunOptions opts;
        opts.model_token_budget         = 0;
        opts.model_token_budget_bounded = true;
        const auto o                    = run_core_custom("zero bounded mediated chat", "custom_node_accounting_broker_call", opts);
        EXPECT_TRUE(o.threw);
        EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::QuotaExhausted);
        EXPECT_EQ(o.transport, 0);
        EXPECT_TRUE(o.budget_exhausted);
    }
#ifdef NEOGRAPH_TESTS_HAVE_ENDPOINT_PEER
    {
        neograph::test::wire::Peer wire_peer(test::endpoints::embedding_body());
        auto                       ep_provider = test::endpoints::provider_at(wire_peer.origin());
        auto                       seen        = std::make_shared<Seen>();
        graph::NodeFactory::instance().register_type(
            "edge7_mediated_endpoint",
            [seen](const std::string& name, const json&, const graph::NodeContext& context) {
                return std::make_unique<MediatedEndpointNode>(name, context, seen);
            });
        CoreRunOptions opts;
        opts.model_token_budget         = 0;
        opts.model_token_budget_bounded = true;
        opts.override_provider          = ep_provider;
        const auto o                    = run_core_custom("zero bounded mediated endpoint", "edge7_mediated_endpoint", opts);
        EXPECT_FALSE(o.threw) << o.error;
        EXPECT_EQ(wire_peer.state->entered, 1U);
    }
#endif
}

// Edge Case 8: Concurrent runs sharing one GraphEngine instance (brokered,
// bounded Core, and unbounded Core) must not bleed thread-local mediation state.
TEST(CustomNodeProviderAccounting, EdgeCase8_ConcurrentSharedEngineNoTlsBleed) {
    graph::NodeFactory::instance().register_type(
        "edge8_dual_mode_node",
        [](const std::string& name, const json&, const graph::NodeContext& context) {
            return std::make_unique<DualModeNode>(name, context);
        });
    auto peer = std::make_shared<Peer>();
    graph::NodeContext context;
    context.provider                               = make_provider(peer, priced_client(100));
    context.model                                  = std::string(kModel);
    context.provider_controls.max_output_tokens    = 200;
    const json definition{
        {"name", "shared_engine_concurrency"},
        {"channels", {{"messages", {{"reducer", "append"}}}, {"mode", {{"reducer", "overwrite"}, {"initial", "direct"}}}}},
        {"nodes", {{"work", {{"type", "edge8_dual_mode_node"}}}}},
        {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                               json{{"from", "work"}, {"to", "__end__"}}})}};
    auto shared_engine = std::shared_ptr<graph::GraphEngine>(graph::GraphEngine::compile(definition, context));

    class PassthroughBroker final : public graph::ProviderCallBroker {
    public:
        asio::awaitable<sp::runtime::Result> invoke(
            graph::ProviderCallIdentity, std::shared_ptr<Provider> provider, ProviderRequest request) override {
            co_return co_await provider->invoke_async(std::move(request));
        }
    };
    auto broker = std::make_shared<PassthroughBroker>();

    constexpr int kRounds = 12;
    auto run_brokered_lane = [&] {
        for (int i = 0; i < kRounds; ++i) {
            {
                graph::RunConfig cfg;
                cfg.thread_id = "lane-broker-direct-" + std::to_string(i);
                cfg.input     = {{"messages", json::array({json{{"role", "user"}, {"content", "q"}}})},
                                 {"mode", "direct"}};
                graph::RunResources res;
                res.provider_call_broker = broker;
                bool threw_broker        = false;
                try {
                    (void)async::run_sync(shared_engine->run_async(cfg, {}, res));
                } catch (const graph::NodeExecutionError& err) {
                    try {
                        if (err.cause()) std::rethrow_exception(err.cause());
                    } catch (const ProviderFailure& pf) {
                        const auto& e = std::get<sp::Failure>(*pf.outcome()).error;
                        threw_broker  = (e.kind == sp::ErrorKind::Misuse &&
                                        e.reason == "neograph.provider.broker_required");
                    } catch (...) {
                    }
                }
                if (!threw_broker) return false;
            }
            {
                graph::RunConfig cfg;
                cfg.thread_id = "lane-broker-med-" + std::to_string(i);
                cfg.input     = {{"messages", json::array({json{{"role", "user"}, {"content", "q"}}})},
                                 {"mode", "mediated"}};
                graph::RunResources res;
                res.provider_call_broker = broker;
                const auto result        = async::run_sync(shared_engine->run_async(cfg, {}, res));
                if (result.output.is_null()) return false;
            }
        }
        return true;
    };

    auto run_bounded_lane = [&] {
        for (int i = 0; i < kRounds; ++i) {
            {
                auto usage     = std::make_shared<UsageAccumulator>();
                auto exhausted = std::make_shared<std::atomic_bool>(false);
                graph::RunConfig cfg;
                cfg.thread_id          = "lane-bounded-direct-" + std::to_string(i);
                cfg.input              = {{"messages", json::array({json{{"role", "user"}, {"content", "q"}}})},
                                          {"mode", "direct"}};
                cfg.usage              = usage;
                cfg.model_token_budget = 1'000;
                cfg.budget_exhausted   = exhausted;
                bool threw_budget      = false;
                try {
                    (void)shared_engine->run(cfg);
                } catch (const graph::NodeExecutionError& err) {
                    try {
                        if (err.cause()) std::rethrow_exception(err.cause());
                    } catch (const ProviderFailure& pf) {
                        const auto& e = std::get<sp::Failure>(*pf.outcome()).error;
                        threw_budget  = (e.kind == sp::ErrorKind::Misuse &&
                                        e.reason == "neograph.provider.budget_mediation_required");
                    } catch (...) {
                    }
                }
                if (!threw_budget || exhausted->load()) return false;
            }
            {
                auto usage     = std::make_shared<UsageAccumulator>();
                auto exhausted = std::make_shared<std::atomic_bool>(false);
                graph::RunConfig cfg;
                cfg.thread_id          = "lane-bounded-med-" + std::to_string(i);
                cfg.input              = {{"messages", json::array({json{{"role", "user"}, {"content", "q"}}})},
                                          {"mode", "mediated"}};
                cfg.usage              = usage;
                cfg.model_token_budget = 1'000;
                cfg.budget_exhausted   = exhausted;
                (void)shared_engine->run(cfg);
                if (usage->authority_snapshot().charged != kReplyTokens) return false;
            }
        }
        return true;
    };

    auto run_unbounded_lane = [&] {
        for (int i = 0; i < kRounds; ++i) {
            auto usage = std::make_shared<UsageAccumulator>();
            graph::RunConfig cfg;
            cfg.thread_id = "lane-unbounded-direct-" + std::to_string(i);
            cfg.input     = {{"messages", json::array({json{{"role", "user"}, {"content", "q"}}})},
                             {"mode", "direct"}};
            cfg.usage     = usage;
            (void)shared_engine->run(cfg);
            const auto total = usage->snapshot().total;
            if (!total || total->value != kReplyTokens) return false;
        }
        return true;
    };

    auto f1 = std::async(std::launch::async, run_brokered_lane);
    auto f2 = std::async(std::launch::async, run_bounded_lane);
    auto f3 = std::async(std::launch::async, run_unbounded_lane);
    EXPECT_TRUE(f1.get());
    EXPECT_TRUE(f2.get());
    EXPECT_TRUE(f3.get());
}

// Regression (Defect 1a): Invoking the active broker with forged
// ProviderCallIdentity budget fields must be refused BEFORE entering the inner
// Program broker or sending transport.
TEST(CustomNodeProviderAccounting, EdgeCase9_BrokeredForgedIdentityRefusedBeforeInnerBroker) {
    for (int idx = 0; idx < 6; ++idx) {
        SCOPED_TRACE(idx);
        auto       peer = std::make_shared<Peer>();
        Host       host(peer, {});
        const auto o = observe("forged broker identity",
                               host.run("edge9_broker_forgery_" + std::to_string(idx)),
                               *peer, &host.seen());
        expect_program_broker_refusal(o);
    }

    struct CountingBroker final : public graph::ProviderCallBroker {
        std::atomic<int> calls{0};
        asio::awaitable<sp::runtime::Result> invoke(
            graph::ProviderCallIdentity, std::shared_ptr<Provider> provider, ProviderRequest request) override {
            ++calls;
            co_return co_await provider->invoke_async(std::move(request));
        }
    };
    struct CoreBrokerForgeryNode final : public graph::GraphNode {
        CoreBrokerForgeryNode(std::string name, const graph::NodeContext& ctx, std::shared_ptr<Seen> seen)
            : name_(std::move(name)), provider_(ctx.provider), model_(ctx.model),
              controls_(ctx.provider_controls), seen_(std::move(seen)) {}
        std::string get_name() const override { return name_; }
        asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
            auto req      = make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_);
            auto identity = graph::make_provider_call_identity(in.ctx, name_);
            identity.usage = std::make_shared<UsageAccumulator>();
            auto out      = co_await graph::provider_call_broker(in.ctx)->invoke(
                std::move(identity), provider_, std::move(req));
            seen_->note_outcome(out);
            outcome_or_throw(out);
            co_return graph::NodeOutput{};
        }
        std::string               name_;
        std::shared_ptr<Provider> provider_;
        std::string               model_;
        ProviderControls          controls_;
        std::shared_ptr<Seen>     seen_;
    };
    auto seen = std::make_shared<Seen>();
    graph::NodeFactory::instance().register_type(
        "edge9_core_broker_forgery",
        [seen](const std::string& name, const json&, const graph::NodeContext& ctx) {
            return std::make_unique<CoreBrokerForgeryNode>(name, ctx, seen);
        });
    auto           broker = std::make_shared<CountingBroker>();
    CoreRunOptions opts;
    opts.broker             = broker;
    opts.model_token_budget = 1'000;
    const auto o            = run_core_custom("core forged broker identity", "edge9_core_broker_forgery", opts);
    EXPECT_TRUE(o.threw);
    EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse);
    EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
    EXPECT_EQ(o.error_reason, "neograph.provider.broker_required");
    EXPECT_EQ(broker->calls.load(), 0);
    EXPECT_EQ(o.transport, 0);
}

// Regression (Defect 1b): A stashed AuthorizingProviderCallBroker from one run
// cannot be replayed in another run (brokered with a different broker, or
// bounded without a broker).
TEST(CustomNodeProviderAccounting, EdgeCase10_StashedAuthorizingBrokerCrossRunRefused) {
    struct CountingBroker final : public graph::ProviderCallBroker {
        std::atomic<int> calls{0};
        asio::awaitable<sp::runtime::Result> invoke(
            graph::ProviderCallIdentity, std::shared_ptr<Provider> provider, ProviderRequest request) override {
            ++calls;
            co_return co_await provider->invoke_async(std::move(request));
        }
    };
    struct StashHolder {
        std::shared_ptr<graph::ProviderCallBroker> stashed;
    };
    struct CaptureBrokerNode final : public graph::GraphNode {
        CaptureBrokerNode(std::string name, const graph::NodeContext& ctx, std::shared_ptr<StashHolder> holder)
            : name_(std::move(name)), provider_(ctx.provider), model_(ctx.model),
              controls_(ctx.provider_controls), holder_(std::move(holder)) {}
        std::string get_name() const override { return name_; }
        asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
            holder_->stashed = graph::provider_call_broker(in.ctx);
            co_return graph::NodeOutput{};
        }
        std::string                  name_;
        std::shared_ptr<Provider>    provider_;
        std::string                  model_;
        ProviderControls             controls_;
        std::shared_ptr<StashHolder> holder_;
    };
    struct ReplayStashedNode final : public graph::GraphNode {
        ReplayStashedNode(std::string name, const graph::NodeContext& ctx, std::shared_ptr<StashHolder> holder)
            : name_(std::move(name)), provider_(ctx.provider), model_(ctx.model),
              controls_(ctx.provider_controls), holder_(std::move(holder)) {}
        std::string get_name() const override { return name_; }
        asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
            auto req = make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_);
            auto out = co_await holder_->stashed->invoke(
                graph::make_provider_call_identity(in.ctx, name_), provider_, std::move(req));
            outcome_or_throw(out);
            co_return graph::NodeOutput{};
        }
        std::string                  name_;
        std::shared_ptr<Provider>    provider_;
        std::string                  model_;
        ProviderControls             controls_;
        std::shared_ptr<StashHolder> holder_;
    };

    auto holder = std::make_shared<StashHolder>();
    graph::NodeFactory::instance().register_type(
        "edge10_capture_broker",
        [holder](const std::string& name, const json&, const graph::NodeContext& ctx) {
            return std::make_unique<CaptureBrokerNode>(name, ctx, holder);
        });
    graph::NodeFactory::instance().register_type(
        "edge10_replay_stashed",
        [holder](const std::string& name, const json&, const graph::NodeContext& ctx) {
            return std::make_unique<ReplayStashedNode>(name, ctx, holder);
        });

    auto broker_a = std::make_shared<CountingBroker>();
    {
        CoreRunOptions opts;
        opts.broker = broker_a;
        const auto o = run_core_custom("capture authorizing broker", "edge10_capture_broker", opts);
        EXPECT_FALSE(o.threw) << o.error;
        ASSERT_NE(holder->stashed, nullptr);
    }
    {
        auto           broker_b = std::make_shared<CountingBroker>();
        CoreRunOptions opts;
        opts.broker             = broker_b;
        opts.model_token_budget = 1'000;
        const auto o            = run_core_custom("replay stashed broker under other broker", "edge10_replay_stashed", opts);
        EXPECT_TRUE(o.threw);
        EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse);
        EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
        EXPECT_EQ(o.error_reason, "neograph.provider.broker_required");
        EXPECT_EQ(broker_a->calls.load(), 0);
        EXPECT_EQ(broker_b->calls.load(), 0);
        EXPECT_EQ(o.transport, 0);
    }
    {
        CoreRunOptions opts;
        opts.model_token_budget = 1'000;
        const auto o            = run_core_custom("replay stashed broker under bounded Core", "edge10_replay_stashed", opts);
        EXPECT_TRUE(o.threw);
        EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse);
        EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
        EXPECT_EQ(o.error_reason, "neograph.provider.budget_mediation_required");
        EXPECT_EQ(broker_a->calls.load(), 0);
        EXPECT_EQ(o.transport, 0);
    }
    {
        CoreRunOptions opts;
        opts.model_token_budget         = 0;
        opts.model_token_budget_bounded = false;
        const auto o                    = run_core_custom(
            "replay stashed broker under unbounded Core", "edge10_replay_stashed", opts);
        EXPECT_TRUE(o.threw);
        EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse);
        EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
        EXPECT_EQ(o.error_reason, "neograph.provider.broker_required");
        EXPECT_EQ(broker_a->calls.load(), 0);
        EXPECT_EQ(o.transport, 0);
    }
    {
        auto peer = std::make_shared<Peer>();
        auto prov = make_provider(peer, priced_client(100));
        sp::Message outside_msg;
        outside_msg.role = sp::Role::User;
        outside_msg.parts.emplace_back(sp::Text{"outside-run"});
        auto req  = make_provider_request(
            *prov, std::string(kModel),
            std::vector<sp::Message>{std::move(outside_msg)}, {}, {});
        graph::ProviderCallIdentity identity;
        identity.owner_scope = kOwner;
        identity.run_id      = "edge10-outside-run";
        identity.thread_id   = "edge10-outside-thread";
        identity.task_id     = "edge10-outside-task";
        identity.node_name   = "edge10_replay_stashed";
        const auto out = async::run_sync(
            holder->stashed->invoke(std::move(identity), prov, std::move(req)));
        ASSERT_TRUE(out != nullptr);
        const auto* failed = std::get_if<sp::Failure>(out.get());
        ASSERT_NE(failed, nullptr);
        EXPECT_EQ(failed->error.kind, sp::ErrorKind::Misuse);
        EXPECT_EQ(failed->error.retry_safety, sp::RetrySafety::NotSent);
        EXPECT_EQ(failed->error.reason, "neograph.provider.broker_required");
        EXPECT_EQ(broker_a->calls.load(), 0);
        EXPECT_EQ(peer->transport.load(), 0);
    }
}

// Regression (Defect 2): Neither mid-run seal_observation() from an earlier
// node nor a caller-supplied pre-sealed RunConfig::usage can bypass a generic
// Core run's model-token budget.
TEST(CustomNodeProviderAccounting, EdgeCase11_SealObservationForgeryCannotBypassCoreBudget) {
    struct SealerNode final : public graph::GraphNode {
        explicit SealerNode(std::string name) : name_(std::move(name)) {}
        std::string get_name() const override { return name_; }
        asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
            if (in.ctx.usage) in.ctx.usage->seal_observation();
            co_return graph::NodeOutput{};
        }
        std::string name_;
    };
    graph::NodeFactory::instance().register_type(
        "edge11_sealer_node",
        [](const std::string& name, const json&, const graph::NodeContext&) {
            return std::make_unique<SealerNode>(name);
        });
    auto seen = std::make_shared<Seen>();
    register_core_broker_call(seen);

    // Part A: Multi-node seal_observation forgery in a bounded Core graph.
    {
        auto               peer = std::make_shared<Peer>();
        graph::NodeContext context;
        context.provider                            = make_provider(peer, priced_client(100));
        context.model                               = std::string(kModel);
        context.provider_controls.max_output_tokens = 200;
        const json def{
            {"name", "edge11_multi_node_seal"},
            {"channels", {{"messages", {{"reducer", "append"}}}}},
            {"nodes",
             {{"sealer", {{"type", "edge11_sealer_node"}}},
              {"caller", {{"type", "custom_node_accounting_broker_call"}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "sealer"}},
                                   json{{"from", "sealer"}, {"to", "caller"}},
                                   json{{"from", "caller"}, {"to", "__end__"}}})}};
        auto             engine = graph::GraphEngine::compile(def, context);
        auto             usage  = std::make_shared<UsageAccumulator>();
        graph::RunConfig cfg;
        cfg.thread_id          = "edge11-multi-node";
        cfg.input              = {{"messages", json::array({json{{"role", "user"}, {"content", "question"}}})}};
        cfg.usage              = usage;
        cfg.model_token_budget = 10;
        EXPECT_THROW((void)engine->run(cfg), std::exception);
        EXPECT_EQ(peer->transport.load(), 0);
        EXPECT_EQ(usage->authority_snapshot().charged, 0U);
    }
    // Part B: Pre-sealed RunConfig::usage on a generic bounded Core run.
    {
        auto               peer = std::make_shared<Peer>();
        graph::NodeContext context;
        context.provider                            = make_provider(peer, priced_client(100));
        context.model                               = std::string(kModel);
        context.provider_controls.max_output_tokens = 200;
        const json def{
            {"name", "edge11_pre_sealed_core"},
            {"channels", {{"messages", {{"reducer", "append"}}}}},
            {"nodes", {{"caller", {{"type", "custom_node_accounting_broker_call"}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "caller"}},
                                   json{{"from", "caller"}, {"to", "__end__"}}})}};
        auto             engine = graph::GraphEngine::compile(def, context);
        auto             usage  = std::make_shared<UsageAccumulator>();
        usage->seal_observation();
        graph::RunConfig cfg;
        cfg.thread_id          = "edge11-pre-sealed";
        cfg.input              = {{"messages", json::array({json{{"role", "user"}, {"content", "question"}}})}};
        cfg.usage              = usage;
        cfg.model_token_budget = 10;
        EXPECT_THROW((void)engine->run(cfg), std::exception);
        EXPECT_EQ(peer->transport.load(), 0);
        EXPECT_EQ(usage->authority_snapshot().charged, 0U);
    }
}

// Regression (Defect 3): Provider::dispatch_budgeted_async requires a single-use
// ProviderBudgetClaim whose reserved request digest and endpoint kind match the
// dispatched request.
TEST(CustomNodeProviderAccounting, EdgeCase12_DispatchBudgetedClaimRequestBindingAndSingleUse) {
    struct ClaimReplayNode final : public graph::GraphNode {
        ClaimReplayNode(std::string name, const graph::NodeContext& ctx, std::shared_ptr<Seen> seen)
            : name_(std::move(name)), provider_(ctx.provider), model_(ctx.model),
              controls_(ctx.provider_controls), seen_(std::move(seen)) {}
        std::string get_name() const override { return name_; }
        asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
            auto prep1 = provider_->prepare(
                make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_));
            auto prep2 = provider_->prepare(
                make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_));
            auto claim = reserve_provider_dispatch(
                prep1,
                ProviderDispatchBudget{in.ctx.usage, in.ctx.model_token_budget, in.ctx.budget_exhausted,
                                       in.ctx.budget_cancel_token, in.ctx.managed_budget_lease,
                                       in.ctx.managed_budget_store, {}, in.ctx.model_token_budget_bounded});
            claim.mark_dispatched();
            auto first = co_await provider_->dispatch_budgeted_async(std::move(prep1), claim);
            outcome_or_throw(first);
            auto second = co_await provider_->dispatch_budgeted_async(std::move(prep2), claim);
            seen_->note_outcome(second);
            outcome_or_throw(second);
            co_return graph::NodeOutput{};
        }
        std::string               name_;
        std::shared_ptr<Provider> provider_;
        std::string               model_;
        ProviderControls          controls_;
        std::shared_ptr<Seen>     seen_;
    };
    struct SwapRequestNode final : public graph::GraphNode {
        SwapRequestNode(std::string name, const graph::NodeContext& ctx, std::shared_ptr<Seen> seen)
            : name_(std::move(name)), provider_(ctx.provider), model_(ctx.model),
              controls_(ctx.provider_controls), seen_(std::move(seen)) {}
        std::string get_name() const override { return name_; }
        asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
            auto prep_reserved = provider_->prepare(
                make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_));
            auto alt_msgs = in.state.get_provider_messages();
            sp::Message extra_msg;
            extra_msg.role = sp::Role::User;
            extra_msg.parts.emplace_back(sp::Text{"swapped-payload"});
            alt_msgs.push_back(std::move(extra_msg));
            auto prep_swapped = provider_->prepare(
                make_provider_request(*provider_, model_, std::move(alt_msgs), {}, controls_));
            auto claim = reserve_provider_dispatch(
                prep_reserved,
                ProviderDispatchBudget{in.ctx.usage, in.ctx.model_token_budget, in.ctx.budget_exhausted,
                                       in.ctx.budget_cancel_token, in.ctx.managed_budget_lease,
                                       in.ctx.managed_budget_store, {}, in.ctx.model_token_budget_bounded});
            claim.mark_dispatched();
            auto out = co_await provider_->dispatch_budgeted_async(std::move(prep_swapped), claim);
            seen_->note_outcome(out);
            outcome_or_throw(out);
            co_return graph::NodeOutput{};
        }
        std::string               name_;
        std::shared_ptr<Provider> provider_;
        std::string               model_;
        ProviderControls          controls_;
        std::shared_ptr<Seen>     seen_;
    };

    auto seen = std::make_shared<Seen>();
    graph::NodeFactory::instance().register_type(
        "edge12_replay_claim",
        [seen](const std::string& name, const json&, const graph::NodeContext& ctx) {
            return std::make_unique<ClaimReplayNode>(name, ctx, seen);
        });
    graph::NodeFactory::instance().register_type(
        "edge12_swap_request",
        [seen](const std::string& name, const json&, const graph::NodeContext& ctx) {
            return std::make_unique<SwapRequestNode>(name, ctx, seen);
        });
    {
        const auto o = run_core("replay same budgeted claim", "edge12_replay_claim", 5'000);
        EXPECT_TRUE(o.threw);
        EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse);
        EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
        EXPECT_EQ(o.error_reason, "neograph.provider.budget_mediation_required");
        EXPECT_EQ(o.transport, 1);
    }
    {
        const auto o = run_core("swap request under budgeted claim", "edge12_swap_request", 5'000);
        EXPECT_TRUE(o.threw);
        EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse);
        EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
        EXPECT_EQ(o.error_reason, "neograph.provider.budget_mediation_required");
        EXPECT_EQ(o.transport, 0);
    }
#ifdef NEOGRAPH_TESTS_HAVE_ENDPOINT_PEER
    {
        struct EndpointClaimChatSwapNode final : public graph::GraphNode {
            EndpointClaimChatSwapNode(std::string name, const graph::NodeContext& ctx, std::shared_ptr<Seen> seen)
                : name_(std::move(name)), provider_(ctx.provider), model_(ctx.model),
                  controls_(ctx.provider_controls), seen_(std::move(seen)) {}
            std::string get_name() const override { return name_; }
            asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
                auto prep_ep = provider_->prepare(make_endpoint_request(sample_embed()));
                auto prep_chat = provider_->prepare(
                    make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_));
                auto claim = reserve_provider_dispatch(
                    prep_ep,
                    ProviderDispatchBudget{in.ctx.usage, in.ctx.model_token_budget, in.ctx.budget_exhausted,
                                           in.ctx.budget_cancel_token, in.ctx.managed_budget_lease,
                                           in.ctx.managed_budget_store, {}, in.ctx.model_token_budget_bounded});
                claim.mark_dispatched();
                auto out = co_await provider_->dispatch_budgeted_async(std::move(prep_chat), claim);
                seen_->note_outcome(out);
                outcome_or_throw(out);
                co_return graph::NodeOutput{};
            }
            std::string               name_;
            std::shared_ptr<Provider> provider_;
            std::string               model_;
            ProviderControls          controls_;
            std::shared_ptr<Seen>     seen_;
        };
        neograph::test::wire::Peer wire_peer(test::endpoints::embedding_body());
        auto                       ep_provider = test::endpoints::provider_at(wire_peer.origin());
        graph::NodeFactory::instance().register_type(
            "edge12_endpoint_claim_chat",
            [seen](const std::string& name, const json&, const graph::NodeContext& ctx) {
                return std::make_unique<EndpointClaimChatSwapNode>(name, ctx, seen);
            });
        CoreRunOptions opts;
        opts.model_token_budget         = 0;
        opts.model_token_budget_bounded = true;
        opts.override_provider          = ep_provider;
        const auto o                    = run_core_custom("endpoint claim to chat swap", "edge12_endpoint_claim_chat", opts);
        EXPECT_TRUE(o.threw);
        EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse);
        EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
        EXPECT_EQ(o.error_reason, "neograph.provider.budget_mediation_required");
        EXPECT_EQ(wire_peer.state->entered, 0U);
    }
#endif
    {
        struct CrossExecutorDispatchAsyncNode final : public graph::GraphNode {
            CrossExecutorDispatchAsyncNode(std::string name, const graph::NodeContext& ctx, std::shared_ptr<Seen> seen)
                : name_(std::move(name)), provider_(ctx.provider), model_(ctx.model),
                  controls_(ctx.provider_controls), seen_(std::move(seen)) {}
            std::string get_name() const override { return name_; }
            asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
                auto prep = provider_->prepare(
                    make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_));
                asio::io_context other_io;
                auto             work_guard = asio::make_work_guard(other_io);
                std::thread      worker([&] { other_io.run(); });
                sp::runtime::Result out;
                try {
                    auto op = provider_->dispatch_async(std::move(prep));
                    out     = co_await asio::co_spawn(other_io.get_executor(), std::move(op), asio::use_awaitable);
                } catch (...) {
                    work_guard.reset();
                    worker.join();
                    throw;
                }
                work_guard.reset();
                worker.join();
                seen_->note_outcome(out);
                outcome_or_throw(out);
                co_return graph::NodeOutput{};
            }
            std::string               name_;
            std::shared_ptr<Provider> provider_;
            std::string               model_;
            ProviderControls          controls_;
            std::shared_ptr<Seen>     seen_;
        };
        graph::NodeFactory::instance().register_type(
            "edge12_cross_exec_dispatch",
            [seen](const std::string& name, const json&, const graph::NodeContext& ctx) {
                return std::make_unique<CrossExecutorDispatchAsyncNode>(name, ctx, seen);
            });
        const auto o = run_core("dispatch_async cross executor refused eagerly", "edge12_cross_exec_dispatch", 5'000);
        EXPECT_TRUE(o.threw);
        EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse);
        EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
        EXPECT_EQ(o.error_reason, "neograph.provider.budget_mediation_required");
        EXPECT_EQ(o.transport, 0);
    }
}

#ifdef NEOGRAPH_TESTS_HAVE_HARNESS
// Regression (Defect 4): make_provider_harness_executor and
// dispatch_pre_reserved_budget_sync must enforce zero-token bounded grants even
// when a caller passes model_token_budget = 0, model_token_budget_bounded = true,
// or spoofs HarnessWorkerCall::model_token_budget_bounded = false.
TEST(CustomNodeProviderAccounting, EdgeCase13_HarnessProviderExecutorEnforcesZeroBoundedGrant) {
    struct HarnessCheckState {
        std::atomic<bool>              saw_response{false};
        mcp::HarnessWorkerResponseKind response_kind{mcp::HarnessWorkerResponseKind::VALUE};
        std::string                    response_message;
        std::size_t                    provider_effects_after{0};
        std::mutex                     mutex;
    };
    enum class SpoofMode { None, Unbounded, ZeroBounded };
    struct HarnessExecNode final : public graph::GraphNode {
        HarnessExecNode(std::string name, const graph::NodeContext& ctx,
                        std::shared_ptr<HarnessCheckState> state, SpoofMode spoof)
            : name_(std::move(name)), provider_(ctx.provider), model_(ctx.model),
              state_(std::move(state)), spoof_(spoof) {}
        std::string get_name() const override { return name_; }
        asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
            mcp::HarnessProviderExecutorConfig cfg;
            cfg.provider        = provider_;
            cfg.model           = model_;
            cfg.max_tool_rounds = 1;
            auto exec           = mcp::make_provider_harness_executor(std::move(cfg));

            mcp::HarnessWorkerCall call;
            call.task = json{{"objective", "zero-budget-check"}};
            call.worker = json{
                {"worker_id", name_},
                {"output_schema", json{{"type", "object"}}},
                {"_harness_provider_budget",
                 {{"provider_timeout_seconds", 5},
                  {"max_output_tokens", 16},
                  {"input_token_ceiling", 64}}}};
            call.run_id                     = in.ctx.run_id;
            call.usage                      = in.ctx.usage;
            call.model_token_budget         = spoof_ == SpoofMode::ZeroBounded ? 0 : in.ctx.model_token_budget;
            call.model_token_budget_bounded = spoof_ == SpoofMode::Unbounded
                                                  ? false
                                                  : (spoof_ == SpoofMode::ZeroBounded ? true : in.ctx.model_token_budget_bounded);
            call.budget_exhausted           = in.ctx.budget_exhausted;

            auto cancel = in.ctx.budget_cancel_token ? in.ctx.budget_cancel_token
                                                     : std::make_shared<graph::CancelToken>();
            auto resp   = exec(call, cancel);
            {
                std::lock_guard lock(state_->mutex);
                state_->response_kind          = resp.kind;
                state_->response_message       = resp.message;
                state_->provider_effects_after = in.ctx.usage ? in.ctx.usage->authority_snapshot().provider_effects.size() : 0U;
                state_->saw_response.store(true);
            }
            co_return graph::NodeOutput{};
        }
        std::string                        name_;
        std::shared_ptr<Provider>          provider_;
        std::string                        model_;
        std::shared_ptr<HarnessCheckState> state_;
        SpoofMode                          spoof_;
    };

    // (a0) Direct call with cancel == nullptr and honest {0, true} does not crash.
    {
        auto peer = std::make_shared<Peer>();
        auto prov = std::make_shared<CountingPrepareProvider>(make_provider(peer, priced_client(100)), peer);
        mcp::HarnessProviderExecutorConfig cfg;
        cfg.provider        = prov;
        cfg.model           = std::string(kModel);
        cfg.max_tool_rounds = 1;
        auto exec           = mcp::make_provider_harness_executor(std::move(cfg));
        auto exhausted      = std::make_shared<std::atomic_bool>(false);
        mcp::HarnessWorkerCall call;
        call.task = json{{"objective", "null-cancel-zero-budget"}};
        call.worker = json{
            {"worker_id", "null_cancel"},
            {"output_schema", json{{"type", "object"}}},
            {"_harness_provider_budget", {{"provider_timeout_seconds", 5}, {"max_output_tokens", 16}, {"input_token_ceiling", 64}}}};
        call.run_id                     = "edge13-direct-null-cancel";
        call.usage                      = std::make_shared<UsageAccumulator>();
        call.model_token_budget         = 0;
        call.model_token_budget_bounded = true;
        call.budget_exhausted           = exhausted;
        const auto resp                 = exec(call, nullptr);
        EXPECT_EQ(resp.kind, mcp::HarnessWorkerResponseKind::CANCELLED);
        EXPECT_TRUE(exhausted->load());
        EXPECT_EQ(peer->prepare_calls.load(), 0);
        EXPECT_EQ(peer->transport.load(), 0);
    }

    // (a, b) Honest zero-bounded and spoofed unbounded inside zero-bounded Core run.
    for (const bool spoof : {false, true}) {
        SCOPED_TRACE(spoof ? "spoofed_unbounded" : "honest_zero_bounded");
        auto state = std::make_shared<HarnessCheckState>();
        const std::string node_name = spoof ? "edge13_harness_spoof" : "edge13_harness_zero";
        graph::NodeFactory::instance().register_type(
            node_name,
            [state, spoof](const std::string& name, const json&, const graph::NodeContext& ctx) {
                return std::make_unique<HarnessExecNode>(name, ctx, state, spoof ? SpoofMode::Unbounded : SpoofMode::None);
            });
        CoreRunOptions opts;
        opts.model_token_budget         = 0;
        opts.model_token_budget_bounded = true;
        opts.wrap_prepare               = true;
        const auto o                    = run_core_custom(node_name.c_str(), node_name, opts);
        EXPECT_FALSE(o.threw) << o.error;
        ASSERT_TRUE(state->saw_response.load());
        EXPECT_EQ(o.transport, 0);
        if (!spoof) {
            EXPECT_EQ(o.prepare_calls, 0);
            EXPECT_EQ(state->response_kind, mcp::HarnessWorkerResponseKind::CANCELLED);
            EXPECT_TRUE(o.budget_exhausted);
        } else {
            EXPECT_EQ(state->response_kind, mcp::HarnessWorkerResponseKind::TOOL_ERROR);
            EXPECT_NE(state->response_message.find("RuntimeInterpositionConsumer"), std::string::npos);
        }
    }

    // (c1) Spoofed {0, true} inside a BrokerRequired Core run is refused with TOOL_ERROR without cancelling or exhausting budget.
    {
        struct NoopBroker final : public graph::ProviderCallBroker {
            asio::awaitable<sp::runtime::Result> invoke(
                graph::ProviderCallIdentity, std::shared_ptr<Provider>, ProviderRequest) override {
                co_return nullptr;
            }
        };
        auto state = std::make_shared<HarnessCheckState>();
        graph::NodeFactory::instance().register_type(
            "edge13_harness_spoof_broker",
            [state](const std::string& name, const json&, const graph::NodeContext& ctx) {
                return std::make_unique<HarnessExecNode>(name, ctx, state, SpoofMode::ZeroBounded);
            });
        CoreRunOptions opts;
        opts.broker             = std::make_shared<NoopBroker>();
        opts.model_token_budget = 5'000;
        opts.wrap_prepare       = true;
        const auto o            = run_core_custom("spoofed zero under broker", "edge13_harness_spoof_broker", opts);
        EXPECT_FALSE(o.threw) << o.error;
        ASSERT_TRUE(state->saw_response.load());
        EXPECT_EQ(state->response_kind, mcp::HarnessWorkerResponseKind::TOOL_ERROR);
        EXPECT_NE(state->response_message.find("RuntimeInterpositionConsumer"), std::string::npos);
        EXPECT_EQ(o.prepare_calls, 0);
        EXPECT_EQ(o.transport, 0);
        EXPECT_FALSE(o.budget_exhausted);
    }

    // (c2) Spoofed {0, true} inside a positive-budget BudgetRequired Core run is refused with TOOL_ERROR.
    {
        auto state = std::make_shared<HarnessCheckState>();
        graph::NodeFactory::instance().register_type(
            "edge13_harness_spoof_pos",
            [state](const std::string& name, const json&, const graph::NodeContext& ctx) {
                return std::make_unique<HarnessExecNode>(name, ctx, state, SpoofMode::ZeroBounded);
            });
        CoreRunOptions opts;
        opts.model_token_budget = 5'000;
        opts.wrap_prepare       = true;
        const auto o            = run_core_custom("spoofed zero under positive budget", "edge13_harness_spoof_pos", opts);
        EXPECT_FALSE(o.threw) << o.error;
        ASSERT_TRUE(state->saw_response.load());
        EXPECT_EQ(state->response_kind, mcp::HarnessWorkerResponseKind::TOOL_ERROR);
        EXPECT_NE(state->response_message.find("RuntimeInterpositionConsumer"), std::string::npos);
        EXPECT_EQ(o.prepare_calls, 0);
        EXPECT_EQ(o.transport, 0);
        EXPECT_FALSE(o.budget_exhausted);
    }

    // (d) Under a managed-budget Core run, make_provider_harness_executor refuses before
    // prepare() or remember_provider_effect(), so subsequent legitimate invoke_provider()
    // settles and publishes without "unadmitted provider effect".
    {
        auto state = std::make_shared<HarnessCheckState>();
        auto seen  = std::make_shared<Seen>();
        register_core_broker_call(seen);
        graph::NodeFactory::instance().register_type(
            "edge13_harness_managed",
            [state](const std::string& name, const json&, const graph::NodeContext& ctx) {
                return std::make_unique<HarnessExecNode>(name, ctx, state, SpoofMode::None);
            });
        auto               peer = std::make_shared<Peer>();
        graph::NodeContext context;
        context.provider = std::make_shared<CountingPrepareProvider>(make_provider(peer, priced_client(100)), peer);
        context.model    = std::string(kModel);
        context.provider_controls.max_output_tokens = 200;
        const json def{
            {"name", "edge13_managed_harness_then_mediated"},
            {"channels", {{"messages", {{"reducer", "append"}}}}},
            {"nodes",
             {{"harness_probe", {{"type", "edge13_harness_managed"}}},
              {"caller", {{"type", "custom_node_accounting_broker_call"}}}}},
            {"edges", json::array({json{{"from", "__start__"}, {"to", "harness_probe"}},
                                   json{{"from", "harness_probe"}, {"to", "caller"}},
                                   json{{"from", "caller"}, {"to", "__end__"}}})}};
        auto engine = graph::GraphEngine::compile(def, context);

        graph::RunConfig cfg;
        cfg.thread_id          = "edge13-managed-thread";
        cfg.input              = {{"messages", json::array({json{{"role", "user"}, {"content", "question"}}})}};
        cfg.model_token_budget = 5'000;
        graph::RunResources res;
        auto                checkpoint_store = std::make_shared<graph::InMemoryCheckpointStore>();
        res.checkpoint_store                 = checkpoint_store;
        graph::RunMetadata meta;
        meta.owner_scope = kOwner;
        meta.run_id      = "edge13-managed-run";

        const auto result = async::run_sync(engine->run_async(cfg, meta, std::move(res)));
        ASSERT_TRUE(state->saw_response.load());
        EXPECT_EQ(state->response_kind, mcp::HarnessWorkerResponseKind::TOOL_ERROR);
        EXPECT_NE(state->response_message.find("RuntimeInterpositionConsumer"), std::string::npos);
        EXPECT_EQ(state->provider_effects_after, 0U);
        EXPECT_EQ(peer->prepare_calls.load(), 1) << "only the subsequent mediated invoke_provider prepared";
        EXPECT_EQ(peer->transport.load(), 1);
        ASSERT_TRUE(result.usage.total.has_value());
        EXPECT_EQ(result.usage.total->value, kReplyTokens);
        const auto saved_cp = checkpoint_store->load_by_id(result.checkpoint_id);
        ASSERT_TRUE(saved_cp.has_value());
        EXPECT_EQ(saved_cp->channel_values.at("provider_managed_budget").at("data").at("charged").get<std::uint64_t>(),
                  kReplyTokens);
    }
}

#ifdef __linux__
// Regression (Round 2 Finding 2A): make_host_agent_executor enforces zero-token
// bounded grants, refuses spoofed unbounded calls inside BudgetRequired runs,
// and refuses bypassing an active ProviderCallBroker.
TEST(CustomNodeProviderAccounting, EdgeCase14_HostAgentExecutorEnforcesZeroBoundedAndMediation) {
    neograph::graph::test_support::UniqueTempDir tmp("neograph-edge14-host-");
    const auto binary = tmp.path() / "fake-host-cli";
    const auto marker = tmp.path() / "invoked.marker";
    {
        std::ofstream script(binary);
        script << "#!/bin/sh\n"
                  "case \"$1\" in\n"
                  "  --version) printf '2.2.0\\n'; exit 0;;\n"
                  "  auth) case \"$2\" in status) printf '{\"loggedIn\":true}\\n';; *) printf '1 credentials\\n';; esac; exit 0;;\n"
                  "  models) printf 'openai/test-model\\n'; exit 0;;\n"
                  "  exec|run) if [ \"$2\" = --help ]; then printf '%s\\n' '--format --model --ignore-user-config --ignore-rules --ephemeral --sandbox --json'; exit 0; fi;;\n"
                  "esac\n"
                  ": > \"" << marker.string() << "\"\n"
                  "printf '%s\\n' '{\"type\":\"result\",\"is_error\":false,\"structured_output\":{\"ok\":true},\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}'\n";
    }
    ASSERT_EQ(::chmod(binary.c_str(), 0700), 0);

    mcp::HostAgentExecutorConfig cfg;
    cfg.host            = "claude";
    cfg.executable      = binary.string();
    cfg.workspace       = tmp.path();
    cfg.request_timeout = std::chrono::seconds(2);
    auto exec           = mcp::make_host_agent_executor(cfg);

    const auto make_call = [](const std::string& id, std::shared_ptr<UsageAccumulator> usage,
                              std::uint64_t budget, bool bounded,
                              std::shared_ptr<std::atomic_bool> exhausted) {
        mcp::HarnessWorkerCall call;
        call.task = json{{"objective", "zero-budget-host-check"}};
        call.worker = json{
            {"worker_id", id},
            {"output_schema", json{{"type", "object"}}},
            {"_harness_provider_budget",
             {{"provider_timeout_seconds", 2},
              {"max_output_tokens", 16},
              {"input_token_ceiling", 64}}}};
        call.policy                     = json{{"read_only", true}};
        call.run_id                     = "edge14-run";
        call.usage                      = std::move(usage);
        call.model_token_budget         = budget;
        call.model_token_budget_bounded = bounded;
        call.budget_exhausted           = std::move(exhausted);
        return call;
    };

    // Sub-case (a): Direct call with honest {budget=0, bounded=true} refuses before launch.
    {
        auto usage     = std::make_shared<UsageAccumulator>();
        auto exhausted = std::make_shared<std::atomic_bool>(false);
        auto cancel    = std::make_shared<graph::CancelToken>();
        auto resp      = exec(make_call("direct_zero", usage, 0, true, exhausted), cancel);
        EXPECT_EQ(resp.kind, mcp::HarnessWorkerResponseKind::CANCELLED) << resp.message;
        EXPECT_TRUE(exhausted->load());
        EXPECT_TRUE(cancel->is_cancelled());
        EXPECT_FALSE(std::filesystem::exists(marker));
    }

    struct HostCheckState {
        std::atomic<bool>              saw_response{false};
        mcp::HarnessWorkerResponseKind response_kind{mcp::HarnessWorkerResponseKind::VALUE};
        std::string                    response_message;
        std::mutex                     mutex;
    };
    struct HostExecNode final : public graph::GraphNode {
        HostExecNode(std::string name, mcp::HarnessWorkerExecutor executor,
                     std::shared_ptr<HostCheckState> state, std::function<mcp::HarnessWorkerCall(const graph::RunContext&)> build)
            : name_(std::move(name)), executor_(std::move(executor)), state_(std::move(state)), build_(std::move(build)) {}
        std::string get_name() const override { return name_; }
        asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
            auto call   = build_(in.ctx);
            auto cancel = in.ctx.budget_cancel_token ? in.ctx.budget_cancel_token
                                                     : std::make_shared<graph::CancelToken>();
            auto resp   = executor_(call, cancel);
            {
                std::lock_guard lock(state_->mutex);
                state_->response_kind    = resp.kind;
                state_->response_message = resp.message;
                state_->saw_response.store(true);
            }
            co_return graph::NodeOutput{};
        }
        std::string                                                name_;
        mcp::HarnessWorkerExecutor                                 executor_;
        std::shared_ptr<HostCheckState>                            state_;
        std::function<mcp::HarnessWorkerCall(const graph::RunContext&)> build_;
    };

    // Sub-cases (a2, b): Honest zero-bounded and spoofed unbounded inside zero-bounded Core run.
    for (const bool spoof : {false, true}) {
        SCOPED_TRACE(spoof ? "host_spoofed_unbounded" : "host_honest_zero_bounded");
        auto state = std::make_shared<HostCheckState>();
        const std::string node_name = spoof ? "edge14_host_spoof" : "edge14_host_zero";
        graph::NodeFactory::instance().register_type(
            node_name,
            [exec, state, spoof, make_call](const std::string& name, const json&, const graph::NodeContext&) {
                return std::make_unique<HostExecNode>(name, exec, state, [name, spoof, make_call](const graph::RunContext& ctx) {
                    return make_call(name, ctx.usage, ctx.model_token_budget,
                                     spoof ? false : ctx.model_token_budget_bounded, ctx.budget_exhausted);
                });
            });
        CoreRunOptions opts;
        opts.model_token_budget         = 0;
        opts.model_token_budget_bounded = true;
        const auto o                    = run_core_custom(node_name.c_str(), node_name, opts);
        EXPECT_FALSE(o.threw) << o.error;
        ASSERT_TRUE(state->saw_response.load());
        EXPECT_FALSE(std::filesystem::exists(marker));
        if (!spoof) {
            EXPECT_EQ(state->response_kind, mcp::HarnessWorkerResponseKind::CANCELLED);
            EXPECT_TRUE(o.budget_exhausted);
        } else {
            EXPECT_EQ(state->response_kind, mcp::HarnessWorkerResponseKind::TOOL_ERROR);
            EXPECT_NE(state->response_message.find("RuntimeInterpositionConsumer"), std::string::npos);
        }
    }

    // Sub-case (c): Calling host-agent executor inside a BrokerRequired Core run is refused.
    {
        struct NoopBroker final : public graph::ProviderCallBroker {
            asio::awaitable<sp::runtime::Result> invoke(
                graph::ProviderCallIdentity, std::shared_ptr<Provider>, ProviderRequest) override {
                co_return nullptr;
            }
        };
        auto state = std::make_shared<HostCheckState>();
        graph::NodeFactory::instance().register_type(
            "edge14_host_under_broker",
            [exec, state, make_call](const std::string& name, const json&, const graph::NodeContext&) {
                return std::make_unique<HostExecNode>(name, exec, state, [name, make_call](const graph::RunContext& ctx) {
                    return make_call(name, ctx.usage, ctx.model_token_budget,
                                     ctx.model_token_budget_bounded, ctx.budget_exhausted);
                });
            });
        CoreRunOptions opts;
        opts.broker             = std::make_shared<NoopBroker>();
        opts.model_token_budget = 5'000;
        const auto o            = run_core_custom("host executor under broker", "edge14_host_under_broker", opts);
        EXPECT_FALSE(o.threw) << o.error;
        ASSERT_TRUE(state->saw_response.load());
        EXPECT_EQ(state->response_kind, mcp::HarnessWorkerResponseKind::TOOL_ERROR);
        EXPECT_NE(state->response_message.find("RuntimeInterpositionConsumer"), std::string::npos);
        EXPECT_FALSE(std::filesystem::exists(marker));
    }
}
#endif
#endif

// Regression (Round 4 Findings 1 & 2): Cross-executor co_spawn and stale
// settled-claim dispatches are refused across dispatch_budgeted_async,
// RuntimeInterpositionConsumer::invoke_provider, AuthorizingProviderCallBroker,
// ControlledProvider, and RuntimeInterpositionController under both
// BrokerRequired and BudgetRequired.
TEST(CustomNodeProviderAccounting, EdgeCase15_CrossExecutorAndStaleClaimBypassesRefused) {
    struct CountingBroker final : public graph::ProviderCallBroker {
        std::atomic<int> calls{0};
        asio::awaitable<sp::runtime::Result> invoke(
            graph::ProviderCallIdentity, std::shared_ptr<Provider> provider, ProviderRequest request) override {
            ++calls;
            co_return co_await provider->invoke_async(std::move(request));
        }
    };

    const auto run_on_other_io = [](asio::awaitable<sp::runtime::Result> op)
        -> asio::awaitable<sp::runtime::Result> {
        asio::io_context other_io;
        auto             work_guard = asio::make_work_guard(other_io);
        std::thread      worker([&] { other_io.run(); });
        sp::runtime::Result out;
        try {
            out = co_await asio::co_spawn(other_io.get_executor(), std::move(op), asio::use_awaitable);
        } catch (...) {
            work_guard.reset();
            worker.join();
            throw;
        }
        work_guard.reset();
        worker.join();
        co_return out;
    };

    const auto make_test_assembly = [](const PreparedProviderRequest& prep) {
        ContextEpochData epoch_data;
        epoch_data.run_id            = "edge15-run";
        epoch_data.sequence          = 1;
        epoch_data.raw_window_digest = digest('a');
        const auto epoch             = ContextEpoch::create(std::move(epoch_data));
        ContextAssemblyReceiptData data;
        data.context_epoch_id          = epoch.id();
        data.normalized_request_digest = RuntimeTurnAssembler::normalized_request_digest(prep);
        data.message_window_digest     = digest('c');
        return ContextAssemblyReceipt::create(std::move(data), epoch, {});
    };

    const auto expect_refusal = [](const auto& o, const char* expected_reason) {
        EXPECT_TRUE(o.threw);
        EXPECT_EQ(o.provider_error_kind, sp::ErrorKind::Misuse) << o.error;
        EXPECT_EQ(o.error_retry_safety, sp::RetrySafety::NotSent);
        EXPECT_EQ(o.error_reason, expected_reason);
        EXPECT_EQ(o.transport, 0);
        EXPECT_EQ(o.charged, 0U);
    };

    enum class Attack {
        DispatchBudgetedEmptyClaim,
        InvokeProviderNoBrokerForgedIdentity,
        InvokeProviderForeignBroker,
        AuthorizingBrokerForgedIdentity,
        ControlledDispatchAsync,
        ControlledDispatchPreparedEmptyClaim,
        InterpositionControllerForgedIdentity,
    };

    for (const bool brokered : {false, true}) {
        const char* expected_reason = brokered ? "neograph.provider.broker_required"
                                               : "neograph.provider.budget_mediation_required";
        for (const Attack attack : {Attack::DispatchBudgetedEmptyClaim,
                                    Attack::InvokeProviderNoBrokerForgedIdentity,
                                    Attack::InvokeProviderForeignBroker,
                                    Attack::AuthorizingBrokerForgedIdentity,
                                    Attack::ControlledDispatchAsync,
                                    Attack::ControlledDispatchPreparedEmptyClaim,
                                    Attack::InterpositionControllerForgedIdentity}) {
            if (attack == Attack::AuthorizingBrokerForgedIdentity && !brokered) continue;

            SCOPED_TRACE(std::string(brokered ? "broker_" : "budget_") + std::to_string(static_cast<int>(attack)));
            auto seen         = std::make_shared<Seen>();
            auto inner_broker = brokered ? std::make_shared<CountingBroker>() : nullptr;
            auto fake_broker  = std::make_shared<CountingBroker>();

            struct CrossExecBypassNode final : public graph::GraphNode, public RuntimeInterpositionConsumer {
                CrossExecBypassNode(std::string name, const graph::NodeContext& ctx, std::shared_ptr<Seen> seen,
                                    std::shared_ptr<CountingBroker> fake_broker, Attack attack,
                                    std::function<asio::awaitable<sp::runtime::Result>(
                                        asio::awaitable<sp::runtime::Result>)> run_other,
                                    std::function<ContextAssemblyReceipt(const PreparedProviderRequest&)> mk_asm)
                    : name_(std::move(name)), provider_(ctx.provider), model_(ctx.model),
                      controls_(ctx.provider_controls), seen_(std::move(seen)),
                      fake_broker_(std::move(fake_broker)), attack_(attack),
                      run_other_(std::move(run_other)), mk_asm_(std::move(mk_asm)) {}

                std::string get_name() const override { return name_; }

                asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
                    auto req = make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_);
                    sp::runtime::Result out;
                    switch (attack_) {
                        case Attack::DispatchBudgetedEmptyClaim: {
                            auto prep = provider_->prepare(std::move(req));
                            ProviderBudgetClaim empty_claim;
                            out = co_await run_other_(provider_->dispatch_budgeted_async(std::move(prep), empty_claim));
                            break;
                        }
                        case Attack::InvokeProviderNoBrokerForgedIdentity: {
                            auto identity                       = graph::make_provider_call_identity(in.ctx, name_);
                            identity.usage                      = std::make_shared<UsageAccumulator>();
                            identity.model_token_budget         = 1'000;
                            identity.model_token_budget_bounded = true;
                            identity.managed_budget_lease       = nullptr;
                            identity.managed_budget_store       = nullptr;
                            out = co_await run_other_(
                                invoke_provider(provider_, std::move(req), {}, {}, nullptr, std::move(identity)));
                            break;
                        }
                        case Attack::InvokeProviderForeignBroker: {
                            auto identity = graph::make_provider_call_identity(in.ctx, name_);
                            out = co_await run_other_(
                                invoke_provider(provider_, std::move(req), {}, {}, fake_broker_, std::move(identity)));
                            break;
                        }
                        case Attack::AuthorizingBrokerForgedIdentity: {
                            auto identity  = graph::make_provider_call_identity(in.ctx, name_);
                            identity.usage = std::make_shared<UsageAccumulator>();
                            auto broker    = graph::provider_call_broker(in.ctx);
                            out = co_await run_other_(broker->invoke(std::move(identity), provider_, std::move(req)));
                            break;
                        }
                        case Attack::ControlledDispatchAsync: {
                            auto receipts = std::make_shared<InMemoryProviderDispatchReceiptStore>();
                            ControlledProvider controlled(provider_, receipts, digest('f'));
                            auto prep = provider_->prepare(req);
                            const auto asm_receipt = mk_asm_(prep);
                            out = co_await run_other_(controlled.dispatch_async(
                                kOwner, "edge15-controlled-async", asm_receipt, std::move(req)));
                            break;
                        }
                        case Attack::ControlledDispatchPreparedEmptyClaim: {
                            auto receipts = std::make_shared<InMemoryProviderDispatchReceiptStore>();
                            ControlledProvider controlled(provider_, receipts, digest('f'));
                            auto prep              = provider_->prepare(std::move(req));
                            const auto asm_receipt = mk_asm_(prep);
                            out = co_await run_other_(controlled.dispatch_prepared_async(
                                kOwner, "edge15-controlled-prep", asm_receipt, std::move(prep),
                                ProviderBudgetClaim{}));
                            break;
                        }
                        case Attack::InterpositionControllerForgedIdentity: {
                            auto contexts = std::make_shared<InMemoryContextStore>();
                            auto receipts = std::make_shared<InMemoryProviderDispatchReceiptStore>();
                            RuntimeInterpositionController controller(provider_, contexts, receipts, digest('f'), 1'000);
                            const ContextStoreFeed feed{kOwner, "edge15-feed"};
                            RuntimeHistoryRecordData rec;
                            rec.feed_id    = "edge15-feed";
                            rec.sequence   = 1;
                            rec.message_id = "msg-1";
                            rec.trust      = RuntimeTrustClass::UntrustedInput;
                            rec.message    = test::message("question", sp::Role::User);
                            if (contexts->append_history(feed, RuntimeHistoryRecord::create(std::move(rec)),
                                                         std::nullopt) != ContextStoreAppendResult::Appended) {
                                throw std::runtime_error("failed to seed EdgeCase15 ContextStore");
                            }
                            const auto raw = contexts->snapshot_history(feed, 1, 1);
                            ContextEpochData epoch_data;
                            epoch_data.run_id               = "edge15-run";
                            epoch_data.sequence             = 1;
                            epoch_data.feed_id              = "edge15-feed";
                            epoch_data.raw_from_sequence    = 1;
                            epoch_data.raw_through_sequence = 1;
                            epoch_data.raw_window_digest    = raw.digest;
                            controller.activate(kOwner, ContextEpoch::create(std::move(epoch_data)));

                            auto identity  = graph::make_provider_call_identity(in.ctx, name_);
                            identity.usage = std::make_shared<UsageAccumulator>();
                            out = co_await run_other_(controller.invoke_async(
                                std::move(req), {}, {}, std::move(identity)));
                            break;
                        }
                    }
                    seen_->note_outcome(out);
                    outcome_or_throw(out);
                    co_return graph::NodeOutput{};
                }

                std::string name_;
                std::shared_ptr<Provider> provider_;
                std::string model_;
                ProviderControls controls_;
                std::shared_ptr<Seen> seen_;
                std::shared_ptr<CountingBroker> fake_broker_;
                Attack attack_;
                std::function<asio::awaitable<sp::runtime::Result>(asio::awaitable<sp::runtime::Result>)> run_other_;
                std::function<ContextAssemblyReceipt(const PreparedProviderRequest&)> mk_asm_;
            };

            const std::string node_name =
                std::string(brokered ? "edge15_b_" : "edge15_u_") + std::to_string(static_cast<int>(attack));
            graph::NodeFactory::instance().register_type(
                node_name,
                [seen, fake_broker, attack, run_on_other_io, make_test_assembly](
                    const std::string& name, const json&, const graph::NodeContext& ctx) {
                    return std::make_unique<CrossExecBypassNode>(
                        name, ctx, seen, fake_broker, attack, run_on_other_io, make_test_assembly);
                });

            CoreRunOptions opts;
            opts.model_token_budget = 5'000;
            if (brokered) opts.broker = inner_broker;
            const auto o = run_core_custom("edge15 cross-executor bypass", node_name, opts);
            expect_refusal(o, expected_reason);
            EXPECT_EQ(fake_broker->calls.load(), 0);
            if (inner_broker) EXPECT_EQ(inner_broker->calls.load(), 0);
        }
    }

    // (b) Stale settled claim before awaiting dispatch_budgeted_async (both same
    // executor and spawned onto other_io).
    for (const bool cross_exec : {false, true}) {
        SCOPED_TRACE(cross_exec ? "stale_settled_cross_exec" : "stale_settled_same_exec");
        auto seen = std::make_shared<Seen>();

        struct StaleSettledClaimNode final : public graph::GraphNode {
            StaleSettledClaimNode(std::string name, const graph::NodeContext& ctx, std::shared_ptr<Seen> seen,
                                  bool cross_exec,
                                  std::function<asio::awaitable<sp::runtime::Result>(
                                      asio::awaitable<sp::runtime::Result>)> run_other)
                : name_(std::move(name)), provider_(ctx.provider), model_(ctx.model),
                  controls_(ctx.provider_controls), seen_(std::move(seen)), cross_exec_(cross_exec),
                  run_other_(std::move(run_other)) {}

            std::string get_name() const override { return name_; }

            asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
                auto prep  = provider_->prepare(
                    make_provider_request(*provider_, model_, in.state.get_provider_messages(), {}, controls_));
                auto claim = reserve_provider_dispatch(
                    prep, ProviderDispatchBudget{in.ctx.usage, in.ctx.model_token_budget, in.ctx.budget_exhausted,
                                                 in.ctx.budget_cancel_token, in.ctx.managed_budget_lease,
                                                 in.ctx.managed_budget_store, {}, in.ctx.model_token_budget_bounded});
                claim.mark_dispatched();
                auto op = provider_->dispatch_budgeted_async(std::move(prep), claim);

                sp::Error synthetic_err;
                synthetic_err.kind         = sp::ErrorKind::Misuse;
                synthetic_err.retry_safety = sp::RetrySafety::NotSent;
                synthetic_err.safe_message = "synthetic pre-await release";
                const auto fake_not_sent = std::make_shared<const sp::Outcome>(
                    sp::Failure{std::move(synthetic_err), {}});
                (void)claim.settle(fake_not_sent);

                sp::runtime::Result out = cross_exec_ ? co_await run_other_(std::move(op)) : co_await std::move(op);
                seen_->note_outcome(out);
                outcome_or_throw(out);
                co_return graph::NodeOutput{};
            }

            std::string name_;
            std::shared_ptr<Provider> provider_;
            std::string model_;
            ProviderControls controls_;
            std::shared_ptr<Seen> seen_;
            bool cross_exec_;
            std::function<asio::awaitable<sp::runtime::Result>(asio::awaitable<sp::runtime::Result>)> run_other_;
        };

        const std::string node_name = cross_exec ? "edge15_stale_cross" : "edge15_stale_same";
        graph::NodeFactory::instance().register_type(
            node_name,
            [seen, cross_exec, run_on_other_io](const std::string& name, const json&, const graph::NodeContext& ctx) {
                return std::make_unique<StaleSettledClaimNode>(name, ctx, seen, cross_exec, run_on_other_io);
            });
        CoreRunOptions opts;
        opts.model_token_budget = 5'000;
        const auto o            = run_core_custom("edge15 stale settled claim", node_name, opts);
        expect_refusal(o, "neograph.provider.budget_mediation_required");
    }
}

}  // namespace

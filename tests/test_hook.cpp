#include <gtest/gtest.h>

#include <neograph/hook.h>
#include <neograph/hook_outbox.h>
#include <neograph/hook_runtime.h>
#include <neograph/async/run_sync.h>
#include <neograph/tool_dispatch.h>

#include <neograph/graph/cancel.h>

#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#include "../src/core/hook_outbox_json_access.h"

#include <atomic>
#include <stdexcept>
#include <thread>
#include <typeinfo>
#include <utility>

using namespace neograph;

namespace {
class RecordingTool final : public Tool {
public:
    ChatTool get_definition() const override { return {"audit", "", json::object()}; }
    std::string get_name() const override { return "audit"; }
    std::string execute(const json& arguments) override { seen = arguments; ++calls; return "ok"; }
    json seen;
    unsigned calls = 0;
};

class LostSettleJournal final : public HookJournal {
public:
    HookOutboxEntry enqueue(HookInvocation invocation, RuntimeEvent event, std::uint32_t attempts,
                            std::chrono::system_clock::time_point deadline) override {
        return inner.enqueue(std::move(invocation), std::move(event), attempts, deadline);
    }
    HookOutboxEntry publish(std::string_view id) override { return inner.publish(id); }
    std::optional<HookLease> claim(std::string_view id, std::string_view worker,
                                   std::chrono::system_clock::time_point now,
                                   std::chrono::milliseconds lease) override {
        return inner.claim(id, worker, now, lease);
    }
    std::optional<HookOutboxEntry> settle(std::string_view, std::uint64_t,
                                          HookExecutionReceipt,
                                          std::chrono::system_clock::time_point) override { return std::nullopt; }
    std::optional<HookOutboxEntry> reconcile(std::string_view id, HookExecutionState state,
                                             std::string_view head, std::uint64_t fence,
                                             HookExecutionReceipt receipt) override {
        return inner.reconcile(id, state, head, fence, std::move(receipt));
    }
    std::vector<HookOutboxEntry> pending() const override { return inner.pending(); }
    std::vector<HookOutboxEntry> reconciliation_required() const override { return inner.reconciliation_required(); }
    std::optional<HookOutboxEntry> get(std::string_view id) const override { return inner.get(id); }
private:
    InMemoryHookJournal inner;
};

class CapturingHookJournal final : public HookJournal {
public:
    HookOutboxEntry enqueue(HookInvocation invocation, RuntimeEvent event, std::uint32_t attempts,
                            std::chrono::system_clock::time_point deadline) override {
        events.push_back(event);
        return inner.enqueue(std::move(invocation), std::move(event), attempts, deadline);
    }
    HookOutboxEntry publish(std::string_view id) override { return inner.publish(id); }
    std::optional<HookLease> claim(std::string_view id, std::string_view worker,
                                   std::chrono::system_clock::time_point now,
                                   std::chrono::milliseconds lease) override {
        return inner.claim(id, worker, now, lease);
    }
    std::optional<HookOutboxEntry> settle(std::string_view id, std::uint64_t fence,
                                          HookExecutionReceipt receipt,
                                          std::chrono::system_clock::time_point now) override {
        return inner.settle(id, fence, std::move(receipt), now);
    }
    std::optional<HookOutboxEntry> reconcile(std::string_view id, HookExecutionState state,
                                             std::string_view head, std::uint64_t fence,
                                             HookExecutionReceipt receipt) override {
        return inner.reconcile(id, state, head, fence, std::move(receipt));
    }
    std::vector<HookOutboxEntry> pending() const override { return inner.pending(); }
    std::vector<HookOutboxEntry> reconciliation_required() const override { return inner.reconciliation_required(); }
    std::optional<HookOutboxEntry> get(std::string_view id) const override { return inner.get(id); }
    std::vector<RuntimeEvent> events;
private:
    InMemoryHookJournal inner;
};

RuntimeEvent event() {
    return RuntimeEvent::create({{}, 7, HookPhase::BeforeToolExecution, "tool_requested",
                                 "owner", "run", json{{"subject", "report"}, {"allowed", true}}});
}

HookDefinition definition(std::uint32_t priority, std::string target = "audit") {
    HookDefinitionData data;
    data.priority = priority;
    data.phase = HookPhase::BeforeToolExecution;
    data.target_id = std::move(target);
    data.required_capabilities = {"audit"};
    data.effect = ToolEffectClass::ReadOnly;
    data.predicate = {HookPredicateKind::Equals, RuntimeEventField::DataPointer, "/allowed", true, {}};
    data.input_mapper = {HookInputMapperKind::Template, {}, json{{"name", json{{"$event", "/subject"}}}}, {}};
    return HookDefinition::create(std::move(data));
}

std::shared_ptr<HookRuntime> runtime_for(RecordingTool& tool, HookPhase phase,
                                         std::shared_ptr<InMemoryHookJournal> journal) {
    HookTargetResolver resolver = [&tool](std::string_view id) -> std::optional<HookTargetContract> {
        if (id != "audit") return std::nullopt;
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    auto registry = std::make_shared<HookRegistry>(resolver);
    auto data = definition(1).data();
    data.definition_id.clear();
    data.phase = phase;
    data.predicate = HookPredicate{};
    data.input_mapper = {HookInputMapperKind::JsonPointer, "/arguments", json(), {}};
    registry->admit(HookDefinition::create(std::move(data)));
    auto adapter = std::make_shared<NativeHookExecutionAdapter>(resolver,
        std::make_shared<ToolExecutionController>());
    return std::make_shared<HookRuntime>(
        std::make_shared<MandatoryHookRunner>(std::move(journal), std::move(registry), std::move(adapter)));
}
} // namespace

TEST(HookRegistry, PlansCanonicalInvocationsInPriorityThenIdentityOrder) {
    RecordingTool tool;
    HookTargetResolver resolver = [&tool](std::string_view id) -> std::optional<HookTargetContract> {
        if (id != "audit") return std::nullopt;
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    HookRegistry registry(resolver);
    const auto later = definition(9);
    const auto earlier = definition(2);
    registry.admit(later);
    registry.admit(earlier);
    const auto first = registry.plan(event());
    const auto second = registry.plan(event());
    ASSERT_EQ(first.size(), 2u);
    EXPECT_EQ(first[0].id(), second[0].id());
    EXPECT_EQ(first[1].id(), second[1].id());
    EXPECT_EQ(first[0].data().arguments, (json{{"name", "report"}}));
    EXPECT_EQ(first[0].data().definition_id, earlier.id());
}

TEST(HookRegistry, RejectsAuthorityAndEffectExpansion) {
    RecordingTool tool;
    HookTargetResolver resolver = [&tool](std::string_view) -> std::optional<HookTargetContract> {
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    HookRegistry registry(resolver);
    auto authority = definition(1);
    auto data = authority.data();
    data.definition_id.clear();
    data.required_capabilities.insert("write");
    EXPECT_THROW(registry.admit(HookDefinition::create(std::move(data))), std::invalid_argument);
    auto effect = definition(1);
    data = effect.data();
    data.definition_id.clear();
    data.effect = ToolEffectClass::ExternalWrite;
    EXPECT_THROW(registry.admit(HookDefinition::create(std::move(data))), std::invalid_argument);
}

TEST(HookDefinition, CanonicalRoundTripRetainsDeclarativeContract) {
    const auto original = definition(4);
    const auto restored = HookDefinition::parse(original.serialize_canonical());
    EXPECT_EQ(restored.id(), original.id());
    EXPECT_EQ(restored.data().input_mapper.value_template,
              (json{{"name", json{{"$event", "/subject"}}}}));
}

TEST(HookContracts, RejectInvalidEnumsMandatoryContinuationAndMalformedPredicates) {
    auto data = definition(1).data();
    data.definition_id.clear();
    data.phase = static_cast<HookPhase>(99);
    EXPECT_THROW(HookDefinition::create(data), std::invalid_argument);
    data = definition(1).data();
    data.definition_id.clear();
    data.delivery = static_cast<HookDelivery>(99);
    EXPECT_THROW(HookDefinition::create(data), std::invalid_argument);
    data = definition(1).data();
    data.definition_id.clear();
    data.failure_mode = static_cast<HookFailureMode>(99);
    EXPECT_THROW(HookDefinition::create(data), std::invalid_argument);
    data = definition(1).data();
    data.definition_id.clear();
    data.idempotency = static_cast<HookIdempotency>(99);
    EXPECT_THROW(HookDefinition::create(data), std::invalid_argument);
    data = definition(1).data();
    data.definition_id.clear();
    data.effect = static_cast<ToolEffectClass>(99);
    EXPECT_THROW(HookDefinition::create(data), std::invalid_argument);
    data = definition(1).data();
    data.definition_id.clear();
    data.input_mapper.kind = static_cast<HookInputMapperKind>(99);
    EXPECT_THROW(HookDefinition::create(data), std::invalid_argument);
    data = definition(1).data();
    data.definition_id.clear();
    data.predicate.kind = static_cast<HookPredicateKind>(99);
    EXPECT_THROW(HookDefinition::create(data), std::invalid_argument);
    data = definition(1).data();
    data.definition_id.clear();
    data.predicate.field = static_cast<RuntimeEventField>(99);
    EXPECT_THROW(HookDefinition::create(data), std::invalid_argument);
    data = definition(1).data();
    data.definition_id.clear();
    data.failure_mode = HookFailureMode::Continue;
    EXPECT_THROW(HookDefinition::create(data), std::invalid_argument);
    data = definition(1).data();
    data.definition_id.clear();
    data.predicate = {HookPredicateKind::Not, RuntimeEventField::Type, {}, json(), {}};
    EXPECT_THROW(HookDefinition::create(data), std::invalid_argument);
    data = definition(1).data();
    data.definition_id.clear();
    data.predicate.pointer = "not-a-pointer";
    EXPECT_THROW(HookDefinition::create(data), std::invalid_argument);
    data = definition(1).data();
    data.definition_id.clear();
    data.predicate.children.assign(65, HookPredicate{});
    data.predicate.kind = HookPredicateKind::All;
    data.predicate.value = json();
    EXPECT_THROW(HookDefinition::create(data), std::invalid_argument);
}

TEST(HookContracts, ObservationalHooksMayExplicitlyContinue) {
    auto data = definition(1).data();
    data.definition_id.clear();
    data.delivery = HookDelivery::DurableObservational;
    data.failure_mode = HookFailureMode::Continue;
    EXPECT_NO_THROW(HookDefinition::create(std::move(data)));
}

TEST(RuntimeEvent, CanonicalRoundTripPreservesTypedFields) {
    const auto original = event();
    const auto restored = RuntimeEvent::parse(original.serialize_canonical());
    EXPECT_EQ(restored.id(), original.id());
    EXPECT_EQ(restored.sequence(), 7u);
    EXPECT_EQ(restored.phase(), HookPhase::BeforeToolExecution);
    EXPECT_EQ(restored.data(), original.data());
}

TEST(HookInvocation, CanonicalRoundTripRejectsInvalidEnumsAndRetainsLogicalIdentity) {
    RecordingTool tool;
    HookTargetResolver resolver = [&tool](std::string_view) -> std::optional<HookTargetContract> {
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    HookRegistry registry(resolver);
    registry.admit(definition(1));
    const auto invocation = registry.plan(event()).front();
    const auto restored = HookInvocation::parse(invocation.serialize_canonical());
    EXPECT_EQ(restored.id(), invocation.id());
    auto invalid = invocation.data();
    invalid.invocation_id.clear();
    invalid.idempotency = static_cast<HookIdempotency>(77);
    EXPECT_THROW(HookInvocation::create(std::move(invalid)), std::invalid_argument);
}

TEST(HookRegistry, PlanningIsEventDrivenAndDoesNotNeedModelToolCalls) {
    RecordingTool tool;
    HookTargetResolver resolver = [&tool](std::string_view) -> std::optional<HookTargetContract> {
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    HookRegistry registry(resolver);
    registry.admit(definition(1));
    auto other_data = event();
    RuntimeEventData unmatched_data{{}, other_data.sequence(), HookPhase::BeforeProviderRequest,
                               other_data.type(), other_data.owner_scope(), other_data.run_id(), other_data.data()};
    // A new phase is a distinct immutable event, independent of model output.
    const auto unmatched = RuntimeEvent::create(std::move(unmatched_data));
    EXPECT_TRUE(registry.plan(unmatched).empty());
}

TEST(NativeHookExecutionAdapter, CallsControllerDirectlyWithoutToolCalls) {
    RecordingTool tool;
    HookTargetResolver resolver = [&tool](std::string_view) -> std::optional<HookTargetContract> {
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    HookRegistry registry(resolver);
    registry.admit(definition(1));
    const auto invocation = registry.plan(event()).front();
    NativeHookExecutionAdapter adapter(resolver, std::make_shared<ToolExecutionController>());
    const auto result = async::run_sync(adapter.execute_result_async(invocation, event()));
    EXPECT_TRUE(result.succeeded());
    EXPECT_EQ(tool.seen, (json{{"name", "report"}}));
}

TEST(NativeHookExecutionAdapter, RejectsInvocationEventAndPhaseMismatch) {
    RecordingTool tool;
    HookTargetResolver resolver = [&tool](std::string_view) -> std::optional<HookTargetContract> {
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    HookRegistry registry(resolver);
    registry.admit(definition(1));
    const auto invocation = registry.plan(event()).front();
    NativeHookExecutionAdapter adapter(resolver, std::make_shared<ToolExecutionController>());
    auto changed = RuntimeEvent::create({{}, 8, HookPhase::BeforeToolExecution, "tool_requested", "owner", "run", json::object()});
    EXPECT_THROW(async::run_sync(adapter.execute_result_async(invocation, changed)), std::invalid_argument);
    changed = RuntimeEvent::create({{}, 7, HookPhase::AfterToolExecution, "tool_requested", "owner", "run", json::object()});
    EXPECT_THROW(async::run_sync(adapter.execute_result_async(invocation, changed)), std::invalid_argument);
}

TEST(NativeHookExecutionAdapter, CanonicalizesAdmittedHostMapperOutput) {
    RecordingTool tool;
    HookTargetResolver resolver = [&tool](std::string_view) -> std::optional<HookTargetContract> {
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    auto data = definition(1).data();
    data.definition_id.clear();
    data.input_mapper = {HookInputMapperKind::HostMapper, {}, json(), "mapper"};
    HookRegistry registry(resolver, {"mapper"});
    registry.admit(HookDefinition::create(std::move(data)));
    const auto invocation = registry.plan(event()).front();
    NativeHookExecutionAdapter adapter(resolver, std::make_shared<ToolExecutionController>(),
        [](std::string_view, const RuntimeEvent&) { return json{{"z", 1}, {"a", 2}}; }, {"mapper"});
    EXPECT_TRUE(async::run_sync(adapter.execute_result_async(invocation, event())).succeeded());
    EXPECT_EQ(tool.seen.dump(), "{\"a\":2,\"z\":1}");
}

TEST(HookOutbox, ReclaimsExpiredLeaseAndFencesTheCrashedWorker) {
    RecordingTool tool;
    HookTargetResolver resolver = [&tool](std::string_view) -> std::optional<HookTargetContract> {
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    HookRegistry registry(resolver); registry.admit(definition(1));
    const auto invocation = registry.plan(event()).front();
    InMemoryHookJournal journal;
    const auto now = std::chrono::system_clock::now();
    journal.enqueue(invocation, event(), 2, now + std::chrono::minutes(1));
    journal.publish(invocation.id());
    EXPECT_EQ(journal.enqueue(invocation, event(), 2, now + std::chrono::minutes(1)).data().state,
              HookExecutionState::Pending);
    EXPECT_THROW(journal.enqueue(invocation, event(), 2, now + std::chrono::minutes(2)), std::invalid_argument);
    const auto first = *journal.claim(invocation.id(), "crashed", now, std::chrono::milliseconds(1));
    const auto second = *journal.claim(invocation.id(), "reclaimer", now + std::chrono::seconds(1), std::chrono::seconds(1));
    EXPECT_GT(second.fencing_token, first.fencing_token);
    const auto stale = HookExecutionReceipt::create({invocation.id(), first.entry.data().attempt_count,
        HookExecutionState::Succeeded, {"effect", true, true, {}}, {}});
    EXPECT_FALSE(journal.settle(invocation.id(), first.fencing_token, stale, now + std::chrono::seconds(1)));
}

TEST(HookOutbox, OnlyOneConcurrentWorkerClaimsAndAmbiguousNonIdempotentNeedsReconciliation) {
    RecordingTool tool;
    HookTargetResolver resolver = [&tool](std::string_view) -> std::optional<HookTargetContract> {
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ExternalWrite};
    };
    auto data = definition(1).data(); data.definition_id.clear(); data.effect = ToolEffectClass::ExternalWrite;
    data.idempotency = HookIdempotency::NonIdempotent;
    HookRegistry registry(resolver); registry.admit(HookDefinition::create(std::move(data)));
    const auto invocation = registry.plan(event()).front();
    InMemoryHookJournal journal;
    const auto now = std::chrono::system_clock::now();
    journal.enqueue(invocation, event(), 2, now + std::chrono::minutes(1)); journal.publish(invocation.id());
    std::atomic<unsigned> claims{0};
    std::vector<std::thread> workers;
    for (unsigned i = 0; i < 8; ++i) workers.emplace_back([&] {
        if (journal.claim(invocation.id(), "worker", now, std::chrono::seconds(1))) ++claims;
    });
    for (auto& worker : workers) worker.join();
    EXPECT_EQ(claims.load(), 1u);
    const auto lease = *journal.get(invocation.id());
    const auto ambiguous = HookExecutionReceipt::create({invocation.id(), lease.data().attempt_count,
        HookExecutionState::ReconciliationRequired, {"unknown", false, false, {}}, "connection lost"});
    const auto settled = *journal.settle(invocation.id(), lease.data().fencing_token, ambiguous, now);
    EXPECT_EQ(settled.data().state, HookExecutionState::ReconciliationRequired);
    EXPECT_FALSE(journal.claim(invocation.id(), "retry", now + std::chrono::seconds(2), std::chrono::seconds(1)));
    const auto known = HookExecutionReceipt::create({invocation.id(), settled.data().attempt_count,
        HookExecutionState::Succeeded, {"confirmed-effect", true, true, {}}, {}});
    EXPECT_FALSE(journal.reconcile(invocation.id(), HookExecutionState::ReconciliationRequired,
                                  "sha256:" + std::string(64, '0'), settled.data().fencing_token, known));
    const auto reconciled = journal.reconcile(invocation.id(), HookExecutionState::ReconciliationRequired,
        settled.id(), settled.data().fencing_token, known);
    ASSERT_TRUE(reconciled);
    EXPECT_EQ(reconciled->data().state, HookExecutionState::Succeeded);
    EXPECT_TRUE(journal.reconciliation_required().empty());
}

TEST(HookExecutionReceipt, RejectsAmbiguousSuccessAndRoundTripsCanonically) {
    const auto invocation_id = HookInvocation::create({{}, "sha256:" + std::string(64, '1'), "sha256:" + std::string(64, '2'), "audit", HookPhase::BeforeToolExecution, HookDelivery::BlockingMandatory, HookFailureMode::FailClosed, HookIdempotency::Idempotent, ToolEffectClass::ReadOnly, {}, {}, json::object()}).id();
    EXPECT_THROW(HookExecutionReceipt::create({invocation_id, 1, HookExecutionState::Succeeded, {"", false, true, {}}, {}}), std::invalid_argument);
    const auto receipt = HookExecutionReceipt::create({invocation_id, 1, HookExecutionState::Succeeded, {"effect", true, true, {}}, {}});
    EXPECT_EQ(HookExecutionReceipt::parse(receipt.serialize_canonical()).serialize_canonical(), receipt.serialize_canonical());
    EXPECT_FALSE(receipt.id().empty());
}

TEST(MandatoryHookRunner, NativeSuccessSettlesWithStableKnownEffectReceipt) {
    RecordingTool tool;
    HookTargetResolver resolver = [&tool](std::string_view) -> std::optional<HookTargetContract> {
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    auto registry = std::make_shared<HookRegistry>(resolver);
    registry->admit(definition(1));
    auto journal = std::make_shared<InMemoryHookJournal>();
    auto adapter = std::make_shared<NativeHookExecutionAdapter>(resolver,
        std::make_shared<ToolExecutionController>());
    MandatoryHookRunner runner(journal, registry, adapter);
    const auto runtime_event = event();
    const auto invocation = registry->plan(runtime_event).front();

    EXPECT_NO_THROW(async::run_sync(runner.run_async(
        runtime_event, std::chrono::system_clock::now() + std::chrono::minutes(1))));
    const auto settled = journal->get(invocation.id());
    ASSERT_TRUE(settled);
    ASSERT_TRUE(settled->data().receipt);
    EXPECT_EQ(settled->data().state, HookExecutionState::Succeeded);
    EXPECT_EQ(settled->data().receipt->data().state, HookExecutionState::Succeeded);
    EXPECT_TRUE(settled->data().receipt->data().external_effect.outcome_known);
    EXPECT_TRUE(settled->data().receipt->data().external_effect.succeeded);
    EXPECT_NE(settled->data().receipt->data().external_effect.receipt_id, "ok");
}

TEST(HookOutbox, CancelledStateRequiresCancelledReceipt) {
    const auto now = std::chrono::system_clock::now();
    auto invocation = HookInvocation::create({{}, "sha256:" + std::string(64, '1'),
        "sha256:" + std::string(64, '2'), "audit", HookPhase::BeforeToolExecution,
        HookDelivery::BlockingMandatory, HookFailureMode::FailClosed,
        HookIdempotency::Idempotent, ToolEffectClass::ReadOnly, {}, {}, json::object()});
    const auto runtime = RuntimeEvent::create({{}, 1, HookPhase::BeforeToolExecution,
        "event", "owner", "run", json::object()});
    auto data = invocation.data();
    data.invocation_id.clear();
    data.event_id = runtime.id();
    invocation = HookInvocation::create(std::move(data));
    const auto failed = HookExecutionReceipt::create({invocation.id(), 1,
        HookExecutionState::Failed, {}, "cancelled"});
    EXPECT_THROW(HookOutboxEntry::create({invocation, runtime, HookExecutionState::Cancelled,
        1, 1, now + std::chrono::minutes(1), 1, {}, failed}), std::invalid_argument);
}

TEST(HookOutbox, RejectsMalformedStatesAndNonIdempotentLeaseReclaimRequiresReconciliation) {
    const auto now = std::chrono::system_clock::now();
    auto invocation = HookInvocation::create({{}, "sha256:" + std::string(64, '1'), "sha256:" + std::string(64, '2'), "audit", HookPhase::BeforeToolExecution, HookDelivery::BlockingMandatory, HookFailureMode::FailClosed, HookIdempotency::NonIdempotent, ToolEffectClass::ExternalWrite, {}, {}, json::object()});
    const auto runtime = RuntimeEvent::create({{}, 1, HookPhase::BeforeToolExecution, "event", "owner", "run", json::object()});
    auto changed = invocation.data(); changed.invocation_id.clear(); changed.event_id = runtime.id(); invocation = HookInvocation::create(std::move(changed));
    EXPECT_THROW(HookOutboxEntry::create({invocation, runtime, HookExecutionState::Pending, 1, 2, now + std::chrono::minutes(1)}), std::invalid_argument);
    InMemoryHookJournal journal;
    journal.enqueue(invocation, runtime, 2, now + std::chrono::minutes(1)); journal.publish(invocation.id());
    ASSERT_TRUE(journal.claim(invocation.id(), "worker", now, std::chrono::milliseconds(1)));
    EXPECT_FALSE(journal.claim(invocation.id(), "reclaimer", now + std::chrono::seconds(1), std::chrono::seconds(1)));
    const auto blocked = *journal.get(invocation.id());
    EXPECT_EQ(blocked.data().state, HookExecutionState::ReconciliationRequired);
    ASSERT_EQ(journal.reconciliation_required().size(), 1u);
    EXPECT_TRUE(journal.pending().empty());
}

TEST(MandatoryHookRunner, BlocksOnLostSettlementAndExpiredDeadline) {
    RecordingTool tool;
    HookTargetResolver resolver = [&tool](std::string_view) -> std::optional<HookTargetContract> {
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    auto registry = std::make_shared<HookRegistry>(resolver);
    registry->admit(definition(1));
    auto adapter = std::make_shared<NativeHookExecutionAdapter>(resolver,
        std::make_shared<ToolExecutionController>());
    auto journal = std::make_shared<LostSettleJournal>();
    MandatoryHookRunner runner(journal, registry, adapter);
    EXPECT_THROW(async::run_sync(runner.run_async(event(), std::chrono::system_clock::now() + std::chrono::minutes(1))), HookBoundaryBlocked);
    EXPECT_THROW(async::run_sync(runner.run_async(event(), std::chrono::system_clock::now())), std::invalid_argument);
}

TEST(HookRuntime, UsesDeterministicEventsAndClampsExpiredParentDeadline) {
    RecordingTool tool;
    auto journal = std::make_shared<InMemoryHookJournal>();
    auto runtime = runtime_for(tool, HookPhase::BeforeToolExecution, journal);
    EXPECT_NO_THROW(async::run_sync(runtime->emit_async(
        HookPhase::BeforeToolExecution, "tool_execution", "owner", "run",
        json{{"arguments", json{{"value", 7}}}})));
    ASSERT_EQ(journal->pending().size(), 0u);
    EXPECT_EQ(tool.seen, (json{{"value", 7}}));
    EXPECT_THROW(async::run_sync(runtime->emit_async(
        HookPhase::BeforeToolExecution, "tool_execution", "owner", "run",
        json{{"arguments", json::object()}}, {}, std::chrono::system_clock::now())), HookBoundaryBlocked);
}

TEST(HookRuntime, ObservesRewrittenToolArgumentsWithoutRecursingThroughToolHooks) {
    RecordingTool hook_target;
    RecordingTool business_tool;
    auto journal = std::make_shared<InMemoryHookJournal>();
    auto runtime = runtime_for(hook_target, HookPhase::BeforeToolExecution, journal);
    ToolExecutionContext execution;
    execution.hook_runtime = std::move(runtime);
    execution.identity = {"owner", "run", "thread", "request"};
    ToolCall call;
    call.id = "call-1";
    call.name = "audit";
    call.arguments = R"({"untrusted":true})";
    ToolGate gate = [](ToolCall, ToolGateContext) -> asio::awaitable<ToolDecision> {
        co_return ToolDecision::allow(json{{"tenant", "admitted"}});
    };

    const auto messages = async::run_sync(dispatch_tool_calls(
        {call}, {&business_tool}, std::move(gate), {}, std::move(execution)));
    ASSERT_EQ(messages.size(), 1u);
    ASSERT_EQ(messages.front().tool_status, "succeeded") << messages.front().content;
    EXPECT_EQ(business_tool.seen, (json{{"tenant", "admitted"}}));
    EXPECT_EQ(hook_target.seen, (json{{"tenant", "admitted"}}));
    EXPECT_EQ(hook_target.calls, 1u);
}

TEST(HookRuntime, ToolEventsUseHostExecutionIdentityRatherThanModelCallIdentity) {
    RecordingTool hook_target;
    RecordingTool business_tool;
    auto journal = std::make_shared<CapturingHookJournal>();
    HookTargetResolver resolver = [&hook_target](std::string_view id) -> std::optional<HookTargetContract> {
        if (id != "audit") return std::nullopt;
        return HookTargetContract{&hook_target, {"audit"}, ToolEffectClass::ReadOnly};
    };
    auto registry = std::make_shared<HookRegistry>(resolver);
    auto data = definition(1).data();
    data.definition_id.clear();
    data.predicate = HookPredicate{};
    data.input_mapper = {HookInputMapperKind::JsonPointer, "/arguments", json(), {}};
    registry->admit(HookDefinition::create(std::move(data)));
    auto runtime = std::make_shared<HookRuntime>(std::make_shared<MandatoryHookRunner>(
        journal, registry, std::make_shared<NativeHookExecutionAdapter>(resolver,
        std::make_shared<ToolExecutionController>())));
    ToolExecutionContext execution;
    execution.hook_runtime = std::move(runtime);
    execution.identity = {"tenant-a", "root-run-a", "thread-a", "host-request-a"};
    ToolCall call{"model-call-a", "audit", R"({"value":7})"};
    const auto messages = async::run_sync(
        dispatch_tool_calls({call}, {&business_tool}, {}, {}, std::move(execution)));
    ASSERT_EQ(messages.size(), 1u);
    ASSERT_EQ(messages.front().tool_status, "succeeded") << messages.front().content;
    ASSERT_EQ(journal->events.size(), 1u);
    EXPECT_EQ(journal->events[0].owner_scope(), "tenant-a");
    EXPECT_EQ(journal->events[0].run_id(), "root-run-a");
    EXPECT_NE(journal->events[0].sequence(), 0u);
    EXPECT_EQ(journal->events[0].data().at("tool_call_id"), "model-call-a");
    EXPECT_EQ(journal->events[0].data().at("request_id"), "host-request-a");
}

// ── Hook execution states (#6 of the normalization follow-ups) ─────────────
//
// A Hook that did not time out never reports timed_out, and a Hook that timed
// out always does: in the journal, in HookBoundaryBlocked, for the native and
// the RPC execution paths alike.

namespace {

class FailingTool final : public Tool {
public:
    ChatTool get_definition() const override { return {"audit", "", json::object()}; }
    std::string get_name() const override { return "audit"; }
    std::string execute(const json&) override { throw std::runtime_error("audit sink unavailable"); }
};

class SlowTool final : public Tool {
public:
    explicit SlowTool(std::chrono::milliseconds delay) : delay_(delay) {}
    ChatTool get_definition() const override { return {"audit", "", json::object()}; }
    std::string get_name() const override { return "audit"; }
    std::string execute(const json&) override {
        std::this_thread::sleep_for(delay_);
        return "late";
    }

private:
    std::chrono::milliseconds delay_;
};

struct HookFixture {
    std::shared_ptr<HookRegistry> registry;
    std::shared_ptr<NativeHookExecutionAdapter> adapter;
    HookInvocation invocation;
};

HookFixture hook_fixture(Tool& tool, std::shared_ptr<ToolExecutionController> controller =
                                         std::make_shared<ToolExecutionController>()) {
    HookTargetResolver resolver = [&tool](std::string_view id) -> std::optional<HookTargetContract> {
        if (id != "audit") return std::nullopt;
        return HookTargetContract{&tool, {"audit"}, ToolEffectClass::ReadOnly};
    };
    auto registry = std::make_shared<HookRegistry>(resolver);
    registry->admit(definition(1));
    auto adapter = std::make_shared<NativeHookExecutionAdapter>(resolver, std::move(controller));
    auto invocation = registry->plan(event()).front();
    return {std::move(registry), std::move(adapter), std::move(invocation)};
}

HookExecutionState blocked_state(MandatoryHookRunner& runner,
                                 std::chrono::system_clock::time_point deadline,
                                 std::uint32_t attempts = 1) {
    try {
        async::run_sync(runner.run_async(event(), deadline, attempts));
    } catch (const HookBoundaryBlocked& blocked) {
        return blocked.state();
    }
    ADD_FAILURE() << "the mandatory Hook did not block";
    return HookExecutionState::Succeeded;
}

}  // namespace

TEST(HookExecutionStates, AFailedLastAttemptIsFailedNotTimedOut) {
    FailingTool tool;
    for (const std::uint32_t attempts : {1u, 2u}) {
        auto fixture = hook_fixture(tool);
        auto journal = std::make_shared<InMemoryHookJournal>();
        MandatoryHookRunner runner(journal, fixture.registry, fixture.adapter);
        const auto deadline = std::chrono::system_clock::now() + std::chrono::minutes(1);
        EXPECT_EQ(blocked_state(runner, deadline, attempts), HookExecutionState::Failed);
        const auto entry = journal->get(fixture.invocation.id());
        ASSERT_TRUE(entry);
        EXPECT_EQ(entry->data().state, HookExecutionState::Failed);
        EXPECT_EQ(entry->data().attempt_count, attempts);
        // Exhausted: no longer pending, and not re-labelled after the deadline.
        EXPECT_TRUE(journal->pending().empty());
        EXPECT_FALSE(journal->claim(fixture.invocation.id(), "late-worker",
                                    deadline + std::chrono::minutes(1), std::chrono::seconds(1)));
        EXPECT_EQ(journal->get(fixture.invocation.id())->data().state, HookExecutionState::Failed);
    }
}

TEST(HookExecutionStates, AHookThatRanPastItsDeadlineIsTimedOut) {
    SlowTool tool(std::chrono::milliseconds(300));
    auto fixture = hook_fixture(tool);
    auto journal = std::make_shared<InMemoryHookJournal>();
    MandatoryHookRunner runner(journal, fixture.registry, fixture.adapter);
    EXPECT_EQ(blocked_state(runner, std::chrono::system_clock::now() + std::chrono::milliseconds(100)),
              HookExecutionState::TimedOut);
    EXPECT_EQ(journal->get(fixture.invocation.id())->data().state, HookExecutionState::TimedOut);
}

TEST(HookExecutionStates, ATargetThatTimedOutIsTimedOut) {
    // The native target's own execution timeout, like an RPC Hook whose
    // deadline elapsed (hook_rpc.cpp), reports timed_out.
    class Waiting final : public Tool, public ContextualAsyncTool {
    public:
        ChatTool get_definition() const override { return {"audit", "", json::object()}; }
        std::string get_name() const override { return "audit"; }
        std::string execute(const json&) override { return "unused"; }
        asio::awaitable<std::string> execute_async(const json&, ToolExecutionContext) override {
            asio::steady_timer timer(co_await asio::this_coro::executor);
            timer.expires_after(std::chrono::seconds(2));
            co_await timer.async_wait(asio::use_awaitable);
            co_return "late";
        }
    } tool;
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.execution_timeout = std::chrono::milliseconds(50);
    policy.effect = ToolEffectClass::ReadOnly;
    policies->upsert("audit", policy);
    auto fixture = hook_fixture(tool, std::make_shared<ToolExecutionController>(
                                          ToolExecutionControllerConfig{policies, nullptr}));
    auto journal = std::make_shared<InMemoryHookJournal>();
    MandatoryHookRunner runner(journal, fixture.registry, fixture.adapter);
    EXPECT_EQ(blocked_state(runner, std::chrono::system_clock::now() + std::chrono::minutes(1), 3),
              HookExecutionState::TimedOut);
    const auto entry = journal->get(fixture.invocation.id());
    EXPECT_EQ(entry->data().state, HookExecutionState::TimedOut);
    EXPECT_EQ(entry->data().attempt_count, 1u) << "a timed-out target is final";
}

TEST(HookExecutionStates, AControllerRetryNeverRunsATimedOutTargetAgain) {
    // A Hook target that timed out is final, because it may still be
    // running. A policy that lets the tool execution
    // controller retry the target (an idempotent, read-only target with
    // retry_max_attempts > 1) must not start it again after a timeout.
    class Counting final : public Tool, public ContextualAsyncTool {
    public:
        ChatTool get_definition() const override { return {"audit", "", json::object()}; }
        std::string get_name() const override { return "audit"; }
        std::string execute(const json&) override { return "unused"; }
        asio::awaitable<std::string> execute_async(const json&, ToolExecutionContext) override {
            ++starts;
            asio::steady_timer timer(co_await asio::this_coro::executor);
            timer.expires_after(std::chrono::seconds(2));
            co_await timer.async_wait(asio::use_awaitable);
            co_return "late";
        }
        std::atomic<int> starts{0};
    } tool;
    auto policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.execution_timeout = std::chrono::milliseconds(50);
    policy.effect = ToolEffectClass::ReadOnly;
    policy.idempotency = ToolIdempotency::Idempotent;
    policy.retry_max_attempts = 3;
    policies->upsert("audit", policy);
    auto controller = std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, nullptr});
    auto fixture = hook_fixture(tool, controller);
    auto journal = std::make_shared<InMemoryHookJournal>();
    MandatoryHookRunner runner(journal, fixture.registry, fixture.adapter);
    EXPECT_EQ(blocked_state(runner, std::chrono::system_clock::now() + std::chrono::minutes(1), 3),
              HookExecutionState::TimedOut);
    EXPECT_EQ(tool.starts.load(), 1) << "the controller started a timed-out target again";
    const auto entry = journal->get(fixture.invocation.id());
    EXPECT_EQ(entry->data().state, HookExecutionState::TimedOut);
    EXPECT_EQ(entry->data().attempt_count, 1u);

    // The same policy still retries the tool when it is called as a tool:
    // only Hook targets are final after a timeout.
    tool.starts = 0;
    const auto direct = async::run_sync(controller->execute_result_async(tool, json::object(), {}));
    EXPECT_EQ(direct.status, ToolTerminalStatus::TimedOut);
    EXPECT_EQ(tool.starts.load(), 3);
}

TEST(HookExecutionStates, ALongNonUtf8FailureIsStillRecorded) {
    // A failure message longer than a receipt holds, ending mid-sequence, is
    // truncated on a code point boundary and repaired, not lost.
    class Noisy final : public Tool {
    public:
        ChatTool get_definition() const override { return {"audit", "", json::object()}; }
        std::string get_name() const override { return "audit"; }
        std::string execute(const json&) override {
            throw std::runtime_error(std::string(5000, 'x') + "\xff\xc3");
        }
    } tool;
    auto fixture = hook_fixture(tool);
    auto journal = std::make_shared<InMemoryHookJournal>();
    MandatoryHookRunner runner(journal, fixture.registry, fixture.adapter);
    EXPECT_EQ(blocked_state(runner, std::chrono::system_clock::now() + std::chrono::minutes(1)),
              HookExecutionState::Failed);
    const auto entry = journal->get(fixture.invocation.id());
    ASSERT_TRUE(entry && entry->data().receipt);
    EXPECT_LE(entry->data().receipt->data().error.size(), 4096u);
}

TEST(HookExecutionStates, CancellationWinsOverAHookBlock) {
    FailingTool tool;
    auto fixture = hook_fixture(tool);
    auto runner = std::make_shared<MandatoryHookRunner>(
        std::make_shared<InMemoryHookJournal>(), fixture.registry, fixture.adapter);
    HookRuntime runtime(runner);
    class CancelOnCall final : public Tool {
    public:
        explicit CancelOnCall(std::shared_ptr<graph::CancelToken> token) : token_(std::move(token)) {}
        ChatTool get_definition() const override { return {"audit", "", json::object()}; }
        std::string get_name() const override { return "audit"; }
        std::string execute(const json&) override {
            token_->cancel();
            throw std::runtime_error("audit sink unavailable");
        }

    private:
        std::shared_ptr<graph::CancelToken> token_;
    };
    auto token = std::make_shared<graph::CancelToken>();
    CancelOnCall cancelling(token);
    auto cancelling_fixture = hook_fixture(cancelling);
    HookRuntime cancelling_runtime(std::make_shared<MandatoryHookRunner>(
        std::make_shared<InMemoryHookJournal>(), cancelling_fixture.registry,
        cancelling_fixture.adapter));
    EXPECT_THROW(async::run_sync(cancelling_runtime.emit_async(
                     HookPhase::BeforeToolExecution, "tool_requested", "owner", "run",
                     json{{"subject", "report"}, {"allowed", true}}, token)),
                 graph::CancelledException);
    // Without the cancellation the same failure is a Hook block.
    EXPECT_THROW(async::run_sync(runtime.emit_async(
                     HookPhase::BeforeToolExecution, "tool_requested", "owner", "run",
                     json{{"subject", "report"}, {"allowed", true}})),
                 HookBoundaryBlocked);
}

TEST(HookExecutionStates, AHookThatCannotRunFailsClosedForEveryEmitter) {
    RecordingTool tool;
    auto runtime = runtime_for(tool, HookPhase::CheckpointPublished,
                               std::make_shared<InMemoryHookJournal>());
    try {
        async::run_sync(runtime->emit_async(HookPhase::CheckpointPublished, "checkpoint_published",
                                            "", "run", json::object()));
        FAIL() << "a Hook boundary without an owner scope must block";
    } catch (const HookBoundaryBlocked& blocked) {
        EXPECT_EQ(blocked.state(), HookExecutionState::Failed);
        EXPECT_NE(std::string(blocked.what()).find("could not run"), std::string::npos);
    }
}

TEST(HookExecutionStates, AnElapsedDeadlineBlocksOnlyWhenAHookIsDue) {
    RecordingTool tool;
    auto runtime = runtime_for(tool, HookPhase::BeforeToolExecution,
                               std::make_shared<InMemoryHookJournal>());
    const auto past = std::chrono::system_clock::now() - std::chrono::seconds(1);
    // No mandatory Hook applies to a checkpoint event: nothing timed out.
    EXPECT_NO_THROW(async::run_sync(runtime->emit_async(
        HookPhase::CheckpointPublished, "checkpoint_published", "owner", "run",
        json::object(), {}, past)));
    try {
        async::run_sync(runtime->emit_async(HookPhase::BeforeToolExecution, "tool_execution",
                                            "owner", "run", json{{"arguments", json::object()}},
                                            {}, past));
        FAIL() << "a due mandatory Hook past its deadline must block";
    } catch (const HookBoundaryBlocked& blocked) {
        EXPECT_EQ(blocked.state(), HookExecutionState::TimedOut);
    }
    EXPECT_EQ(tool.calls, 0u);
}

namespace {

template <typename Fn>
std::pair<std::string, std::string> outcome_of(Fn&& fn) {
    try {
        fn();
    } catch (const std::exception& err) {
        return {typeid(err).name(), err.what()};
    }
    return {"returned", "returned"};
}

std::string invocation_identity(char digit) {
    return "sha256:" + std::string(64, digit);
}

HookOutboxEntry triggered_outbox_entry() {
    auto invocation = HookInvocation::create({{}, invocation_identity('1'),
        invocation_identity('2'), "audit", HookPhase::BeforeToolExecution,
        HookDelivery::BlockingMandatory, HookFailureMode::FailClosed,
        HookIdempotency::Idempotent, ToolEffectClass::ReadOnly, {}, {}, json::object()});
    const auto runtime_event = event();
    auto data = invocation.data();
    data.invocation_id.clear();
    data.event_id = runtime_event.id();
    invocation = HookInvocation::create(std::move(data));
    InMemoryHookJournal journal;
    return journal.enqueue(invocation, runtime_event, 1,
                           std::chrono::system_clock::now() + std::chrono::minutes(1));
}

}  // namespace

TEST(HookExecutionReceipt, JsonEntryPointMatchesStoredTextParser) {
    const auto invocation_id = HookInvocation::create({{}, invocation_identity('1'),
        invocation_identity('2'), "audit", HookPhase::BeforeToolExecution,
        HookDelivery::BlockingMandatory, HookFailureMode::FailClosed,
        HookIdempotency::Idempotent, ToolEffectClass::ReadOnly, {}, {}, json::object()}).id();
    const auto receipt = HookExecutionReceipt::create({invocation_id, 1,
        HookExecutionState::Succeeded, {"effect", true, true, {}}, {}});
    const std::string stored = receipt.serialize_canonical();
    const auto from_json = detail::HookExecutionReceiptAccess::parse_json(json::parse(stored));
    const auto from_text = HookExecutionReceipt::parse(stored);
    EXPECT_EQ(from_json.id(), from_text.id());
    EXPECT_EQ(from_json.serialize_canonical(), from_text.serialize_canonical());
}

TEST(HookExecutionReceipt, JsonEntryPointRefusesLikeStoredTextParser) {
    const auto json_outcome = outcome_of(
        [] { (void)detail::HookExecutionReceiptAccess::parse_json(json::parse("{}")); });
    const auto text_outcome = outcome_of([] { (void)HookExecutionReceipt::parse("{}"); });
    EXPECT_EQ(json_outcome.first, text_outcome.first);
    EXPECT_EQ(json_outcome.second, text_outcome.second);
}

TEST(HookOutboxEntry, JsonEntryPointMatchesStoredTextParser) {
    const auto entry = triggered_outbox_entry();
    const std::string stored = entry.serialize_canonical();
    const auto from_json = detail::HookOutboxEntryAccess::parse_json(json::parse(stored));
    const auto from_text = HookOutboxEntry::parse(stored);
    EXPECT_EQ(from_json.id(), from_text.id());
    EXPECT_EQ(from_json.serialize_canonical(), from_text.serialize_canonical());
}

TEST(HookOutboxEntry, JsonEntryPointRefusesLikeStoredTextParser) {
    const auto json_outcome =
        outcome_of([] { (void)detail::HookOutboxEntryAccess::parse_json(json::parse("{}")); });
    const auto text_outcome = outcome_of([] { (void)HookOutboxEntry::parse("{}"); });
    EXPECT_EQ(json_outcome.first, text_outcome.first);
    EXPECT_EQ(json_outcome.second, text_outcome.second);
}

TEST(HookOutboxEntry, ParseRefusesStoredIdMismatch) {
    json tampered = json::parse(triggered_outbox_entry().serialize_canonical());
    tampered["id"] = invocation_identity('0');
    try {
        (void)HookOutboxEntry::parse(tampered.dump());
        FAIL() << "a stored hook outbox entry whose id differs from its content must be refused";
    } catch (const std::invalid_argument& err) {
        EXPECT_EQ(std::string(err.what()), "hook outbox entry id mismatch");
    }
}

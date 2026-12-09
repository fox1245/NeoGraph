#pragma once

#include "../../src/program/canonical_json.h"
#include "../../src/program/record_v3_tuple.h"
#include "record_v3_oracle.h"

#include <neograph/program/admission.h>
#include <neograph/program/bundle.h>
#include <neograph/program/child_relation.h>
#include <neograph/program/child_synthesis.h>
#include <neograph/program/command_journal.h>
#include <neograph/program/event.h>
#include <neograph/program/fork.h>
#include <neograph/program/graph_migration.h>
#include <neograph/program/invocation.h>
#include <neograph/program/journal.h>
#include <neograph/program/lineage.h>
#include <neograph/program/migration.h>
#include <neograph/program/module.h>
#include <neograph/program/pending.h>
#include <neograph/program/replacement.h>
#include <neograph/program/registry.h>
#include <neograph/program/result.h>
#include <neograph/program/run_record.h>
#include <neograph/program/transition_store.h>
#include <neograph/program/version.h>

#include <neograph/graph/engine.h>
#include <neograph/hook_outbox.h>
#include <neograph/runtime_context.h>

#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/use_future.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace record_v3_cases {

using namespace neograph::program;
using namespace neograph::graph;
using neograph::json;

inline std::string digest(char c) {
    return "sha256:" + std::string(64, c);
}

inline ProgramEvent event(ProgramEventKind kind, ProgramEventPayload payload) {
    ProgramEvent value;
    value.sequence           = 7;
    value.timestamp_ms       = 1700000000123;
    value.run_id             = "run-golden";
    value.program_version_id = digest('a');
    value.bundle_id          = digest('b');
    value.operation_id       = "root";
    value.core_generation_id = digest('c');
    value.core_run_id        = program_root_core_thread_id(value.run_id, digest('c'));
    value.trace_id           = "trace-golden";
    value.attempt            = 2;
    value.kind               = kind;
    value.payload            = std::move(payload);
    return ProgramEvent::create(std::move(value));
}

inline ProgramEvent core(TypedGraphEvent payload) {
    return event(ProgramEventKind::Core, std::move(payload));
}

inline std::vector<std::pair<std::string, ProgramEvent>> events() {
    RunBudget budget{1000, 200, 300, 4, 50, 60, 2, 3, 9};
    RunBudget retries = budget;
    retries.max_node_retries = 5;
    const CoreCheckpointIdentity checkpoint{
        "main", digest('c'), program_root_core_thread_id("run-golden", digest('c')),
        "checkpoint-1", 1};
    return {
        {"started", event(ProgramEventKind::Started, ProgramStartedEvent{budget})},
        {"started_node_retries", event(ProgramEventKind::Started, ProgramStartedEvent{retries})},
        {"operation_started",
         event(ProgramEventKind::OperationStarted, ProgramOperationEvent{"call_core", digest('d')})},
        {"node_start", core(NodeStartEvent{"a", 2, json{{"k", 1}}})},
        {"node_start_bare", core(NodeStartEvent{"b", std::nullopt, json()})},
        {"node_end", core(NodeEndEvent{"a", "b", 3, json{{"x", "y"}}})},
        {"node_end_bare", core(NodeEndEvent{"a", std::nullopt, 0, json()})},
        {"llm_token", core(LlmTokenEvent{"llm", "tok\"en\n\xc3\xa9"})},
        {"channel_write", core(ChannelWriteEvent{"a", "counter", json(42)})},
        {"state_snapshot",
         core(StateSnapshotEvent{json{{"counter", -3}, {"list", json::array({1, 2.5, "s", nullptr})}}})},
        {"routing", core(RoutingEvent{"c", {"x", "y"}, 4, json{{"why", "because"}}})},
        {"routing_bare", core(RoutingEvent{std::nullopt, {}, std::nullopt, json()})},
        {"send_dispatch",
         core(SendDispatchEvent{{Send{"t1", json{{"i", 1}}, "src"}, Send{"t2", json(), ""}}})},
        {"interrupt", core(InterruptEvent{"n", "before", "cp-1", json{{"q", true}}})},
        {"interrupt_bare", core(InterruptEvent{"n", std::nullopt, std::nullopt, json()})},
        {"error", core(ErrorEvent{"n", "boom", json{{"code", 7}}})},
        {"raw", core(RawGraphEvent{GraphEvent{GraphEvent::Type::LLM_TOKEN, "raw-node", json{{"r", 1}}}})},
        {"emit",
         event(ProgramEventKind::Emit,
               ProgramEmitEvent{"emit-op", json{{"value", json::array({"a", 1, nullptr, false})}}})},
        {"checkpoint_published",
         event(ProgramEventKind::CheckpointPublished, ProgramCheckpointEvent{checkpoint})},
        {"terminal",
         event(ProgramEventKind::Terminal, ProgramTerminalEvent{ProgramTerminalStatus::Completed})},
    };
}

inline RunBudget run_budget() {
    return {1000, 100, 100, 1, 1, 10, 0, 0, 0};
}

inline ProgramJournalRecord first_journal() {
    return ProgramJournalRecord::create({{}, "run-golden", digest('a'), digest('b'), 1,
                                         {"root", ContinuationState::Running, 1}, run_budget(),
                                         {}, std::nullopt, 10});
}

inline ProgramJournalRecord second_journal(const ProgramJournalRecord& first) {
    RunBudget reserved{10, 5, 0, 1, 1, 2, 0, 0, 0};
    reserved.max_node_retries = 3;
    return ProgramJournalRecord::create(
        {first.id, "run-golden", digest('a'), digest('b'), 2,
         {"root", ContinuationState::Running, 1}, run_budget(), reserved,
         CoreCheckpointIdentity{"main", digest('c'),
                                program_root_core_thread_id("run-golden", digest('c')),
                                "checkpoint-2", 1},
         20});
}

inline ProgramJournalRecord journal_v2(const ProgramJournalRecord& first) {
    return ProgramJournalRecord::create(
        {first.id, "run-golden", digest('a'), digest('b'), 2,
         {"root", ContinuationState::Running, 1, 2}, run_budget(), {}, std::nullopt, 20});
}

inline RunInvocation invocation() {
    RunInvocation value;
    value.owner_scope        = "owner-golden";
    value.agent_id           = "agent-golden";
    value.program_version_id = digest('a');
    value.run_id             = "run-golden";
    value.budget             = run_budget();
    value.input              = {{"input", 1}, {"text", "h\xc3\xa9llo"}, {"list", json::array({1, -1})}};
    value.message_sequence   = 1;
    value.idempotency_key    = "idem-golden";
    value.correlation_id     = "trace-golden";
    return value;
}

inline ProgramRunRecord run_record(const ProgramJournalRecord& journal) {
    ProgramRunRecordData data;
    data.owner_scope         = "owner-golden";
    data.run_id              = journal.run_id;
    data.program_version_id  = journal.program_version_id;
    data.bundle_id           = journal.bundle_id;
    data.binding_fingerprint = digest('3');
    data.invocation          = invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = 10;
    data.updated_at_ms       = 10;
    return ProgramRunRecord::create(std::move(data));
}

inline ProgramJavaScriptCommandJournalEntry command_entry(std::uint64_t sequence, bool completed) {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence, digest('b'), 1,
        JavaScriptCommand::call_core("journal:golden", "main", json{{"input", 1}}), digest('8'),
        completed ? std::optional<json>{json{{"status", "completed"}, {"value", 2.5}}}
                  : std::nullopt});
}

inline RunBudget relation_child_grant() { return {100, 10, 10, 1, 5, 5, 0, 0, 0}; }
inline RunBudget relation_child_reservation() { return {100, 10, 10, 0, 5, 5, 0, 0, 1}; }

inline ProgramChildRecord relation_child(std::string id = "child-1",
                                         ProgramChildState state = ProgramChildState::Publishing,
                                         RunBudget grant = relation_child_grant(),
                                         std::string trace = "child-trace") {
    return ProgramChildRecord{
        std::move(id), digest('7'), "link-receipt",
        ProgramPersistedInvocation{{{"child", true}}, grant, std::move(trace), "run-1", 1}, state};
}

inline ProgramResult relation_child_result(const std::string& child_id,
                                           ProgramTerminalStatus status = ProgramTerminalStatus::Completed) {
    ProgramResultData data;
    data.status             = status;
    data.run_id             = child_id;
    data.program_version_id = digest('5');
    data.bundle_id          = digest('6');
    data.operation_id       = "root";
    data.attempt            = 1;
    data.output             = json{{"child", true}};
    data.remaining_budget   = relation_child_grant();
    data.checkpoint =
        CoreCheckpointIdentity{"main", digest('4'), program_root_core_thread_id(child_id, digest('4')),
                               "checkpoint-1", 1};
    if (status == ProgramTerminalStatus::Cancelled)
        data.failure = ProgramFailure{"P_TEST", "cancelled", "root", "main", 1, json::object()};
    return ProgramResult::create(std::move(data));
}

inline ProgramJavaScriptCommandJournalEntry command_await_entry() {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        3, digest('b'), 1, JavaScriptCommand::call_core("journal:golden", "main", json{{"input", 1}}), digest('8'),
        std::nullopt, std::nullopt, json{{"root.await.1", 1700000000000LL}}});
}

inline ProgramJavaScriptCommandJournalEntry command_settled_entry() {
    const auto member = JavaScriptCommand::call_core("journal:golden", "main", json{{"input", 1}});
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        2, digest('b'), 1, JavaScriptCommand::join("journal:golden", "all", {member}), std::nullopt,
        std::nullopt, json{{"root.join.0", json{{"status", "completed"}}}}, std::nullopt});
}

inline ModuleLinkReceipt module_link() {
    ModuleLinkReceiptData data;
    data.owner_scope                       = "owner-a";
    data.parent_module_id                  = digest('1');
    data.dependency_merkle_root            = digest('2');
    data.child_name                        = "child_0";
    data.child_program_version_id          = digest('3');
    data.child_bundle_id                   = digest('4');
    data.child_input_contract_fingerprint  = digest('5');
    data.child_output_contract_fingerprint = digest('6');
    data.budget                            = BudgetLimits{100, 10, 7, 1, 80, 8, 1, 0, 0};
    data.minimum_execution_guarantee       = ExecutionGuarantee::Unmanaged;
    return ModuleLinkReceipt::create(std::move(data));
}

inline ProgramPendingEffect pending_effect_ambiguous(std::string core_interrupt_id = {}) {
    ProgramPendingEffectData data;
    data.operation_id         = "root";
    data.call_id              = "call-1";
    data.effect_id            = "effect-1";
    data.result_schema        = json{{"type", "object"}};
    data.payload              = json{{"charge", 42}};
    data.expires_at_unix_ms   = 60000;
    data.effect_mode          = EffectMode::Brokered;
    data.idempotency          = ProgramEffectIdempotency::NonIdempotent;
    data.core_node            = "main";
    data.core_interrupt_value = json{{"effect", "charge"}};
    data.state                = ProgramPendingState::Ambiguous;
    data.core_interrupt_id    = std::move(core_interrupt_id);
    return ProgramPendingEffect(std::move(data));
}

inline ProgramPendingInput pending_input_absent() {
    ProgramPendingInputData data;
    data.operation_id         = "root";
    data.call_id              = "call-1";
    data.kind                 = ProgramPendingInputKind::Input;
    data.result_schema        = json{{"type", "object"}};
    data.payload              = json{{"question", "continue"}};
    data.expires_at_unix_ms   = 60000;
    data.core_node            = "main";
    data.core_interrupt_value = json{{"await", 1}};
    data.state                = ProgramPendingState::Awaiting;
    return ProgramPendingInput(std::move(data));
}

inline ProgramPendingInput pending_input_null_result() {
    ProgramPendingInputData data;
    data.operation_id         = "root";
    data.call_id              = "call-1";
    data.kind                 = ProgramPendingInputKind::CapabilityResult;
    data.result_schema        = json{{"type", "null"}};
    data.payload              = json{{"input", 2}};
    data.expires_at_unix_ms   = 60000;
    data.core_node            = "main";
    data.core_interrupt_value = json{{"await", 2}};
    data.state                = ProgramPendingState::Consumed;
    data.consumed_result      = json(nullptr);
    data.core_interrupt_id    = "interrupt-1";
    return ProgramPendingInput(std::move(data));
}

inline ProgramPendingInput pending_input_value_result() {
    ProgramPendingInputData data;
    data.operation_id         = "root";
    data.call_id              = "call-1";
    data.kind                 = ProgramPendingInputKind::CapabilityResult;
    data.result_schema        = json{{"type", "object"}};
    data.payload              = json{{"input", 3}};
    data.expires_at_unix_ms   = 60000;
    data.core_node            = "main";
    data.core_interrupt_value = json{{"await", 3}};
    data.state                = ProgramPendingState::Consumed;
    data.consumed_result      = json{{"status", "completed"}, {"value", 2.5}};
    data.core_interrupt_id    = "interrupt-2";
    return ProgramPendingInput(std::move(data));
}

inline ProgramPendingEffect pending_effect_absent() {
    ProgramPendingEffectData data;
    data.operation_id         = "root";
    data.call_id              = "call-1";
    data.effect_id            = "effect-1";
    data.result_schema        = json{{"type", "object"}};
    data.payload              = json{{"charge", 42}};
    data.expires_at_unix_ms   = 60000;
    data.effect_mode          = EffectMode::Brokered;
    data.idempotency          = ProgramEffectIdempotency::Idempotent;
    data.core_node            = "main";
    data.core_interrupt_value = json{{"effect", "charge"}};
    data.state                = ProgramPendingState::Awaiting;
    data.reconciliation       = ProgramEffectReconciliation::None;
    return ProgramPendingEffect(std::move(data));
}

inline ProgramPendingEffect pending_effect_null_result() {
    ProgramPendingEffectData data;
    data.operation_id         = "root";
    data.call_id              = "call-1";
    data.effect_id            = "effect-1";
    data.result_schema        = json{{"type", "null"}};
    data.payload              = json{{"charge", 43}};
    data.expires_at_unix_ms   = 60000;
    data.effect_mode          = EffectMode::Brokered;
    data.idempotency          = ProgramEffectIdempotency::NonIdempotent;
    data.core_node            = "main";
    data.core_interrupt_value = json{{"effect", "charge"}};
    data.state                = ProgramPendingState::Consumed;
    data.reconciliation       = ProgramEffectReconciliation::Completed;
    data.reconciled_result    = json(nullptr);
    data.core_interrupt_id    = "interrupt-1";
    return ProgramPendingEffect(std::move(data));
}

inline ProgramPendingEffect pending_effect_value_result() {
    ProgramPendingEffectData data;
    data.operation_id         = "root";
    data.call_id              = "call-1";
    data.effect_id            = "effect-1";
    data.result_schema        = json{{"type", "object"}};
    data.payload              = json{{"charge", 44}};
    data.expires_at_unix_ms   = 60000;
    data.effect_mode          = EffectMode::Brokered;
    data.idempotency          = ProgramEffectIdempotency::NonIdempotent;
    data.core_node            = "main";
    data.core_interrupt_value = json{{"effect", "charge"}};
    data.state                = ProgramPendingState::Consumed;
    data.reconciliation       = ProgramEffectReconciliation::Completed;
    data.reconciled_result    = json{{"status", "completed"}, {"value", 2.5}};
    data.core_interrupt_id    = "interrupt-2";
    return ProgramPendingEffect(std::move(data));
}

inline ProgramEffectOutboxEntry effect_outbox_entry() {
    return ProgramEffectOutboxEntry(1, pending_effect_ambiguous());
}

inline ProgramExecutionLease execution_lease() {
    ProgramExecutionLeaseData data;
    data.owner_scope        = "owner-golden";
    data.run_id             = "run-golden";
    data.attempt            = 1;
    data.program_version_id = digest('a');
    data.bundle_id          = digest('b');
    data.core_name          = "main";
    data.core_generation_id = digest('c');
    data.core_thread_id     = program_root_core_thread_id(data.run_id, data.core_generation_id);
    data.holder_id          = digest('9');
    data.acquired_at_ms     = 1700000000123;
    data.expires_at_ms      = 1700000030123;
    return ProgramExecutionLease(std::move(data));
}

inline ProgramReplacementReceipt replacement_receipt() {
    ProgramReplacementReceiptData data;
    data.owner_scope                  = "owner-golden";
    data.lineage_id                   = digest('1');
    data.source_generation            = 3;
    data.source_generation_id         = digest('2');
    data.source_lineage_head_id       = digest('3');
    data.source_run_id                = "run-source";
    data.source_run_record_id         = digest('4');
    data.source_journal_head          = digest('5');
    data.source_program_version_id    = digest('6');
    data.source_bundle_id             = digest('7');
    data.checkpoint_coordinate_id     = digest('8');
    data.checkpoint_entry_id          = digest('9');
    data.handoff_value_identity       = digest('a');
    data.target_generation            = 4;
    data.target_run_id                = "run-target";
    data.target_program_version_id    = digest('b');
    data.target_bundle_id             = digest('c');
    data.target_input_identity        = digest('d');
    data.target_invocation_id         = digest('e');
    data.target_binding_fingerprint   = digest('f');
    data.target_initial_run_record_id = digest('0');
    data.target_initial_journal_head  = digest('1');
    return ProgramReplacementReceipt(std::move(data));
}

inline ProgramRuntimeStateTransferReceipt runtime_state_transfer_receipt() {
    ProgramRuntimeStateTransferReceiptData data;
    data.owner_scope                  = "owner-golden";
    data.lineage_id                   = digest('1');
    data.source_generation_id         = digest('2');
    data.source_lineage_head_id       = digest('3');
    data.source_run_id                = "run-source";
    data.source_run_record_id         = digest('4');
    data.source_journal_head          = digest('5');
    data.target_generation            = 2;
    data.target_run_id                = "run-target";
    data.target_initial_run_record_id = digest('6');
    data.target_initial_journal_head  = digest('7');
    data.source_context_epoch_ids     = {digest('8'), digest('9')};
    data.target_context_epoch_id      = digest('a');
    data.hook_references              = {{digest('b'), digest('c'), digest('d')}};
    return ProgramRuntimeStateTransferReceipt(std::move(data));
}

inline std::pair<ProgramBundle, ProgramVersion> graph_migration_artifacts() {
    RegistrySnapshotBuilder registry_builder;
    registry_builder.add_reducer(
        ExecutableManifest{{ExecutableKind::Reducer, "capsule-reducer", "1.0.0", digest('6')},
                           EffectMode::Brokered, "attestation:capsule", {}, {}},
        [](const json&, const json& incoming) { return json(incoming); });
    auto registry = std::move(registry_builder).build();

    AdmissionProfileBuilder admission_builder;
    admission_builder.id("capsule-profile")
        .semantic_version("1.0.0")
        .registry(registry)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(1)
        .allow_source_kind(SourceKind::CppBuilder)
        .allow_effect_mode(EffectMode::Brokered);
    auto admission = std::move(admission_builder).build();

    PolicySnapshotBuilder policy_builder;
    policy_builder.id("capsule-policy")
        .semantic_version("1.0.0")
        .owner_scope("capsule-owner")
        .admission_profile(admission)
        .budget_ceiling(BudgetLimits{1000, 1000, 1000, 1, 1, 20, 1, 1, 1});
    auto policy = std::move(policy_builder).build();

    const json definition = {
        {"schema_version", SealedCoreDefinition::STORAGE_SCHEMA_VERSION},
        {"nodes", json{{"capture", json{{"type", "graph_migration_capsule_node"}}}}}};
    ProgramBundleData bundle_data;
    bundle_data.source_kind                   = SourceKind::CppBuilder;
    bundle_data.source_hash                   = digest('1');
    bundle_data.canonical_program_hash        = digest('2');
    bundle_data.compiler_build_id             = "capsule-tests";
    bundle_data.program_schema_version        = 1;
    bundle_data.registry_snapshot_fingerprint = registry.fingerprint();
    bundle_data.module_dependency_merkle_root = digest('3');
    bundle_data.input_contract                = {1, json{{"type", "object"}}};
    bundle_data.output_contract               = {1, json{{"type", "object"}}};
    bundle_data.orchestration_plan            = {
        1,
        json{{"root", "root"},
             {"operations", json::array({json{{"id", "root"}, {"op", "call_core"},
                                              {"source_pointer", "/root"},
                                              {"core", "graph_migration_capsule"}}})}}};
    bundle_data.sealed_core_definitions = {{
        "graph_migration_capsule", sealed_core_definition_hash(definition), definition}};
    bundle_data.core_plan_identities = {{"graph_migration_capsule", digest('5')}};
    bundle_data.executable_registry_identities = registry.identities();
    bundle_data.declared_budget_requirements = {
        {"wall_time_ms", 0, 1000}, {"model_tokens", 0, 1000},
        {"monetary_microunits", 0, 1000}, {"max_concurrency", 1, 1},
        {"max_program_operations", 1, 1}, {"max_core_steps", 1, 20},
        {"max_dynamic_compiles", 0, 1}, {"max_child_depth", 0, 1},
        {"max_total_children", 0, 1}};
    auto bundle = ProgramBundle(std::move(bundle_data));
    auto version = ProgramVersion(ProgramVersionData{
        bundle.id(), admission, policy, {}, "capsule-owner",
        CoreMaterializationReceipt{
            "capsule-tests", registry.fingerprint(),
            {CorePlanIdentity{"graph_migration_capsule", digest('5')}}, {}}});
    return {std::move(bundle), std::move(version)};
}

inline const std::pair<ProgramBundle, ProgramVersion>& graph_migration_artifacts_shared() {
    static const auto artifacts = graph_migration_artifacts();
    return artifacts;
}

class GraphMigrationCapsuleNode final : public GraphNode {
public:
    explicit GraphMigrationCapsuleNode(std::string name) : name_(std::move(name)) {}

    asio::awaitable<NodeOutput> run(NodeInput) override {
        NodeOutput output;
        output.writes.push_back(ChannelWrite{"value", json("captured")});
        co_return output;
    }

    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

inline GraphSafePoint capture_capsule_safe_point(std::string thread_id,
                                                 const GraphGenerationIdentity& identity) {
    auto store = std::make_shared<InMemoryCheckpointStore>();
    NodeFactory::instance().register_type(
        "graph_migration_capsule_node",
        [](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<GraphMigrationCapsuleNode>(name);
        });
    const json graph = {
        {"name", "graph_migration_capsule"},
        {"channels", {{"value", {{"reducer", "overwrite"}}}}},
        {"nodes", {{"capture", {{"type", "graph_migration_capsule_node"}}}}},
        {"edges",
         json::array({{{"from", "__start__"}, {"to", "capture"}},
                      {{"from", "capture"}, {"to", "__end__"}}})}};
    auto compiled = GraphCompiler::compile(graph, NodeContext{});
    EngineConfig engine_config;
    engine_config.checkpoint_store = store;
    auto engine = GraphEngine::link(std::move(compiled), std::move(engine_config), {}, identity);
    auto request = std::make_shared<GraphSafePointRequest>(identity);
    if (!request->request()) throw std::runtime_error("failed to arm the safe point");
    RunConfig config;
    config.thread_id = std::move(thread_id);
    RunResources resources;
    resources.checkpoint_store = store;
    asio::io_context io;
    auto future = asio::co_spawn(
        io, engine->run_until_safe_point_async(config, request, {}, {}, resources),
        asio::use_future);
    io.run();
    const auto result = future.get();
    if (result.status() != RunStatus::SafePoint || !request->safe_point()) {
        throw std::runtime_error("the safe point was not captured");
    }
    return *request->safe_point();
}

// Sealed by the product from a checkpoint captured by a graph run.
inline GraphMigrationCapsule graph_migration_capsule(const ProgramVersion& version,
                                                     const ProgramBundle& bundle) {
    const std::string run_id             = "capsule-run";
    const std::string owner              = version.ownership_scope();
    const std::string lineage_id         = program_run_lineage_id(owner, run_id);
    const std::string core_generation_id = digest('5');
    auto generation = ProgramRunGeneration::create(
        ProgramRunGenerationData{owner, lineage_id, 1, run_id, version.id(), bundle.id(),
                                 digest('3'), digest('4'), std::nullopt, 10, 0, std::nullopt});
    auto lineage = ProgramRunLineage::create(
        ProgramRunLineageData{owner, lineage_id, run_id, 1, generation.id(), digest('3'),
                              digest('4'), RunBudget{}, RunBudget{}, std::nullopt, 10, 10,
                              RunBudget{}});
    const GraphGenerationIdentity identity{"graph_migration_capsule", core_generation_id};
    const auto safe_point = capture_capsule_safe_point(
        program_root_core_thread_id(run_id, core_generation_id), identity);
    return GraphMigrationCapsule::seal(generation, lineage, version, safe_point);
}

inline const GraphMigrationCapsule& graph_migration_capsule() {
    static const GraphMigrationCapsule capsule = [] {
        const auto& [bundle, version] = graph_migration_artifacts_shared();
        return graph_migration_capsule(version, bundle);
    }();
    return capsule;
}

inline ForkCompatibilityReceipt fork_compatibility_receipt() {
    return ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
        "owner-golden", "run-source", digest('c'), "checkpoint-1", digest('d'),
        ForkCompatibilityStatus::Compatible, {}});
}

// No writer emits storage schema version 1: the text is the current receipt with the
// version-2 binding removed, and its id is checked against the record the parser returns.
inline std::string fork_compatibility_receipt_v1_bytes() {
    json value = json::parse(fork_compatibility_receipt().serialize_canonical());
    value.erase("initial_resume_binding");
    value.erase("id");
    value["storage_schema_version"] =
        ForkCompatibilityReceipt::MIN_STORAGE_SCHEMA_VERSION;
    const std::string receipt_id = neograph::program::detail::sha256_identity(
        "program-fork-compatibility", neograph::detail::canonical_json_bytes(value));
    value["id"] = receipt_id;
    return neograph::detail::canonical_json_bytes(value);
}

inline ProgramGraphMigrationReceipt graph_migration_receipt() {
    const auto& [bundle, version] = graph_migration_artifacts_shared();
    const auto& capsule            = graph_migration_capsule();
    const std::string target_run_id          = "capsule-target-run";
    const std::string target_checkpoint_id   = "capsule-target-checkpoint";
    const std::string target_thread_id =
        program_root_core_thread_id(target_run_id, digest('5'));
    Checkpoint target_checkpoint = capsule.checkpoint();
    target_checkpoint.id                = target_checkpoint_id;
    target_checkpoint.thread_id         = target_thread_id;
    target_checkpoint.parent_id         = capsule.core_checkpoint().checkpoint_id;
    target_checkpoint.metadata["migrated_from"] = capsule.id();
    target_checkpoint.timestamp         = capsule.checkpoint().timestamp + 1;
    const CoreCheckpointIdentity target_core{
        "graph_migration_capsule", digest('5'), target_thread_id, target_checkpoint_id,
        CHECKPOINT_SCHEMA_VERSION};
    const std::string plan_id =
        MigrationPlan::between(version, bundle, version, bundle).id();
    ProgramGraphMigrationReceiptData data{
        capsule,
        bundle,
        version,
        bundle,
        version,
        plan_id,
        2,
        target_run_id,
        version.id(),
        bundle.id(),
        digest('a'),
        digest('b'),
        digest('c'),
        digest('d'),
        target_core,
        target_checkpoint,
        std::nullopt};
    return ProgramGraphMigrationReceipt(std::move(data));
}

// No writer emits storage schema version 1: the text is the current receipt with the
// version-2 adapter removed, and its id is checked against the record the parser returns.
inline std::string graph_migration_receipt_v1_bytes() {
    auto value = neograph::detail::parse_json_strict(graph_migration_receipt().serialize_canonical());
    value["storage_schema_version"] = 1;
    value.erase("semantic_adapter");
    value.erase("id");
    const std::string receipt_id = neograph::program::detail::sha256_identity(
        "program-graph-migration-receipt/v1",
        neograph::detail::canonical_json_bytes(value));
    value["id"] = receipt_id;
    return neograph::detail::canonical_json_bytes(value);
}

inline MigrationPlan migration_plan() {
    MigrationPlanData data;
    data.source_version_id = digest('a');
    data.target_version_id = digest('b');
    data.owner_scope       = "owner-golden";
    data.compatibility     = MigrationCompatibility::OperatorReconciliation;
    data.blockers          = {"owner_reconciliation"};
    data.diagnostics.push_back(MigrationDiagnostic{
        MigrationDimension::PendingEffect, "pending_effect_ambiguous",
        "Migration requires explicit handling", json{{"state", "ambiguous"}},
        json{{"state", "resolved"}}});
    data.mappings.push_back(MigrationMapping{
        MigrationDimension::Channels, "exact_channel_reducer_and_presence",
        json{{"channel", "counter"}},
        json{{"channel", "counter"}, {"presence", "required"}}});
    return MigrationPlan::create(std::move(data));
}

// No writer emits storage schema version 1: the text is the current plan with the
// previous version, and its id is checked against the record the parser returns.
inline std::string migration_plan_v1_bytes() {
    auto value = neograph::detail::parse_json_strict(migration_plan().serialize_canonical());
    value["storage_schema_version"] = MigrationPlan::PREVIOUS_STORAGE_SCHEMA_VERSION;
    value.erase("id");
    const std::string plan_id = neograph::program::detail::sha256_identity(
        "program-migration-plan/v1", neograph::detail::canonical_json_bytes(value));
    value["id"] = plan_id;
    return neograph::detail::canonical_json_bytes(value);
}

// The legacy plan texts MigrationPlan::parse still accepts and converts; no writer emits them. Each is the current
// plan without diagnostics and mappings, sealed over its seven remaining members the way the legacy parser checks.
// The first carries the legacy storage schema version itself, the second the explicit legacy marker beside the
// current storage schema version.
inline std::string migration_plan_legacy_text(std::uint32_t storage_schema_version, bool explicit_marker) {
    auto value = neograph::detail::parse_json_strict(migration_plan().serialize_canonical());
    value.erase("diagnostics");
    value.erase("mappings");
    value.erase("id");
    value["storage_schema_version"] = storage_schema_version;
    const std::string plan_id = neograph::program::detail::sha256_identity(
        "program-migration-plan/v1", neograph::detail::canonical_json_bytes(value));
    if (explicit_marker) {
        value["legacy_schema_version"] = MigrationPlan::LEGACY_STORAGE_SCHEMA_VERSION;
    }
    value["id"] = plan_id;
    return neograph::detail::canonical_json_bytes(value);
}

inline std::string migration_plan_legacy_version_bytes() {
    return migration_plan_legacy_text(MigrationPlan::LEGACY_STORAGE_SCHEMA_VERSION, false);
}

inline std::string migration_plan_legacy_marker_bytes() {
    return migration_plan_legacy_text(MigrationPlan::STORAGE_SCHEMA_VERSION, true);
}

inline ProgramChildRelation relation_open() {
    return ProgramChildRelation::create({"owner-a", "run-1", 0, relation_child("child-1"), 1});
}

inline ProgramChildRelation relation_completed(std::uint64_t row_version) {
    auto child            = relation_child("child-1", ProgramChildState::Completed);
    child.terminal_result = relation_child_result("child-1");
    return ProgramChildRelation::create({"owner-a", "run-1", 0, std::move(child), row_version});
}

inline ProgramChildRelation relation_v2_open() {
    return ProgramChildRelation::create({"owner-a", "run-1", 0, relation_child("child-1"), 1},
                                        IdentityRule::Shallow);
}

inline ProgramChildRelation relation_v2_completed() {
    auto child            = relation_child("child-1", ProgramChildState::Completed);
    child.terminal_result = relation_child_result("child-1");
    return ProgramChildRelation::create({"owner-a", "run-1", 0, std::move(child), 2},
                                        IdentityRule::Shallow);
}

inline ProgramChildRelationHead head_open() {
    return ProgramChildRelationHead::create({"owner-a", "run-1", 2, 2, 1, relation_child_reservation(), false, ""});
}

inline ProgramChildRelationHead head_closed() {
    return ProgramChildRelationHead::create(
        {"owner-a", "run-1", 2, 2, 1, relation_child_reservation(), true, first_journal().id});
}

inline std::pair<ProgramRunGeneration, ProgramRunLineage> generation_and_lineage() {
    const auto journal    = first_journal();
    const auto run        = run_record(journal);
    const auto lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(),
        run.id(), run.journal_head(), std::nullopt, run.created_at_ms()});
    auto lineage = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(),
        run.journal_head(), journal.remaining_budget, journal.inflight_reservation, std::nullopt,
        run.created_at_ms(), run.updated_at_ms()});
    return {std::move(generation), std::move(lineage)};
}

inline ProgramTransitionPublication publication_v5() {
    const auto journal = first_journal();
    auto [generation, lineage] = generation_and_lineage();
    return ProgramTransitionPublication{run_record(journal), journal, {}, {}, std::nullopt, {},
                                        std::move(generation), std::move(lineage), std::nullopt, std::nullopt, {}};
}

inline ProgramTransitionPublication publication_v8_bare() {
    const auto journal = first_journal();
    ProgramTransitionPublication publication{run_record(journal), journal, {}, {}, std::nullopt, {},
                                             std::nullopt, std::nullopt, std::nullopt, std::nullopt, {}};
    publication.child_relations                 = ProgramChildRelationPart{};
    publication.child_relations->expected_epoch = 1;
    return publication;
}

inline ProgramTransitionPublication publication_v8_lineage() {
    auto publication           = publication_v5();
    publication.run_generation = std::nullopt;
    publication.child_relations                 = ProgramChildRelationPart{};
    publication.child_relations->expected_epoch = 2;
    return publication;
}

inline ProgramRunRecord run_record_checkpointed() {
    const auto journal = first_journal();
    ProgramRunRecordData data;
    data.owner_scope         = "owner-golden";
    data.run_id              = journal.run_id;
    data.program_version_id  = journal.program_version_id;
    data.bundle_id           = journal.bundle_id;
    data.binding_fingerprint = digest('3');
    data.invocation          = invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = 10;
    data.updated_at_ms       = 10;
    data.exact_checkpoint    = CoreCheckpointIdentity{"main", digest('c'),
        program_root_core_thread_id("run-golden", digest('c')), "checkpoint-2", 1};
    data.exact_checkpoint_content_id      = digest('9');
    data.recorded_binding_set_fingerprint = digest('4');
    return ProgramRunRecord::create(std::move(data));
}

inline std::string run_record_v2_bytes() {
    const auto base = run_record(first_journal());
    json v = json::object();
    for (const auto& [key, value] : json::parse(base.serialize_canonical()).items()) {
        if (key == "id" || key == "exact_checkpoint_content_id") continue;
        v[key] = value;
    }
    v["storage_schema_version"] = 2;
    v["id"] = neograph::program::detail::sha256_identity(
        "program-run-record/v1", neograph::program::detail::canonical_json_bytes(v));
    return ProgramRunRecord::parse(neograph::program::detail::canonical_json_bytes(v)).serialize_canonical();
}

inline ProgramRunRecord run_record_v4() {
    const auto journal = first_journal();
    ProgramRunRecordData data;
    data.owner_scope         = "owner-golden";
    data.run_id              = journal.run_id;
    data.logical_run_id      = "run-logical-0";
    data.program_version_id  = journal.program_version_id;
    data.bundle_id           = journal.bundle_id;
    data.binding_fingerprint = digest('3');
    data.invocation          = invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = 10;
    data.updated_at_ms       = 10;
    return ProgramRunRecord::create(std::move(data));
}

inline ProgramRunRecord run_record_v5(bool with_logical = false) {
    const auto journal = first_journal();
    ProgramRunRecordData data;
    data.owner_scope         = "owner-golden";
    data.run_id              = journal.run_id;
    if (with_logical) data.logical_run_id = "run-logical-0";
    data.program_version_id  = journal.program_version_id;
    data.bundle_id           = journal.bundle_id;
    data.binding_fingerprint = digest('3');
    data.invocation          = invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = 10;
    data.updated_at_ms       = 10;
    data.exact_checkpoint    = CoreCheckpointIdentity{"main", digest('c'),
        program_root_core_thread_id("run-golden", digest('c')), "checkpoint-2", 1};
    data.attempt_resume      = ProgramAttemptResume{"checkpoint-2", json{{"resume_token", "tok-1"}}};
    return ProgramRunRecord::create(std::move(data));
}

inline ProgramRunRecord run_record_v6(bool with_resume_and_logical = false) {
    const auto journal = first_journal();
    ProgramRunRecordData data;
    data.owner_scope         = "owner-golden";
    data.run_id              = journal.run_id;
    if (with_resume_and_logical) {
        data.logical_run_id = "run-logical-0";
        data.attempt_resume = ProgramAttemptResume{"checkpoint-2", json{{"resume_token", "tok-1"}}};
    }
    data.program_version_id  = journal.program_version_id;
    data.bundle_id           = journal.bundle_id;
    data.binding_fingerprint = digest('3');
    data.invocation          = invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = 10;
    data.updated_at_ms       = 10;
    data.exact_checkpoint    = CoreCheckpointIdentity{"main", digest('c'),
        program_root_core_thread_id("run-golden", digest('c')), "checkpoint-2", 1};
    data.settled_branches    = json{{"b1", json{{"ok", true}}}};
    return ProgramRunRecord::create(std::move(data));
}

inline ProgramRunRecord run_record_v7(const ProgramJournalRecord& j_v2, bool with_all = false) {
    ProgramRunRecordData data;
    data.owner_scope         = "owner-golden";
    data.run_id              = j_v2.run_id;
    if (with_all) {
        data.logical_run_id   = "run-logical-0";
        data.exact_checkpoint = CoreCheckpointIdentity{"main", digest('c'),
            program_root_core_thread_id("run-golden", digest('c')), "checkpoint-2", 1};
        data.attempt_resume   = ProgramAttemptResume{"checkpoint-2", json{{"resume_token", "tok-1"}}};
        data.settled_branches = json{{"b1", json{{"ok", true}}}};
    }
    data.program_version_id  = j_v2.program_version_id;
    data.bundle_id           = j_v2.bundle_id;
    data.binding_fingerprint = digest('3');
    data.invocation          = invocation();
    data.continuation        = j_v2.continuation;
    data.remaining_budget    = j_v2.remaining_budget;
    data.journal_head        = j_v2.id;
    data.event_sequence      = 1;
    data.created_at_ms       = 10;
    data.updated_at_ms       = 20;
    return ProgramRunRecord::create(std::move(data));
}

inline ProgramRunRecord run_record_v8(const ProgramJournalRecord& j, bool with_all = false) {
    ProgramRunRecordData data;
    data.owner_scope         = "owner-golden";
    data.run_id              = j.run_id;
    if (with_all) {
        data.logical_run_id   = "run-logical-0";
        data.exact_checkpoint = CoreCheckpointIdentity{"main", digest('c'),
            program_root_core_thread_id("run-golden", digest('c')), "checkpoint-2", 1};
        data.attempt_resume   = ProgramAttemptResume{"checkpoint-2", json{{"resume_token", "tok-1"}}};
        data.settled_branches = json{{"b1", json{{"ok", true}}}};
    }
    data.program_version_id  = j.program_version_id;
    data.bundle_id           = j.bundle_id;
    data.binding_fingerprint = digest('3');
    data.invocation          = invocation();
    data.continuation        = j.continuation;
    data.remaining_budget    = j.remaining_budget;
    data.journal_head        = j.id;
    data.event_sequence      = 1;
    data.created_at_ms       = 10;
    data.updated_at_ms       = j.timestamp_ms;
    return ProgramRunRecord::create(std::move(data), IdentityRule::Shallow);
}

inline RunInvocation invocation_with_artifact() {
    RunInvocation value;
    value.owner_scope        = "owner-golden";
    value.agent_id           = "agent-golden";
    value.program_version_id = digest('a');
    value.run_id             = "run-golden";
    value.budget             = run_budget();
    value.input              = {{"input", 1}, {"text", "h\xc3\xa9llo"}, {"list", json::array({1, -1})}};
    value.message_sequence   = 1;
    value.idempotency_key    = "idem-golden";
    value.correlation_id     = "trace-golden";
    value.artifact           = InvocationArtifactReference{"artifact-1", "file:artifact-1", "text/plain", 3};
    return value;
}

inline ProgramResult result_with_node_retries() {
    const std::string child_id = "child-1";
    ProgramResultData data;
    data.status             = ProgramTerminalStatus::Completed;
    data.run_id             = child_id;
    data.program_version_id = digest('5');
    data.bundle_id          = digest('6');
    data.operation_id       = "root";
    data.attempt            = 1;
    data.output             = json{{"child", true}};
    data.remaining_budget   = relation_child_grant();
    data.checkpoint =
        CoreCheckpointIdentity{"main", digest('4'), program_root_core_thread_id(child_id, digest('4')),
                               "checkpoint-1", 1};
    data.usage.node_retries = 2;
    return ProgramResult::create(std::move(data));
}

// A run record of an earlier version with its children; `schema_version` 0 keeps the version of `run`.
inline std::string legacy_run_record_bytes(const ProgramRunRecord& run, const std::vector<ProgramChildRecord>& children,
                                           std::uint32_t schema_version = 0) {
    json legacy = json::object();
    for (const auto& [key, value] : json::parse(run.serialize_canonical()).items()) {
        if (key != "id") legacy[key] = value;
    }
    if (schema_version != 0) legacy["storage_schema_version"] = schema_version;
    legacy["children"] = json::array();
    for (const auto& child : children) legacy["children"].push_back(json::parse(serialize_program_child_record(child)));
    legacy["id"] = neograph::program::detail::sha256_identity(
        "program-run-record/v1", neograph::program::detail::canonical_json_bytes(legacy));
    return neograph::program::detail::canonical_json_bytes(legacy);
}

inline std::string run_record_with_children() {
    const ProgramChildRecord child{"child-1", digest('7'), "link-receipt",
        ProgramPersistedInvocation{{{"child", true}}, relation_child_grant(), "child-trace", "run-golden", 1},
        ProgramChildState::Publishing};
    return legacy_run_record_bytes(run_record(first_journal()), {child});
}

// A version 4 run record without a logical run: the version a run record took when a child of it carried a generation
// proof, here a child whose result is that of the run that replaced it.
inline std::string run_record_v4_children() {
    ProgramChildRecord child{"child-1", digest('7'), "link-receipt",
        ProgramPersistedInvocation{{{"child", true}}, relation_child_grant(), "child-trace", "run-golden", 1},
        ProgramChildState::Completed};
    child.terminal_result     = relation_child_result("child-1-next");
    child.terminal_generation = 2;
    return legacy_run_record_bytes(run_record(first_journal()), {child}, 4);
}

inline ProgramResult result_cancelled() { return relation_child_result("child-1", ProgramTerminalStatus::Cancelled); }

inline ProgramRunGeneration generation_successor() {
    const auto [generation, lineage] = generation_and_lineage();
    return ProgramRunGeneration::create(ProgramRunGenerationData{
        generation.owner_scope(), generation.lineage_id(), 2, "run-golden-2", generation.program_version_id(),
        generation.bundle_id(), digest('5'), digest('6'), generation.id(), 20});
}

inline std::string legacy_generation_bytes(std::uint32_t schema_version) {
    const auto [generation, lineage] = generation_and_lineage();
    json v = json::object();
    for (const auto& [key, value] : json::parse(generation.serialize_canonical()).items()) {
        if (key == "id") continue;
        if (schema_version < 2 && key == "replacement_receipt") continue;
        if (schema_version < 3 && key == "graph_migration_receipt") continue;
        if (schema_version < 4 && key == "runtime_state_transfer_receipt") continue;
        v[key] = value;
    }
    v["storage_schema_version"] = schema_version;
    v["id"] = neograph::program::detail::sha256_identity(
        "program-run-generation/v1", neograph::program::detail::canonical_json_bytes(v));
    return ProgramRunGeneration::parse(neograph::program::detail::canonical_json_bytes(v)).serialize_canonical();
}

inline ProgramChildRelation relation_replaced() {
    auto child                = relation_child("child-1", ProgramChildState::Completed);
    child.terminal_result     = relation_child_result("child-1-r2");
    child.terminal_generation = 2;
    return ProgramChildRelation::create({"owner-a", "run-1", 1, std::move(child), 3});
}

inline ProgramChildRelation relation_v2_replaced() {
    auto child                = relation_child("child-1", ProgramChildState::Completed);
    child.terminal_result     = relation_child_result("child-1-r2");
    child.terminal_generation = 2;
    return ProgramChildRelation::create({"owner-a", "run-1", 1, std::move(child), 3},
                                        IdentityRule::Shallow);
}

inline ProgramRunLineage source_lineage() {
    return ProgramRunLineage::create(ProgramRunLineageData{
        "owner-golden", program_run_lineage_id("owner-golden", "run-source"), "run-source", 1, digest('d'),
        digest('e'), digest('f'), run_budget(), RunBudget{}, std::nullopt, 10, 10});
}

inline std::string publication_v1_bytes() {
    json v = json::parse(publication_v5().serialize_canonical());
    v.erase("run_generation");
    v.erase("run_lineage");
    v.erase("context_publication");
    v.erase("hook_outbox_entries");
    v["storage_schema_version"] = 1;
    const auto out              = neograph::detail::canonical_json_bytes(v);
    (void)ProgramTransitionPublication::parse(out);
    return out;
}

inline std::string publication_v2_bytes(bool null_generation = false) {
    json v = json::parse(publication_v5().serialize_canonical());
    v.erase("context_publication");
    v.erase("hook_outbox_entries");
    if (null_generation) v["run_generation"] = nullptr;
    v["storage_schema_version"] = 2;
    const auto out              = neograph::detail::canonical_json_bytes(v);
    (void)ProgramTransitionPublication::parse(out);
    return out;
}

inline std::string publication_v3_bytes() {
    const auto journal = first_journal();
    const auto receipt = ForkCompatibilityReceipt(
                             ForkCompatibilityReceiptData{"owner-golden", "run-source", digest('c'), "checkpoint-1",
                                                          journal.program_version_id,
                                                          ForkCompatibilityStatus::Compatible, {}})
                             .with_initial_resume_binding(std::nullopt, json::object());
    ProgramRunRecordData data;
    data.owner_scope        = "owner-golden";
    data.run_id             = journal.run_id;
    data.program_version_id = journal.program_version_id;
    data.bundle_id          = journal.bundle_id;
    data.binding_fingerprint = digest('3');
    data.invocation         = invocation();
    data.continuation       = journal.continuation;
    data.remaining_budget   = journal.remaining_budget;
    data.journal_head       = journal.id;
    data.event_sequence     = 1;
    data.created_at_ms      = 10;
    data.updated_at_ms      = 10;
    data.fork_receipt       = receipt;
    const auto run          = ProgramRunRecord::create(std::move(data));
    const auto lineage_id   = program_run_lineage_id(run.owner_scope(), run.run_id());
    const auto generation   = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms()});
    const auto lineage      = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(), run.journal_head(),
        journal.remaining_budget, journal.inflight_reservation, std::nullopt, run.created_at_ms(),
        run.updated_at_ms()});
    const ProgramTransitionPublication pub{run, journal, {}, {}, std::nullopt, {},
                                           generation, lineage, source_lineage(), std::nullopt, {}};
    json v = json::parse(pub.serialize_canonical());
    v.erase("context_publication");
    v.erase("hook_outbox_entries");
    v["storage_schema_version"] = 3;
    const auto out              = neograph::detail::canonical_json_bytes(v);
    (void)ProgramTransitionPublication::parse(out);
    return out;
}

inline std::string publication_v4_bytes(bool with_lineage = true) {
    json v = json::parse((with_lineage ? publication_v5() : publication_v8_bare()).serialize_canonical());
    v.erase("child_relations");
    v.erase("hook_outbox_entries");
    v["storage_schema_version"] = 4;
    const auto out              = neograph::detail::canonical_json_bytes(v);
    (void)ProgramTransitionPublication::parse(out);
    return out;
}

inline ProgramTransitionPublication child_synthesis_publication(bool with_recorded_replay) {
    const RegistrySnapshot registry = RegistrySnapshotBuilder{}.build();
    AdmissionProfileBuilder admission_builder;
    admission_builder.id("adm-1")
        .semantic_version("1.0.0")
        .registry(registry)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(1)
        .allow_source_kind(SourceKind::JavaScript)
        .allow_effect_mode(EffectMode::Brokered);
    const AdmissionProfile admission = std::move(admission_builder).build();
    const RunBudget        parent_budget{1000, 100, 100, 1, 5, 10, 1, 1, 1};
    PolicySnapshotBuilder  policy_builder;
    policy_builder.id("pol-1")
        .semantic_version("1.0.0")
        .owner_scope("owner-golden")
        .admission_profile(admission)
        .budget_ceiling({1000, 100, 100, 1, 5, 10, 1, 1, 1});
    const PolicySnapshot policy = std::move(policy_builder).build();
    const ProgramSource  js_source = ProgramSource::from_javascript("child.js", "export function* main() {}");
    const ProgramVersion version(ProgramVersionData(
        digest('b'), admission, policy, {}, "owner-golden",
        CoreMaterializationReceipt{"compiler:test", registry.fingerprint(), {CorePlanIdentity{"main", digest('1')}}}));

    const auto journal = ProgramJournalRecord::create(
        {{}, "run-golden", version.id(), version.bundle_id(), 1,
         {"root", ContinuationState::Running, 1}, parent_budget, {}, std::nullopt, 10});

    RunInvocation inv      = invocation();
    inv.program_version_id = version.id();
    inv.budget             = parent_budget;

    ProgramRunRecordData rdata;
    rdata.owner_scope         = "owner-golden";
    rdata.run_id              = journal.run_id;
    rdata.program_version_id  = version.id();
    rdata.bundle_id           = version.bundle_id();
    rdata.binding_fingerprint = digest('3');
    rdata.invocation          = inv;
    rdata.continuation        = journal.continuation;
    rdata.remaining_budget    = journal.remaining_budget;
    rdata.journal_head        = journal.id;
    rdata.event_sequence      = 1;
    rdata.created_at_ms       = 10;
    rdata.updated_at_ms       = 10;
    if (with_recorded_replay) rdata.recorded_binding_set_fingerprint = digest('4');
    const auto run        = ProgramRunRecord::create(std::move(rdata));
    const auto lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    const auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms()});
    const auto lineage    = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(), run.journal_head(),
        journal.remaining_budget, journal.inflight_reservation, std::nullopt, run.created_at_ms(),
        run.updated_at_ms()});

    const RunBudget child_budget{100, 10, 10, 1, 1, 5, 0, 0, 0};
    const auto      proposal = ProgramSynthesisProposal::create(
        {"owner-golden", lineage.lineage_id(), "run-golden", std::nullopt, js_source, {}, {}, child_budget, 10});
    const auto grant = ProgramChildSynthesisGrant::create(
        {"owner-golden", "run-golden", version.id(), version.policy_snapshot().fingerprint(), lineage.lineage_id(),
         lineage.id(), digest('a'), program_synthesis_source_identity(js_source), digest('b'), digest('c'), {}, {},
         child_budget, ExecutionGuarantee::Strict});
    RunBudget after_budget            = parent_budget;
    after_budget.max_dynamic_compiles = 0;
    const auto reservation            = ProgramSynthesisReservation::create(
        {proposal.id(), lineage.lineage_id(), lineage.id(), digest('d'), parent_budget, after_budget});
    const auto synth_record = ProgramChildSynthesisRecord::create(
        {proposal, grant, {version, run, lineage, generation, RunBudget{}}, reservation, "child_0", 1, "",
         ProgramChildSynthesisState::Reserved, json::object(), ""});

    ProgramTransitionPublication pub{run, journal, {}, {}, std::nullopt, {},
                                     generation, lineage, std::nullopt, std::nullopt, {}};
    pub.child_synthesis_records = {synth_record};
    if (with_recorded_replay) {
        const auto src                       = source_lineage();
        pub.recorded_replay_source           = ProgramRecordedReplaySource{"run-source", digest('e'), digest('f'), src.id()};
        pub.recorded_replay_source_lineage   = src;
    }
    return pub;
}

inline ProgramChildSynthesisRecord child_synthesis_record() {
    return child_synthesis_publication(false).child_synthesis_records.front();
}

inline ProgramTransitionPublication publication_v6() {
    return child_synthesis_publication(false);
}

inline ProgramTransitionPublication publication_v7(bool with_synthesis = false) {
    if (with_synthesis) return child_synthesis_publication(true);
    const auto journal = first_journal();
    ProgramRunRecordData rdata;
    rdata.owner_scope                      = "owner-golden";
    rdata.run_id                           = journal.run_id;
    rdata.program_version_id               = journal.program_version_id;
    rdata.bundle_id                        = journal.bundle_id;
    rdata.binding_fingerprint              = digest('3');
    rdata.invocation                       = invocation();
    rdata.continuation                     = journal.continuation;
    rdata.remaining_budget                 = journal.remaining_budget;
    rdata.journal_head                     = journal.id;
    rdata.event_sequence                   = 1;
    rdata.created_at_ms                    = 10;
    rdata.updated_at_ms                    = 10;
    rdata.recorded_binding_set_fingerprint = digest('4');
    const auto run                         = ProgramRunRecord::create(std::move(rdata));
    const auto lineage_id                  = program_run_lineage_id(run.owner_scope(), run.run_id());
    const auto generation                  = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms()});
    const auto lineage                     = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(), run.journal_head(),
        journal.remaining_budget, journal.inflight_reservation, std::nullopt, run.created_at_ms(),
        run.updated_at_ms()});
    ProgramTransitionPublication pub{run, journal, {}, {}, std::nullopt, {},
                                     generation, lineage, std::nullopt, std::nullopt, {}};
    const auto src                     = source_lineage();
    pub.recorded_replay_source         = ProgramRecordedReplaySource{"run-source", digest('e'), digest('f'), src.id()};
    pub.recorded_replay_source_lineage = src;
    return pub;
}

inline ProgramTransitionPublication publication_v8_fenced() {
    const auto j_v2 = journal_v2(first_journal());
    const auto r_v7 = run_record_v7(j_v2, false);
    ProgramTransitionPublication pub{r_v7, j_v2, {}, {}, std::nullopt, {},
                                     std::nullopt, std::nullopt, std::nullopt, std::nullopt, {}};
    pub.child_relations                 = ProgramChildRelationPart{};
    pub.child_relations->expected_epoch = 1;
    return pub;
}

inline neograph::RuntimeEvent hook_runtime_event() {
    return neograph::RuntimeEvent::create(
        {{}, 1, neograph::HookPhase::BeforeTerminalPublication, "program_terminal", "owner-a", "run-1",
         json{{"step", 1}}});
}

inline neograph::HookInvocation hook_invocation(const neograph::RuntimeEvent& event) {
    return neograph::HookInvocation::create(
        {{}, digest('f'), event.id(), "audit", neograph::HookPhase::BeforeTerminalPublication,
         neograph::HookDelivery::BlockingMandatory, neograph::HookFailureMode::FailClosed,
         neograph::HookIdempotency::NonIdempotent, neograph::ToolEffectClass::ExternalWrite, {}, {},
         json::object()});
}

// The outbox entries the in-memory hook journal writes for one invocation, in the order it writes them: enqueued
// (triggered, no receipt), claimed (dispatched, with a lease and a fence), and settled with a receipt from the external
// effect boundary (succeeded) or with a failure receipt (failed, by a second journal for the same invocation).
inline std::vector<std::pair<std::string, neograph::HookOutboxEntry>> hook_outbox_entries() {
    using Clock = std::chrono::system_clock;
    const Clock::time_point         deadline(std::chrono::milliseconds(1000000));
    const Clock::time_point         claimed_at(std::chrono::milliseconds(1000));
    const Clock::time_point         settled_at(std::chrono::milliseconds(1200));
    const std::chrono::milliseconds lease(500);
    const std::uint32_t             max_attempts = 2;

    const auto event      = hook_runtime_event();
    const auto invocation = hook_invocation(event);
    const auto claim = [&](neograph::InMemoryHookJournal& journal) {
        (void)journal.publish(invocation.id());
        auto leased = journal.claim(invocation.id(), "worker-1", claimed_at, lease);
        if (!leased) {
            throw std::logic_error("the hook journal did not lease the pending invocation");
        }
        return *leased;
    };
    const auto settle = [&](neograph::InMemoryHookJournal& journal, const neograph::HookLease& leased,
                            neograph::HookExecutionState state, neograph::ExternalEffectReceipt effect,
                            std::string error) {
        auto receipt = neograph::HookExecutionReceipt::create(
            {invocation.id(), leased.entry.data().attempt_count, state, std::move(effect), std::move(error)});
        auto settled = journal.settle(invocation.id(), leased.fencing_token, std::move(receipt), settled_at);
        if (!settled) {
            throw std::logic_error("the hook journal did not settle the leased invocation");
        }
        return *settled;
    };

    std::vector<std::pair<std::string, neograph::HookOutboxEntry>> out;
    {
        neograph::InMemoryHookJournal journal;
        out.emplace_back("hook_outbox_triggered", journal.enqueue(invocation, event, max_attempts, deadline));
        const auto leased = claim(journal);
        out.emplace_back("hook_outbox_dispatched", leased.entry);
        out.emplace_back("hook_outbox_succeeded",
                         settle(journal, leased, neograph::HookExecutionState::Succeeded,
                                {"effect-receipt-1", true, true, "delivered"}, {}));
    }
    {
        neograph::InMemoryHookJournal journal;
        (void)journal.enqueue(invocation, event, max_attempts, deadline);
        const auto leased = claim(journal);
        out.emplace_back("hook_outbox_failed", settle(journal, leased, neograph::HookExecutionState::Failed, {},
                                                      "the target refused the request"));
    }
    return out;
}

// The context artifacts the runtime writes, each built through ContextArtifact::create, which chooses the first
// version for an artifact that declares neither its stability class nor its anchor mode and the later one for an
// artifact that declares either. The source feed is empty (no feed range) on the required skill and on the artifact
// that declares only its class, and set on the others; one priority is negative, and one content is null.
inline std::vector<std::pair<std::string, neograph::ContextArtifact>> context_artifacts() {
    using neograph::ContextArtifact;
    using neograph::ContextArtifactData;
    using neograph::ContextArtifactKind;
    using neograph::ContextPlacement;

    std::vector<std::pair<std::string, ContextArtifact>> out;
    {
        ContextArtifactData data;
        data.kind          = ContextArtifactKind::RequiredSkill;
        data.producer_id   = "skill-loader";
        data.source_digest = digest('1');
        data.media_type    = "text/markdown";
        data.placement     = ContextPlacement::BeforeHistory;
        data.priority      = 100;
        data.required      = true;
        data.content       = json{{"skill", "review"}, {"text", "Check every claim against the code."}};
        out.emplace_back("context_artifact_v1_skill", ContextArtifact::create(std::move(data)));
    }
    {
        ContextArtifactData data;
        data.kind                    = ContextArtifactKind::DerivedContext;
        data.producer_id             = "summarizer";
        data.source_digest           = digest('2');
        data.source_feed_id          = "feed-main";
        data.covers_from_sequence    = 3;
        data.covers_through_sequence = 7;
        data.media_type              = "application/json";
        data.placement               = ContextPlacement::BeforeLatestUser;
        data.priority                = -5;
        data.content                 = json::array({json{{"turn", 3}, {"summary", "asked for a review"}}, 7});
        out.emplace_back("context_artifact_v1_feed", ContextArtifact::create(std::move(data)));
    }
    {
        ContextArtifactData data;
        data.kind            = ContextArtifactKind::HookOutput;
        data.producer_id     = "hook-audit";
        data.source_digest   = digest('3');
        data.media_type      = "text/plain";
        data.placement       = ContextPlacement::AfterLatestUser;
        data.content         = json("the audit hook found nothing to report");
        data.stability_class = neograph::StabilityClass::Slow;
        out.emplace_back("context_artifact_v2_class", ContextArtifact::create(std::move(data)));
    }
    {
        ContextArtifactData data;
        data.kind                    = ContextArtifactKind::UntrustedSupplemental;
        data.producer_id             = "retriever";
        data.source_digest           = digest('4');
        data.source_feed_id          = "feed-main";
        data.covers_from_sequence    = 2;
        data.covers_through_sequence = 4;
        data.media_type              = "application/json";
        data.placement               = ContextPlacement::AfterHistory;
        data.priority                = 1;
        data.anchor_mode             = neograph::AnchorMode::KeepInPlace;
        out.emplace_back("context_artifact_v2_anchor", ContextArtifact::create(std::move(data)));
    }
    return out;
}

// The context epochs the runtime writes, each built through ContextEpoch::create over the ids of context_artifacts(),
// which chooses the first version for an epoch that records none of its order, its prefix claim, its break reason and
// a layout other than the legacy one, and the later version for an epoch that records any of them. The first epoch of
// each run has no predecessor and no feed range; every later one has both. Of the later version, the breaking epoch
// records its claim and its reason, the extending one its order and its claim without a reason, and the stable-first
// one its order and its layout without a claim.
inline std::vector<std::pair<std::string, neograph::ContextEpoch>> context_epochs() {
    using neograph::ContextEpoch;
    using neograph::ContextEpochData;

    std::vector<std::string> artifact_ids;
    for (const auto& [name, artifact] : context_artifacts()) artifact_ids.push_back(artifact.id());
    std::sort(artifact_ids.begin(), artifact_ids.end());
    // An order the epoch fixes, which is not the order of its sorted artifact_ids.
    const std::vector<std::string> ordered(artifact_ids.rbegin(), artifact_ids.rend());

    std::vector<std::pair<std::string, ContextEpoch>> out;
    {
        ContextEpochData data;
        data.run_id            = "run-1";
        data.sequence          = 1;
        data.raw_window_digest = digest('5');
        data.artifact_ids      = {artifact_ids.front()};
        out.emplace_back("context_epoch_v1_first", ContextEpoch::create(std::move(data)));
    }
    {
        ContextEpochData data;
        data.run_id               = "run-1";
        data.sequence             = 2;
        data.predecessor_id       = out.back().second.id();
        data.feed_id              = "feed-main";
        data.raw_from_sequence    = 1;
        data.raw_through_sequence = 7;
        data.raw_window_digest    = digest('6');
        data.artifact_ids         = std::vector<std::string>(artifact_ids.begin(), artifact_ids.begin() + 2);
        data.guarantee_profile    = neograph::RuntimeGuaranteeProfile::Strict;
        out.emplace_back("context_epoch_v1_successor", ContextEpoch::create(std::move(data)));
    }
    {
        ContextEpochData data;
        data.run_id            = "run-2";
        data.sequence          = 1;
        data.raw_window_digest = digest('7');
        data.artifact_ids      = artifact_ids;
        data.prefix_claim      = neograph::ContextPrefixClaim::Breaks;
        data.break_reason      = neograph::ContextBreakReason::Compaction;
        out.emplace_back("context_epoch_v2_breaks", ContextEpoch::create(std::move(data)));
    }
    {
        ContextEpochData data;
        data.run_id               = "run-2";
        data.sequence             = 2;
        data.predecessor_id       = out.back().second.id();
        data.feed_id              = "feed-main";
        data.raw_from_sequence    = 1;
        data.raw_through_sequence = 9;
        data.raw_window_digest    = digest('8');
        data.artifact_ids         = artifact_ids;
        data.ordered_artifact_ids = ordered;
        data.prefix_claim         = neograph::ContextPrefixClaim::Extends;
        out.emplace_back("context_epoch_v2_extends", ContextEpoch::create(std::move(data)));
    }
    {
        ContextEpochData data;
        data.run_id               = "run-2";
        data.sequence             = 3;
        data.predecessor_id       = out.back().second.id();
        data.feed_id              = "feed-main";
        data.raw_from_sequence    = 1;
        data.raw_through_sequence = 12;
        data.raw_window_digest    = digest('9');
        data.artifact_ids         = artifact_ids;
        data.ordered_artifact_ids = ordered;
        data.guarantee_profile    = neograph::RuntimeGuaranteeProfile::Legacy;
        data.assembly_layout      = neograph::AssemblyLayout::StableFirst;
        out.emplace_back("context_epoch_v2_stable_first", ContextEpoch::create(std::move(data)));
    }
    return out;
}

// A context assembly receipt the runtime writes, with the records today's parser reads it against: the epoch it binds
// and the artifacts that epoch selects.
struct ContextReceipt {
    std::string                      name;
    neograph::ContextAssemblyReceipt receipt;
    record_v3_oracle::SiblingContext context;
};

// The context assembly receipts the runtime writes, each built through ContextAssemblyReceipt::create against an epoch
// of context_epochs() and the artifacts of context_artifacts() that epoch selects, which chooses the first version for
// a receipt that records none of the members only the later version holds and the later one for a receipt that
// records any. Of the later version, the assembled receipt records the order it placed the artifacts in (not the order
// of its sorted artifact_ids) with the class of every artifact, where each class came from and the rule the derived
// ones follow, both of its boundaries, the prefix digest, the tools digest and the break reason of its epoch, and no
// encoder family; the other records the encoder family and nothing else of that version.
inline std::vector<ContextReceipt> context_receipts() {
    using neograph::ContextArtifact;
    using neograph::ContextAssemblyReceipt;
    using neograph::ContextAssemblyReceiptData;
    using neograph::ContextEpoch;

    const auto artifacts   = context_artifacts();
    const auto epochs      = context_epochs();
    const auto epoch_named = [&](std::string_view name) -> const ContextEpoch& {
        const auto it = std::find_if(epochs.begin(), epochs.end(), [&](const auto& e) { return e.first == name; });
        if (it == epochs.end()) {
            throw std::logic_error("no context epoch case " + std::string(name));
        }
        return it->second;
    };
    // The artifacts the epoch selects, in the order of its artifact ids.
    const auto selected_by = [&](const ContextEpoch& epoch) {
        std::vector<ContextArtifact> selected;
        for (const std::string& id : epoch.artifact_ids()) {
            const auto it = std::find_if(artifacts.begin(), artifacts.end(),
                                         [&](const auto& a) { return a.second.id() == id; });
            if (it == artifacts.end()) {
                throw std::logic_error("the epoch selects an artifact that is not a case: " + id);
            }
            selected.push_back(it->second);
        }
        return selected;
    };
    // The members every version holds, for a request assembled from the epoch and the artifacts it selects.
    const auto assembly_of = [](const ContextEpoch& epoch, const std::vector<ContextArtifact>& selected, char request,
                                char window, std::uint64_t estimated, std::uint64_t mandatory) {
        ContextAssemblyReceiptData data;
        data.context_epoch_id          = epoch.id();
        data.normalized_request_digest = digest(request);
        data.message_window_digest     = digest(window);
        data.artifact_ids              = epoch.artifact_ids();
        for (const ContextArtifact& artifact : selected) {
            if (artifact.kind() == neograph::ContextArtifactKind::RequiredSkill) {
                data.required_skill_artifact_ids.push_back(artifact.id());
            }
        }
        data.raw_from_sequence      = epoch.raw_from_sequence();
        data.raw_through_sequence   = epoch.raw_through_sequence();
        data.estimated_input_tokens = estimated;
        data.mandatory_input_tokens = mandatory;
        return data;
    };

    std::vector<ContextReceipt> out;
    const auto add = [&](std::string name, const ContextEpoch& epoch, const std::vector<ContextArtifact>& selected,
                         ContextAssemblyReceiptData data) {
        record_v3_oracle::SiblingContext context;
        context.epoch = epoch.serialize_canonical();
        for (const ContextArtifact& artifact : selected) context.artifacts.push_back(artifact.serialize_canonical());
        out.push_back({std::move(name), ContextAssemblyReceipt::create(std::move(data), epoch, selected),
                       std::move(context)});
    };
    {
        const ContextEpoch& epoch    = epoch_named("context_epoch_v1_successor");
        const auto          selected = selected_by(epoch);
        add("context_receipt_v1", epoch, selected, assembly_of(epoch, selected, 'a', 'b', 1500, 120));
    }
    {
        const ContextEpoch& epoch    = epoch_named("context_epoch_v2_breaks");
        const auto          selected = selected_by(epoch);
        auto                data     = assembly_of(epoch, selected, 'c', 'd', 4096, 512);
        data.assembled_artifact_ids =
            std::vector<std::string>(epoch.artifact_ids().rbegin(), epoch.artifact_ids().rend());
        std::map<std::string, neograph::StabilityClass> classes;
        std::map<std::string, neograph::ClassSource>    sources;
        for (const ContextArtifact& artifact : selected) {
            classes.emplace(artifact.id(), artifact.stability_class());
            sources.emplace(artifact.id(), artifact.declared_stability_class().has_value()
                                               ? neograph::ClassSource::Declared
                                               : neograph::ClassSource::Derived);
        }
        data.artifact_classes   = std::move(classes);
        data.class_sources      = std::move(sources);
        data.class_rule_version = neograph::STABILITY_DERIVATION_RULE_VERSION;
        data.stable_boundary    = neograph::ContextPrefixBoundary{1, 0};
        data.prefix_boundary    = neograph::ContextPrefixBoundary{2, 1};
        data.prefix_digest      = digest('e');
        data.tools_digest       = digest('f');
        data.break_reason       = epoch.break_reason();
        add("context_receipt_v2_assembled", epoch, selected, std::move(data));
    }
    {
        const ContextEpoch& epoch    = epoch_named("context_epoch_v2_extends");
        const auto          selected = selected_by(epoch);
        auto                data     = assembly_of(epoch, selected, '1', '2', 2048, 0);
        data.encoder_family          = "openai.chat";
        add("context_receipt_v2_family", epoch, selected, std::move(data));
    }
    return out;
}

// A record text, and the records today's parser reads it against when its format is read against others.
struct Case {
    std::string                                     name;
    std::string                                     text;
    std::optional<record_v3_oracle::SiblingContext> context;
};

inline std::vector<Case> cases() {
    std::vector<Case> out;
    for (const auto& [name, event] : events()) out.push_back({"event_" + name, event.serialize_canonical()});
    const auto first = first_journal();
    const auto j_v2  = journal_v2(first);
    out.push_back({"journal_first", first.serialize_canonical()});
    out.push_back({"journal_second", second_journal(first).serialize_canonical()});
    out.push_back({"journal_v2", j_v2.serialize_canonical()});
    out.push_back({"invocation", invocation().serialize_canonical()});
    out.push_back({"run_record_v2", run_record_v2_bytes()});
    out.push_back({"run_record", run_record(first).serialize_canonical()});
    out.push_back({"run_record_v4", run_record_v4().serialize_canonical()});
    out.push_back({"run_record_v5", run_record_v5(false).serialize_canonical()});
    out.push_back({"run_record_v5_logical", run_record_v5(true).serialize_canonical()});
    out.push_back({"run_record_v6", run_record_v6(false).serialize_canonical()});
    out.push_back({"run_record_v6_full", run_record_v6(true).serialize_canonical()});
    out.push_back({"run_record_v7", run_record_v7(j_v2, false).serialize_canonical()});
    out.push_back({"run_record_v7_full", run_record_v7(j_v2, true).serialize_canonical()});
    out.push_back({"run_record_v8", run_record_v8(first, false).serialize_canonical()});
    out.push_back({"run_record_v8_full", run_record_v8(j_v2, true).serialize_canonical()});
    out.push_back({"result", relation_child_result("child-1").serialize_canonical()});
    const auto [generation, lineage] = generation_and_lineage();
    out.push_back({"generation_v1", legacy_generation_bytes(1)});
    out.push_back({"generation_v2", legacy_generation_bytes(2)});
    out.push_back({"generation_v3", legacy_generation_bytes(3)});
    out.push_back({"generation", generation.serialize_canonical()});
    out.push_back({"lineage", lineage.serialize_canonical()});
    out.push_back({"relation_open", relation_open().serialize_canonical()});
    out.push_back({"relation_completed", relation_completed(2).serialize_canonical()});
    out.push_back({"relation_v2_open", relation_v2_open().serialize_canonical()});
    out.push_back({"relation_v2_completed", relation_v2_completed().serialize_canonical()});
    out.push_back({"head_open", head_open().serialize_canonical()});
    out.push_back({"head_closed", head_closed().serialize_canonical()});
    out.push_back({"module_link", module_link().serialize_canonical()});
    out.push_back({"command_pending", command_entry(1, false).serialize_canonical()});
    out.push_back({"command_completed", command_entry(2, true).serialize_canonical()});
    out.push_back({"command_settled", command_settled_entry().serialize_canonical()});
    out.push_back({"command_await", command_await_entry().serialize_canonical()});
    out.push_back({"publication_v1", publication_v1_bytes()});
    out.push_back({"publication_v2", publication_v2_bytes(false)});
    out.push_back({"publication_v2_null_gen", publication_v2_bytes(true)});
    out.push_back({"publication_v3", publication_v3_bytes()});
    out.push_back({"publication_v4", publication_v4_bytes(true)});
    out.push_back({"publication_v4_bare", publication_v4_bytes(false)});
    out.push_back({"publication_v5", publication_v5().serialize_canonical()});
    out.push_back({"publication_v6", publication_v6().serialize_canonical()});
    out.push_back({"publication_v7", publication_v7(false).serialize_canonical()});
    out.push_back({"publication_v7_synthesis", publication_v7(true).serialize_canonical()});
    out.push_back({"publication_v8_bare", publication_v8_bare().serialize_canonical()});
    out.push_back({"publication_v8_lineage", publication_v8_lineage().serialize_canonical()});
    out.push_back({"publication_v8_fenced", publication_v8_fenced().serialize_canonical()});
    out.push_back({"run_record_checkpointed", run_record_checkpointed().serialize_canonical()});
    out.push_back({"run_record_with_children", run_record_with_children()});
    out.push_back({"run_record_v4_children", run_record_v4_children()});
    out.push_back({"invocation_with_artifact", invocation_with_artifact().serialize_canonical()});
    out.push_back({"result_cancelled", result_cancelled().serialize_canonical()});
    out.push_back({"result_with_node_retries", result_with_node_retries().serialize_canonical()});
    out.push_back({"generation_successor", generation_successor().serialize_canonical()});
    out.push_back({"relation_replaced", relation_replaced().serialize_canonical()});
    out.push_back({"relation_v2_replaced", relation_v2_replaced().serialize_canonical()});
    out.push_back({"effect_outbox_entry", effect_outbox_entry().serialize_canonical()});
    out.push_back({"pending_input_absent", pending_input_absent().serialize_canonical()});
    out.push_back({"pending_input_null_result", pending_input_null_result().serialize_canonical()});
    out.push_back({"pending_input_value_result", pending_input_value_result().serialize_canonical()});
    out.push_back({"pending_effect_absent", pending_effect_absent().serialize_canonical()});
    out.push_back({"pending_effect_null_result", pending_effect_null_result().serialize_canonical()});
    out.push_back({"pending_effect_value_result", pending_effect_value_result().serialize_canonical()});
    out.push_back({"execution_lease", execution_lease().serialize_canonical()});
    out.push_back({"replacement_receipt", replacement_receipt().serialize_canonical()});
    out.push_back({"runtime_state_transfer_receipt",
                   runtime_state_transfer_receipt().serialize_canonical()});
    out.push_back({"graph_migration_receipt",
                   graph_migration_receipt().serialize_canonical()});
    out.push_back({"graph_migration_receipt_v1", graph_migration_receipt_v1_bytes()});
    out.push_back({"graph_migration_capsule",
                   graph_migration_capsule().serialize_canonical()});
    out.push_back({"fork_compatibility_receipt",
                   fork_compatibility_receipt().serialize_canonical()});
    out.push_back({"fork_compatibility_receipt_v1", fork_compatibility_receipt_v1_bytes()});
    out.push_back({"child_synthesis_record", child_synthesis_record().serialize_canonical()});
    out.push_back({"migration_plan", migration_plan().serialize_canonical()});
    out.push_back({"migration_plan_v1", migration_plan_v1_bytes()});
    for (const auto& [name, entry] : hook_outbox_entries()) out.push_back({name, entry.serialize_canonical()});
    for (const auto& [name, artifact] : context_artifacts()) out.push_back({name, artifact.serialize_canonical()});
    for (const auto& [name, epoch] : context_epochs()) out.push_back({name, epoch.serialize_canonical()});
    for (const auto& r : context_receipts()) out.push_back({r.name, r.receipt.serialize_canonical(), r.context});
    return out;
}

inline std::string crafted(const std::string& base, const std::function<void(json&)>& edit) {
    auto value = neograph::detail::parse_json_strict(base);
    edit(value);
    auto text = neograph::detail::canonical_json_bytes(value);
    const auto id = neograph::program::detail::record_v3::compute_own_id(text);
    if (id.empty()) return text;
    value["id"] = id;
    return neograph::detail::canonical_json_bytes(value);
}

// A first publication of a fork: the run's own lineage and generation, and the lineage head of the fork's source.
inline std::string publication_fork_text() {
    const auto source = source_lineage();
    return crafted(publication_v5().serialize_canonical(),
                   [&](json& v) { v["fork_source_lineage"] = json::parse(source.serialize_canonical()); });
}

// A first publication of a recorded replay: the run's own lineage and generation, and the lineage head of the replay's
// source.
inline std::string publication_recorded_replay_text() {
    return publication_v7(false).serialize_canonical();
}

// The run record of the first journal, ended by the result of child "child-1".
inline std::string run_record_ended_text() {
    return crafted(run_record(first_journal()).serialize_canonical(), [&](json& v) {
        v["terminal_result"] = json::parse(relation_child_result("child-1").serialize_canonical());
    });
}

// A publication whose run record is ended by the result of child "child-1", without a relation part.
inline std::string publication_run_ended_text() {
    return crafted(publication_v8_bare().serialize_canonical(),
                   [&](json& v) { v["run_record"] = json::parse(run_record_ended_text()); });
}

// A child's final publication: its run record ended by its result, and the completion of the parent's relation row
// with that result.
inline std::string publication_child_final_text() {
    return crafted(publication_v8_bare().serialize_canonical(), [&](json& v) {
        auto child            = relation_child("child-1", ProgramChildState::Completed);
        child.terminal_result = relation_child_result("child-1");
        v["run_record"]       = json::parse(run_record_ended_text());
        v["child_relations"]  = json{{"expected_epoch", 1},
                                     {"completion", json{{"parent_run_id", "run-1"},
                                                         {"child_fence", 1},
                                                         {"child", json::parse(serialize_program_child_record(child))},
                                                         {"expected_row_version", 2}}}};
    });
}

inline std::vector<Case> crafted_cases() {
    const auto obj = [](const char* tag) { return json{{"crafted", tag}}; };
    std::vector<Case> out;
    out.push_back({"crafted_run_pending_fork", crafted(run_record(first_journal()).serialize_canonical(), [&](json& v) {
        v["pending_effect"]                 = obj("pending-effect");
        v["fork_receipt"]                   = obj("fork-receipt");
        v["fork_source_run_id"]             = "run-source";
        v["fork_source_program_version_id"] = digest('c');
        v["fork_source_checkpoint_id"]      = "checkpoint-1";
    })});
    out.push_back({"crafted_invocation_activation", crafted(invocation().serialize_canonical(), [&](json& v) {
        v["selected_activation"] = obj("activation");
    })});
    out.push_back({"crafted_result_monetary", crafted(relation_child_result("child-1").serialize_canonical(), [&](json& v) {
        v["monetary_records"] = json::array({obj("monetary")});
    })});
    out.push_back({"crafted_generation_receipts", crafted(generation_successor().serialize_canonical(), [&](json& v) {
        v["replacement_receipt"]            = obj("replacement");
        v["graph_migration_receipt"]        = obj("graph-migration");
        v["runtime_state_transfer_receipt"] = obj("state-transfer");
    })});
    out.push_back({"crafted_command_settled", crafted(command_await_entry().serialize_canonical(), [&](json& v) {
        v["settled_members"] = json{{"root.join.0", json{{"status", "completed"}}}};
        v["terminal_result"] = obj("result");
    })});
    const auto [generation, lineage] = generation_and_lineage();
    const auto source                = source_lineage();
    out.push_back({"crafted_publication_all", crafted(publication_v8_lineage().serialize_canonical(), [&](json& v) {
        v["run_generation"]                 = json::parse(generation.serialize_canonical());
        v["migration_plan"]                 = obj("migration-plan");
        v["fork_source_lineage"]            = json::parse(source.serialize_canonical());
        v["context_publication"]            = obj("context");
        v["child_synthesis_records"]        = json::array({obj("synthesis")});
        v["recorded_replay_source"]         = json{{"run_id", "run-source"}, {"run_record_id", digest('e')},
                                                   {"journal_head", digest('f')}, {"lineage_head_id", source.id()}};
        v["recorded_replay_source_lineage"] = json::parse(source.serialize_canonical());
        v["child_relations"] = json{{"expected_epoch", 3},
            {"completion", json{{"parent_run_id", "run-1"}, {"child_fence", 1},
                                {"child", json::parse(serialize_program_child_record(relation_child("child-1")))},
                                {"expected_row_version", 2}}}};
    })});
    return out;
}

}  // namespace record_v3_cases

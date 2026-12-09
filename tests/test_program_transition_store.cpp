#include <neograph/program/transition_store.h>
#include <neograph/program/replay.h>

#include "canonical_json.h"
#include "child_pause.h"
#include "own_head_hints.h"
#include "publication_plan.h"
#include "record_v3_error.h"
#include "run_record_cache.h"
#include "synthesis_heads_cache.h"
#include "store_method_counters.h"
#include "transition_history_fold.h"
#include "transition_validator.h"
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
#include <neograph/program/sqlite_transition_store.h>

#include "fixtures/unique_temp_dir.h"
#include "sqlite_v3_store_shadow.h"

#include <sqlite3.h>
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
#include <neograph/program/postgres_transition_store.h>
#include <libpq-fe.h>

#ifndef _WIN32
#include <sys/socket.h>
#endif

#include "postgres_pipeline.h"
#endif
#if defined(NEOGRAPH_PROGRAM_TESTING)
#include "fixtures/memory_store_shadow.h"
#endif
#include "fixtures/program_store_backends.h"
#include "../wasm/js_store_codec.h"
#include <gtest/gtest.h>
#include <tuple>

#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/use_awaitable.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#if NEOGRAPH_BUILD_THREADS
#include <barrier>
#endif
#include <chrono>
#include <cstdlib>
#include <filesystem>
#if NEOGRAPH_BUILD_THREADS
#include <future>
#endif
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#if NEOGRAPH_BUILD_THREADS
#include <thread>
#endif
#include <utility>
#include "fixtures/store_handle.h"
#include "fixtures/relation_forwarding.h"
#include "fixtures/relation_children.h"

using neograph::program::test_support::OwnedTransitionStore;
namespace {
using namespace neograph::program;
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
SQLiteProgramTransitionStore::Options sqlite_v2_options() {
    SQLiteProgramTransitionStore::Options options;
    options.write_format = 2;
    return options;
}
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
PostgreSQLProgramTransitionStore::Options postgres_v2_options() {
    PostgreSQLProgramTransitionStore::Options options;
    options.write_format = 2;
    return options;
}
#endif
using neograph::program::test::children_of;
using neograph::ContextArtifact;
using neograph::ContextArtifactData;
using neograph::ContextArtifactKind;
using neograph::ContextAssemblyReceipt;
using neograph::ContextAssemblyReceiptData;
using neograph::ContextEpoch;
using neograph::ContextEpochData;
using neograph::ContextPlacement;
using neograph::ContextPrefixClaim;
using neograph::RuntimeGuaranteeProfile;
std::string digest(char c) {
    return "sha256:" + std::string(64, c);
}
using neograph::json;
RunBudget budget() {
    return {1000, 100, 100, 1, 1, 10, 0, 0, 0};
}
CoreCheckpointIdentity checkpoint() {
    return {"main", digest('4'),
            program_root_core_thread_id("run-1", digest('4')),
            "checkpoint-1", 1};
}
ProgramJournalRecord start_journal() {
    return ProgramJournalRecord::create({{},
                                         "run-1",
                                         digest('1'),
                                         digest('2'),
                                         1,
                                         {"root", ContinuationState::Running, 1},
                                         budget(),
                                         {},
                                         std::nullopt,
                                         10});
}
ProgramEvent event(std::uint64_t       sequence,
                   ProgramEventKind    kind,
                   ProgramEventPayload payload,
                   std::int64_t        time    = 10,
                   std::uint64_t       attempt = 1) {
    ProgramEvent value;
    value.sequence           = sequence;
    value.timestamp_ms       = time;
    value.run_id             = "run-1";
    value.program_version_id = digest('1');
    value.bundle_id          = digest('2');
    value.operation_id       = "root";
    value.core_generation_id = digest('4');
    value.core_run_id = program_root_core_thread_id(value.run_id, digest('4'));
    value.trace_id           = "trace-1";
    value.kind               = kind;
    value.payload            = std::move(payload);
    value.attempt            = attempt;
    return ProgramEvent::create(std::move(value));
}
ProgramRunRecord start_run(const ProgramJournalRecord& journal) {
    ProgramRunRecordData data;
    data.owner_scope         = "owner-a";
    data.run_id              = journal.run_id;
    data.program_version_id  = journal.program_version_id;
    data.bundle_id           = journal.bundle_id;
    data.binding_fingerprint = digest('3');
    RunInvocation invocation;
    invocation.owner_scope        = data.owner_scope;
    invocation.agent_id           = "agent-a";
    invocation.program_version_id = data.program_version_id;
    invocation.run_id             = data.run_id;
    invocation.budget             = budget();
    invocation.input              = {{"input", 1}};
    invocation.message_sequence   = 1;
    invocation.idempotency_key    = "idem-1";
    invocation.correlation_id     = "trace-1";
    data.invocation               = std::move(invocation);
    data.continuation             = journal.continuation;
    data.remaining_budget         = journal.remaining_budget;
    data.journal_head             = journal.id;
    data.event_sequence           = 1;
    data.created_at_ms            = 10;
    data.updated_at_ms            = 10;
    return ProgramRunRecord::create(std::move(data));
}
ProgramRunRecordData copy_run_record_data(const ProgramRunRecord& run) {
    ProgramRunRecordData data;
    data.owner_scope                      = run.owner_scope();
    data.run_id                           = run.run_id();
    data.program_version_id               = run.program_version_id();
    data.bundle_id                        = run.bundle_id();
    data.binding_fingerprint              = run.binding_fingerprint();
    data.invocation                       = run.invocation();
    if (run.logical_run_id() != run.run_id()) data.logical_run_id = run.logical_run_id();
    data.child_depth                      = run.child_depth();
    data.continuation                     = run.continuation();
    data.remaining_budget                 = run.remaining_budget();
    data.exact_checkpoint                 = run.exact_checkpoint();
    data.exact_checkpoint_content_id      = run.exact_checkpoint_content_id();
    data.attempt_resume                   = run.attempt_resume();
    data.settled_branches                 = run.settled_branches();
    data.pending_input                    = run.pending_input();
    data.pending_effect                   = run.pending_effect();
    data.terminal_result                  = run.terminal_result();
    data.fork_receipt                     = run.fork_receipt();
    data.journal_head                     = run.journal_head();
    data.fork_source_run_id               = run.fork_source_run_id();
    data.fork_source_program_version_id   = run.fork_source_program_version_id();
    data.fork_source_checkpoint_id        = run.fork_source_checkpoint_id();
    data.recorded_binding_set_fingerprint = run.recorded_binding_set_fingerprint();
    data.event_sequence                   = run.event_sequence();
    data.effect_sequence                  = run.effect_sequence();
    data.created_at_ms                    = run.created_at_ms();
    data.updated_at_ms                    = run.updated_at_ms();
    return data;
}
ProgramTransitionPublication start_publication() {
    auto journal = start_journal();
    return {start_run(journal),
            journal,
            {event(1, ProgramEventKind::Started, ProgramStartedEvent{budget()})},
            {}};
}

ProgramContextPublication context_publication(
    std::uint64_t sequence,
    std::optional<std::string> predecessor = std::nullopt,
    std::vector<ContextArtifact> artifacts = {}, std::string run_id = "run-1") {
    std::vector<std::string> artifact_ids;
    artifact_ids.reserve(artifacts.size());
    for (const auto& artifact : artifacts) artifact_ids.push_back(artifact.id());
    ContextEpochData epoch_data{std::move(run_id), sequence, std::move(predecessor), {}, 0, 0,
                                 digest('9'), std::move(artifact_ids),
                                 RuntimeGuaranteeProfile::Recorded};
    auto epoch = ContextEpoch::create(std::move(epoch_data));
    ContextAssemblyReceiptData receipt_data{epoch.id(), digest('a'), digest('b'),
                                            epoch.artifact_ids(), {}, 0, 0, 1, 0};
    auto receipt = ContextAssemblyReceipt::create(std::move(receipt_data), epoch, artifacts);
    return {std::move(epoch), std::move(artifacts), std::move(receipt)};
}

// An epoch over a feed that records the order of its artifacts, with the receipt of its assembly.
ProgramContextPublication ordered_context_publication(
    std::uint64_t sequence, std::optional<std::string> predecessor, std::uint64_t through,
    std::vector<ContextArtifact> artifacts, std::optional<ContextPrefixClaim> claim,
    std::string run_id = "run-1", neograph::AssemblyLayout layout = neograph::AssemblyLayout::Legacy,
    std::optional<neograph::ContextBreakReason> reason = std::nullopt) {
    ContextEpochData epoch_data;
    epoch_data.run_id = std::move(run_id);
    epoch_data.sequence = sequence;
    epoch_data.predecessor_id = std::move(predecessor);
    epoch_data.feed_id = "feed";
    epoch_data.raw_from_sequence = 1;
    epoch_data.raw_through_sequence = through;
    epoch_data.raw_window_digest = digest('9');
    for (const auto& artifact : artifacts) epoch_data.artifact_ids.push_back(artifact.id());
    epoch_data.ordered_artifact_ids = epoch_data.artifact_ids;
    epoch_data.prefix_claim = claim;
    epoch_data.break_reason = reason;
    epoch_data.assembly_layout = layout;
    auto epoch = ContextEpoch::create(std::move(epoch_data));
    ContextAssemblyReceiptData receipt_data;
    receipt_data.context_epoch_id = epoch.id();
    if (reason) receipt_data.break_reason = reason;
    receipt_data.normalized_request_digest = digest('a');
    receipt_data.message_window_digest = digest('b');
    receipt_data.artifact_ids = epoch.artifact_ids();
    receipt_data.raw_from_sequence = 1;
    receipt_data.raw_through_sequence = through;
    receipt_data.estimated_input_tokens = 1;
    receipt_data.assembled_artifact_ids = *epoch.ordered_artifact_ids();
    receipt_data.artifact_classes.emplace();
    receipt_data.class_sources.emplace();
    receipt_data.class_rule_version = neograph::STABILITY_DERIVATION_RULE_VERSION;
    for (const auto& artifact : artifacts) {
        receipt_data.artifact_classes->emplace(artifact.id(), artifact.stability_class());
        receipt_data.class_sources->emplace(artifact.id(), artifact.declared_stability_class()
                                                               ? neograph::ClassSource::Declared
                                                               : neograph::ClassSource::Derived);
        if (artifact.kind() == ContextArtifactKind::RequiredSkill) {
            receipt_data.required_skill_artifact_ids.push_back(artifact.id());
        }
    }
    receipt_data.encoder_family = "openai.chat";
    auto receipt = ContextAssemblyReceipt::create(std::move(receipt_data), epoch, artifacts);
    return {std::move(epoch), std::move(artifacts), std::move(receipt)};
}

ContextArtifact context_skill(std::string text) {
    return ContextArtifact::create(ContextArtifactData{ContextArtifactKind::RequiredSkill,
                                                        "skill", digest('c'), {}, 0, 0, "text/plain",
                                                        ContextPlacement::BeforeHistory, 0, true,
                                                        json(std::move(text))});
}

ContextArtifact context_note(std::string text) {
    return ContextArtifact::create(ContextArtifactData{ContextArtifactKind::DerivedContext,
                                                        "note", digest('d'), {}, 0, 0, "text/plain",
                                                        ContextPlacement::AfterHistory, 0, false,
                                                        json(std::move(text))});
}

ProgramContextPublication transferred_context_publication(
    const ProgramContextPublication& source, std::string run_id) {
    ContextEpochData epoch_data{std::move(run_id), 1, std::nullopt, source.epoch.feed_id(),
                                source.epoch.raw_from_sequence(),
                                source.epoch.raw_through_sequence(),
                                source.epoch.raw_window_digest(), source.epoch.artifact_ids(),
                                source.epoch.guarantee_profile()};
    epoch_data.ordered_artifact_ids = source.epoch.ordered_artifact_ids();
    epoch_data.assembly_layout = source.epoch.assembly_layout();
    auto epoch = ContextEpoch::create(std::move(epoch_data));
    ContextAssemblyReceiptData receipt_data{
        epoch.id(), source.assembly_receipt.normalized_request_digest(),
        source.assembly_receipt.message_window_digest(),
        source.assembly_receipt.artifact_ids(),
        source.assembly_receipt.required_skill_artifact_ids(),
        source.assembly_receipt.raw_from_sequence(),
        source.assembly_receipt.raw_through_sequence(),
        source.assembly_receipt.estimated_input_tokens(),
        source.assembly_receipt.mandatory_input_tokens()};
    receipt_data.assembled_artifact_ids = source.assembly_receipt.assembled_artifact_ids();
    receipt_data.artifact_classes = source.assembly_receipt.artifact_classes();
    receipt_data.class_sources = source.assembly_receipt.class_sources();
    receipt_data.class_rule_version = source.assembly_receipt.class_rule_version();
    receipt_data.encoder_family = source.assembly_receipt.encoder_family();
    receipt_data.stable_boundary = source.assembly_receipt.stable_boundary();
    receipt_data.prefix_boundary = source.assembly_receipt.prefix_boundary();
    receipt_data.prefix_digest = source.assembly_receipt.prefix_digest();
    receipt_data.tools_digest = source.assembly_receipt.tools_digest();
    auto artifacts = source.artifacts;
    auto receipt = ContextAssemblyReceipt::create(std::move(receipt_data), epoch, artifacts);
    return {std::move(epoch), std::move(artifacts), std::move(receipt)};
}

// A pending hook head of run-1. Heads made with different `definition` digits are different invocations of one event.
neograph::HookOutboxEntry pending_hook_outbox_entry(char definition = 'f') {
    const auto runtime = neograph::RuntimeEvent::create(
        {{}, 1, neograph::HookPhase::BeforeTerminalPublication, "program_terminal",
         "owner-a", "run-1", json::object()});
    const auto invocation = neograph::HookInvocation::create(
        {{}, digest(definition), runtime.id(), "audit",
         neograph::HookPhase::BeforeTerminalPublication,
         neograph::HookDelivery::BlockingMandatory, neograph::HookFailureMode::FailClosed,
         neograph::HookIdempotency::NonIdempotent, neograph::ToolEffectClass::ExternalWrite,
         {}, {}, json::object()});
    return neograph::HookOutboxEntry::create(
        {invocation, runtime, neograph::HookExecutionState::Pending, 0, 2,
         std::chrono::system_clock::time_point(std::chrono::milliseconds(1000000))});
}

neograph::HookOutboxEntry hook_outbox_entry_with_state(
    const neograph::HookOutboxEntry& previous, neograph::HookExecutionState state) {
    auto data = previous.data();
    data.state = state;
    data.attempt_count = 1;
    data.fencing_token = 1;
    data.lease_expires_at = {};
    if (state == neograph::HookExecutionState::Succeeded) {
        data.receipt = neograph::HookExecutionReceipt::create(
            {data.invocation.id(), 1, state, {"effect", true, true, {}}, {}});
    } else {
        data.receipt.reset();
    }
    return neograph::HookOutboxEntry::create(std::move(data));
}

ContextArtifact hook_output_artifact() {
    return ContextArtifact::create(ContextArtifactData{ContextArtifactKind::HookOutput,
                                                        "hook", digest('c'), {}, 0, 0,
                                                        "application/json",
                                                        ContextPlacement::BeforeLatestUser,
                                                        0, false, json{{"hook", true}}});
}

ProgramExecutionLease execution_lease(
    const ProgramTransitionPublication& publication,
    std::string holder_id = digest('6')) {
    const auto& run = publication.run_record;
    const auto& started = publication.events.front();
    return ProgramExecutionLease(ProgramExecutionLeaseData{
        run.owner_scope(), run.run_id(), run.continuation().attempt,
        run.program_version_id(), run.bundle_id(), "main",
        started.core_generation_id, started.core_run_id, std::move(holder_id),
        run.updated_at_ms(),
        run.updated_at_ms() + static_cast<std::int64_t>(
                                  run.remaining_budget().wall_time_ms)});
}

ProgramTransitionPublication start_publication_for(std::string run_id,
                                                    std::string version_id,
                                                    std::string bundle_id,
                                                    RunBudget   granted,
                                                    std::int64_t time,
                                                    json input = json{{"input", 1}}) {
    auto journal = ProgramJournalRecord::create({{},
                                                 run_id,
                                                 version_id,
                                                 bundle_id,
                                                 1,
                                                 {"root", ContinuationState::Running, 1},
                                                 granted,
                                                 {},
                                                 std::nullopt,
                                                 time});
    RunInvocation invocation;
    invocation.owner_scope        = "owner-a";
    invocation.agent_id           = "agent-a";
    invocation.program_version_id = version_id;
    invocation.run_id             = run_id;
    invocation.budget             = granted;
    invocation.input              = std::move(input);
    invocation.message_sequence   = 1;
    invocation.idempotency_key    = "idem-" + run_id;
    invocation.correlation_id     = "trace-" + run_id;

    ProgramRunRecordData data;
    data.owner_scope         = invocation.owner_scope;
    data.run_id              = run_id;
    data.program_version_id  = version_id;
    data.bundle_id           = bundle_id;
    data.binding_fingerprint = digest('3');
    data.invocation          = std::move(invocation);
    data.continuation        = journal.continuation;
    data.remaining_budget    = granted;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = time;
    data.updated_at_ms       = time;
    auto run                 = ProgramRunRecord::create(std::move(data));

    ProgramEvent started;
    started.sequence           = 1;
    started.timestamp_ms       = time;
    started.run_id             = run_id;
    started.program_version_id = version_id;
    started.bundle_id          = bundle_id;
    started.operation_id       = "root";
    started.core_generation_id = digest('4');
    started.core_run_id        = "thread-" + run_id;
    started.trace_id           = "trace-" + run_id;
    started.kind               = ProgramEventKind::Started;
    started.payload            = ProgramStartedEvent{granted};
    started.attempt            = 1;
    return {std::move(run), std::move(journal), {ProgramEvent::create(std::move(started))}, {}};
}

void attach_initial_lineage(ProgramTransitionPublication& publication) {
    const auto& run        = publication.run_record;
    const auto  lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(),
        run.id(), run.journal_head(), std::nullopt, run.created_at_ms()});
    auto lineage = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(),
        run.journal_head(), publication.journal_record.remaining_budget,
        publication.journal_record.inflight_reservation, std::nullopt, run.created_at_ms(),
        run.updated_at_ms()});
    publication.run_generation = std::move(generation);
    publication.run_lineage    = std::move(lineage);
}

// The lineage of a child run: its first generation records the child's depth.
void attach_child_lineage(ProgramTransitionPublication& publication) {
    const auto& run        = publication.run_record;
    const auto  lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(),
        run.id(), run.journal_head(), std::nullopt, run.created_at_ms(), run.child_depth()});
    auto lineage = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(),
        run.journal_head(), publication.journal_record.remaining_budget,
        publication.journal_record.inflight_reservation, std::nullopt, run.created_at_ms(),
        run.updated_at_ms()});
    publication.run_generation = std::move(generation);
    publication.run_lineage    = std::move(lineage);
}

// The publication after `previous` whose run record and journal record carry the given fences.
ProgramTransitionPublication next_publication_with_fences(const ProgramTransitionPublication& previous,
                                                          std::uint64_t run_fence, std::uint64_t journal_fence) {
    auto journal = ProgramJournalRecord::create({previous.journal_record.id,
                                                 "run-1",
                                                 digest('1'),
                                                 digest('2'),
                                                 previous.journal_record.sequence + 1,
                                                 {"root", ContinuationState::Running, 1, journal_fence},
                                                 budget(),
                                                 {},
                                                 std::nullopt,
                                                 20});
    auto data          = copy_run_record_data(previous.run_record);
    data.continuation  = {"root", ContinuationState::Running, 1, run_fence};
    data.journal_head  = journal.id;
    data.updated_at_ms = 20;
    return {ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
}

void attach_same_generation_lineage(ProgramTransitionPublication& publication,
                                    const ProgramRunLineage&      previous) {
    const auto& run = publication.run_record;
    publication.run_generation.reset();
    publication.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        previous.owner_scope(), previous.lineage_id(), previous.root_run_id(),
        previous.active_generation(), previous.active_generation_id(), run.id(), run.journal_head(),
        publication.journal_record.remaining_budget,
        publication.journal_record.inflight_reservation, previous.id(), previous.created_at_ms(),
        run.updated_at_ms()});
}

void attach_successor_lineage(ProgramTransitionPublication& publication,
                               const ProgramRunLineage&      previous) {
    const auto& run = publication.run_record;
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), previous.lineage_id(), previous.active_generation() + 1, run.run_id(),
        run.program_version_id(), run.bundle_id(), run.id(), run.journal_head(),
        previous.active_generation_id(), run.created_at_ms()});
    publication.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        previous.owner_scope(), previous.lineage_id(), previous.root_run_id(),
        generation.generation(), generation.id(), run.id(), run.journal_head(),
        publication.journal_record.remaining_budget,
        publication.journal_record.inflight_reservation, previous.id(), previous.created_at_ms(),
        run.updated_at_ms()});
    publication.run_generation = std::move(generation);
}

ProgramJavaScriptCommandJournalEntry replacement_checkpoint_entry(
    std::uint64_t sequence, bool completed, const json& handoff,
    std::string bundle_id = digest('2')) {
    std::optional<json> result;
    if (completed) {
        result = json{{"status", "completed"},
                      {"output", handoff},
                      {"failure", nullptr},
                      {"execution_trace", json::array()},
                      {"usage", json{{"wall_time_ms", 0},
                                     {"model_tokens", 0},
                                     {"monetary_microunits", 0},
                                     {"program_operations", 0},
                                     {"core_steps", 0},
                                     {"peak_concurrency", 0}}}};
    }
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence, std::move(bundle_id), 1,
        JavaScriptCommand::checkpoint("replacement:checkpoint", handoff), digest('8'),
        std::move(result)});
}

void attach_replacement_successor(
    ProgramTransitionPublication&                 publication,
    const ProgramRunLineage&                      previous,
    const ProgramRunGeneration&                   predecessor,
    const ProgramRunRecord&                       source,
    const ProgramJavaScriptCommandJournalEntry& checkpoint,
    const std::vector<ProgramContextPublication>& source_contexts = {},
    const std::vector<neograph::HookOutboxEntry>& source_hooks = {}) {
    const auto handoff = checkpoint.command().arguments().at("value");
    auto receipt = ProgramReplacementReceipt(ProgramReplacementReceiptData{
        source.owner_scope(),
        previous.lineage_id(),
        predecessor.generation(),
        predecessor.id(),
        previous.id(),
        source.run_id(),
        source.id(),
        source.journal_head(),
        source.program_version_id(),
        source.bundle_id(),
        checkpoint.coordinate_id(),
        checkpoint.id(),
        program_replacement_handoff_identity(handoff),
        predecessor.generation() + 1,
        publication.run_record.run_id(),
        publication.run_record.program_version_id(),
        publication.run_record.bundle_id(),
        program_replacement_input_identity(publication.run_record.invocation().input),
        publication.run_record.invocation().canonical_identity(),
        publication.run_record.binding_fingerprint(),
        publication.run_record.id(),
        publication.run_record.journal_head()});
    std::optional<ProgramRuntimeStateTransferReceipt> transfer;
    const auto prior_transfer = predecessor.runtime_state_transfer_receipt();
    if (!source_contexts.empty() || !source_hooks.empty() ||
        (prior_transfer && !prior_transfer->hook_references().empty())) {
        std::vector<std::string> context_ids;
        for (const auto& context : source_contexts) context_ids.push_back(context.epoch.id());
        std::vector<ProgramRuntimeStateTransferHookReference> hooks;
        if (prior_transfer) {
            hooks = prior_transfer->hook_references();
        }
        for (const auto& hook : source_hooks) {
            const auto state = hook.data().state;
            if (state == neograph::HookExecutionState::Succeeded ||
                state == neograph::HookExecutionState::Cancelled) continue;
            hooks.push_back({hook.data().invocation.id(), hook.id(), hook.data().event.id()});
        }
        transfer.emplace(ProgramRuntimeStateTransferReceiptData{
            source.owner_scope(), previous.lineage_id(), predecessor.id(), previous.id(),
            source.run_id(), source.id(), source.journal_head(), predecessor.generation() + 1,
            publication.run_record.run_id(), publication.run_record.id(),
            publication.run_record.journal_head(), std::move(context_ids),
            publication.context_publication
                ? std::optional<std::string>(publication.context_publication->epoch.id())
                : std::nullopt,
            std::move(hooks)});
    }
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        publication.run_record.owner_scope(), previous.lineage_id(),
        predecessor.generation() + 1, publication.run_record.run_id(),
        publication.run_record.program_version_id(), publication.run_record.bundle_id(),
        publication.run_record.id(), publication.run_record.journal_head(), predecessor.id(),
        publication.run_record.created_at_ms(), publication.run_record.child_depth(),
        std::move(receipt), std::nullopt, std::move(transfer)});
    publication.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        previous.owner_scope(), previous.lineage_id(), previous.root_run_id(),
        generation.generation(), generation.id(), publication.run_record.id(),
        publication.run_record.journal_head(), publication.journal_record.remaining_budget,
        publication.journal_record.inflight_reservation, previous.id(), previous.created_at_ms(),
        publication.run_record.updated_at_ms(), previous.committed_descendant_budget()});
    publication.run_generation = std::move(generation);
}

// A fork takes its share of the source's amounts. max_concurrency is a limit:
// the fork carries its own and the source keeps its own (#414), unless the
// test asks for the debit that used to be made.
void attach_fork_split(ProgramTransitionPublication& publication,
                       const ProgramRunLineage&      source,
                       bool                          debit_concurrency = false) {
    attach_initial_lineage(publication);
    const auto debit = [debit_concurrency](RunBudget remaining, const RunBudget& allocated) {
        remaining.wall_time_ms -= allocated.wall_time_ms;
        remaining.model_tokens -= allocated.model_tokens;
        remaining.monetary_microunits -= allocated.monetary_microunits;
        if (debit_concurrency) remaining.max_concurrency -= allocated.max_concurrency;
        remaining.max_program_operations -= allocated.max_program_operations;
        remaining.max_core_steps -= allocated.max_core_steps;
        remaining.max_dynamic_compiles -= allocated.max_dynamic_compiles;
        remaining.max_child_depth -= allocated.max_child_depth;
        remaining.max_total_children -= allocated.max_total_children;
        return remaining;
    };
    publication.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        source.owner_scope(), source.lineage_id(), source.root_run_id(),
        source.active_generation(), source.active_generation_id(), source.active_run_record_id(),
        source.active_journal_head(),
        debit(source.remaining_budget(), publication.journal_record.remaining_budget),
        source.inflight_reservation(), source.id(), source.created_at_ms(),
        publication.run_record.updated_at_ms(), source.committed_descendant_budget()});
}

ProgramJavaScriptCommandJournalEntry javascript_command_entry(std::uint64_t sequence,
                                                              bool          completed,
                                                              std::uint64_t ordinal = 1) {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence, digest('2'), ordinal,
        JavaScriptCommand::call_core("journal:store", "main", json{{"input", 1}}), digest('8'),
        completed ? std::optional<json>{json{{"status", "completed"}}} : std::nullopt});
}

ProgramTransitionPublication javascript_command_publication(
    const ProgramTransitionPublication&  previous,
    ProgramJavaScriptCommandJournalEntry command,
    std::int64_t                         time,
    std::optional<RunBudget>             remaining   = std::nullopt,
    RunBudget                            reservation = {}) {
    const auto           old_run = previous.run_record;
    auto                 journal = ProgramJournalRecord::create(
        {previous.journal_record.id, old_run.run_id(), old_run.program_version_id(),
                         old_run.bundle_id(), previous.journal_record.sequence + 1, old_run.continuation(),
                         remaining.value_or(old_run.remaining_budget()), reservation, old_run.exact_checkpoint(),
                         time});
    ProgramRunRecordData data;
    data.owner_scope                      = old_run.owner_scope();
    data.run_id                           = old_run.run_id();
    data.program_version_id               = old_run.program_version_id();
    data.bundle_id                        = old_run.bundle_id();
    data.binding_fingerprint              = old_run.binding_fingerprint();
    data.invocation                       = old_run.invocation();
    data.child_depth                      = old_run.child_depth();
    data.continuation                     = journal.continuation;
    data.remaining_budget                 = journal.remaining_budget;
    data.exact_checkpoint                 = old_run.exact_checkpoint();
    data.exact_checkpoint_content_id      = old_run.exact_checkpoint_content_id();
    data.pending_input                    = old_run.pending_input();
    data.pending_effect                   = old_run.pending_effect();
    data.terminal_result                  = old_run.terminal_result();
    data.fork_receipt                     = old_run.fork_receipt();
    data.fork_source_run_id               = old_run.fork_source_run_id();
    data.fork_source_program_version_id   = old_run.fork_source_program_version_id();
    data.fork_source_checkpoint_id        = old_run.fork_source_checkpoint_id();
    data.recorded_binding_set_fingerprint = old_run.recorded_binding_set_fingerprint();
    data.journal_head                     = journal.id;
    data.event_sequence                   = old_run.event_sequence();
    data.effect_sequence                  = old_run.effect_sequence();
    data.created_at_ms                    = old_run.created_at_ms();
    data.updated_at_ms                    = time;
    return {ProgramRunRecord::create(std::move(data)),
            std::move(journal),
            {},
            {},
            std::nullopt,
             {std::move(command)}};
}

struct ReplacementBoundary {
    ProgramTransitionPublication                 publication;
    ProgramJavaScriptCommandJournalEntry completed_checkpoint;
};

ReplacementBoundary publish_replacement_boundary(BlockingProgramTransitionStore& store,
                                                   bool recorded_source = false,
                                                   std::optional<ProgramContextPublication> context = {},
                                                   std::vector<neograph::HookOutboxEntry> hooks = {}) {
    auto source = start_publication();
    if (recorded_source) {
        auto source_data = copy_run_record_data(source.run_record);
        source_data.recorded_binding_set_fingerprint = digest('f');
        source.run_record = ProgramRunRecord::create(std::move(source_data));
    }
    source.context_publication = std::move(context);
    source.hook_outbox_entries = std::move(hooks);
    attach_initial_lineage(source);
    if (store.compare_publish("owner-a", {}, 1, source) !=
        ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("could not publish replacement source");
    }
    const json handoff{{"cursor", 7}, {"state", "ready"}};
    auto pending = javascript_command_publication(
        source, replacement_checkpoint_entry(1, false, handoff), 20);
    attach_same_generation_lineage(pending, *source.run_lineage);
    if (store.compare_publish("owner-a", source.journal_record.id, 1, pending) !=
        ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("could not publish replacement checkpoint coordinate");
    }
    auto completed_entry = replacement_checkpoint_entry(2, true, handoff);
    auto completed = javascript_command_publication(pending, completed_entry, 30);
    attach_same_generation_lineage(completed, *pending.run_lineage);
    if (store.compare_publish("owner-a", pending.journal_record.id, 1, completed) !=
        ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("could not publish replacement checkpoint result");
    }
    return {std::move(completed), std::move(completed_entry)};
}

void exercise_javascript_command_history(BlockingProgramTransitionStore& store) {
    EXPECT_FALSE(store.load_command_publication_head("owner-a", "run-1"));
    const auto start = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);
    const auto empty_head = store.load_command_publication_head("owner-a", "run-1");
    ASSERT_TRUE(empty_head);
    EXPECT_EQ(empty_head->run_record.id(), start.run_record.id());
    EXPECT_EQ(empty_head->journal_record.id, start.journal_record.id);
    EXPECT_FALSE(empty_head->latest_command);
    EXPECT_FALSE(store.load_command_publication_head("owner-b", "run-1"));
    const auto pending =
        javascript_command_publication(start, javascript_command_entry(1, false), 20);
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, pending),
              ProgramTransitionPublishResult::Published);
    const auto held_pending = store.load_command_publication_head("owner-a", "run-1");
    ASSERT_TRUE(held_pending && held_pending->latest_command);
    EXPECT_TRUE(held_pending->latest_command->pending());
    EXPECT_EQ(held_pending->latest_command->sequence(), 1U);
    const auto out_of_order =
        javascript_command_publication(pending, javascript_command_entry(2, false, 2), 25);
    EXPECT_EQ(store.compare_publish("owner-a", pending.journal_record.id, 1, out_of_order),
              ProgramTransitionPublishResult::Conflict);
    const auto completed =
        javascript_command_publication(pending, javascript_command_entry(2, true), 30);
    ASSERT_EQ(store.compare_publish("owner-a", pending.journal_record.id, 1, completed),
              ProgramTransitionPublishResult::Published);
    const auto duplicate =
        javascript_command_publication(completed, javascript_command_entry(3, true), 40);
    EXPECT_EQ(store.compare_publish("owner-a", completed.journal_record.id, 1, duplicate),
              ProgramTransitionPublishResult::Conflict);
    const auto second_pending =
        javascript_command_publication(completed, javascript_command_entry(3, false, 2), 50);
    ASSERT_EQ(store.compare_publish("owner-a", completed.journal_record.id, 1, second_pending),
              ProgramTransitionPublishResult::Published);
    const auto second_completed =
        javascript_command_publication(second_pending, javascript_command_entry(4, true, 2), 60);
    ASSERT_EQ(store.compare_publish("owner-a", second_pending.journal_record.id, 1, second_completed),
              ProgramTransitionPublishResult::Published);

    const auto commands = store.load_javascript_commands("owner-a", "run-1", 0);
    ASSERT_EQ(commands.size(), 4U);
    EXPECT_TRUE(commands[0].pending());
    EXPECT_TRUE(commands[1].completed());
    EXPECT_TRUE(commands[2].pending());
    EXPECT_TRUE(commands[3].completed());
    EXPECT_EQ(commands[0].coordinate_id(), commands[1].coordinate_id());
    EXPECT_EQ(commands[2].coordinate_id(), commands[3].coordinate_id());
    const auto head = store.load_command_publication_head("owner-a", "run-1");
    ASSERT_TRUE(head && head->latest_command);
    EXPECT_EQ(head->run_record.id(), second_completed.run_record.id());
    EXPECT_EQ(head->journal_record.id, second_completed.journal_record.id);
    EXPECT_EQ(head->latest_command->id(), commands.back().id());
    EXPECT_TRUE(held_pending->latest_command->pending());
    EXPECT_EQ(held_pending->run_record.id(), pending.run_record.id());
    EXPECT_FALSE(empty_head->latest_command);
}

void exercise_command_head_concurrency(BlockingProgramTransitionStore& writer,
                                       BlockingProgramTransitionStore& reader) {
    auto publication = start_publication();
    ASSERT_EQ(writer.compare_publish("owner-a", {}, 1, publication), ProgramTransitionPublishResult::Published);
    // One read of the head: its record and journal belong to one committed snapshot, and so does its newest command.
    const auto read_head = [&] {
        const auto head = reader.load_command_publication_head("owner-a", "run-1");
        if (!head || head->run_record.journal_head() != head->journal_record.id ||
            (head->latest_command ? head->latest_command->sequence() : 0) + 1 !=
                head->journal_record.sequence) {
            throw std::runtime_error("command publication read mixed two committed snapshots");
        }
    };
    const auto next_publication = [&](std::uint64_t sequence) {
        return javascript_command_publication(
            publication, javascript_command_entry(sequence, sequence % 2 == 0, (sequence + 1) / 2),
            20 + static_cast<std::int64_t>(sequence));
    };
#if NEOGRAPH_BUILD_THREADS
    std::atomic<bool> done{false};
    std::promise<void> started;
    auto observing = std::async(std::launch::async, [&] {
        started.set_value();
        std::size_t reads = 0;
        do {
            read_head();
            ++reads;
        } while (!done.load());
        return reads;
    });
    started.get_future().wait();
    // Always release the reader, including when a backend throws on a write.
    try {
        for (std::uint64_t sequence = 1; sequence <= 32; ++sequence) {
            auto next = next_publication(sequence);
            if (writer.compare_publish("owner-a", publication.journal_record.id, 1, next) !=
                ProgramTransitionPublishResult::Published) {
                throw std::runtime_error("command publication writer failed");
            }
            publication = std::move(next);
        }
    } catch (...) {
        done.store(true);
        observing.wait();
        throw;
    }
    done.store(true);
    EXPECT_GT(observing.get(), 0U);
#else
    // A build without threads has no reader running beside the writer: the reader takes its turn after every write,
    // which is the interleaving one thread has.
    read_head();
    std::size_t reads = 1;
    for (std::uint64_t sequence = 1; sequence <= 32; ++sequence) {
        auto next = next_publication(sequence);
        if (writer.compare_publish("owner-a", publication.journal_record.id, 1, next) !=
            ProgramTransitionPublishResult::Published) {
            throw std::runtime_error("command publication writer failed");
        }
        publication = std::move(next);
        read_head();
        ++reads;
    }
    EXPECT_GT(reads, 0U);
#endif
}

// An existing user wrapper need not implement the new virtual read.
class LegacyCommandHeadStore final : public SyncProgramTransitionStore {
public:
    NG_FORWARD_RELATION_SYNC(backend)
    InMemoryProgramTransitionStore backend;
    mutable std::function<void()> after_command_read;
    std::optional<ProgramRunRecord> load_sync(std::string_view owner, std::string_view run) const override {
        return backend.load_sync(owner, run);
    }
    std::optional<ProgramJournalRecord> latest_sync(std::string_view owner, std::string_view run) const override {
        return backend.latest_sync(owner, run);
    }
    std::vector<ProgramEvent> load_events_sync(std::string_view owner, std::string_view run, std::uint64_t after) const override {
        return backend.load_events_sync(owner, run, after);
    }
    std::vector<ProgramEffectOutboxEntry> load_effects_sync(std::string_view owner, std::string_view run, std::uint64_t after) const override {
        return backend.load_effects_sync(owner, run, after);
    }
    std::vector<ProgramJavaScriptCommandJournalEntry> load_javascript_commands_sync(
        std::string_view owner, std::string_view run, std::uint64_t after) const override {
        auto values = backend.load_javascript_commands_sync(owner, run, after);
        if (auto callback = std::exchange(after_command_read, {})) callback();
        return values;
    }
    ProgramTransitionPublishResult compare_publish_sync(std::string_view owner, std::string_view previous,
                                                  std::uint64_t expected_fence,
                                                  ProgramTransitionPublication publication) override {
        return backend.compare_publish_sync(owner, previous, expected_fence, std::move(publication));
    }
    ProgramTransitionPublishResult compare_publish_takeover_sync(std::string_view owner,
                                                                 std::string_view run_id,
                                                                 std::string_view previous,
                                                                 std::uint64_t expected_fence) override {
        return backend.compare_publish_takeover_sync(owner, run_id, previous, expected_fence);
    }
    ProgramTransitionPublishResult compare_publish_takeover_execution_sync(std::string_view owner,
                                                                           std::string_view run_id,
                                                                           std::string_view previous,
                                                                           std::uint64_t expected_fence,
                                                                           ProgramExecutionLease expected_lease) override {
        return backend.compare_publish_takeover_execution_sync(owner, run_id, previous, expected_fence,
                                                               std::move(expected_lease));
    }
    void verify_stored_history_sync(std::string_view owner, std::string_view run) const override {
        backend.verify_stored_history_sync(owner, run);
    }
};
void exercise_javascript_command_reservation_settlement(BlockingProgramTransitionStore& store) {
    const auto start = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);

    auto available                   = budget();
    available.wall_time_ms           = 800;
    available.max_program_operations = 0;
    RunBudget reservation;
    reservation.wall_time_ms = 200;
    const auto pending = javascript_command_publication(start, javascript_command_entry(1, false),
                                                        20, available, reservation);
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, pending),
              ProgramTransitionPublishResult::Published);

    const auto terminal = json{{"status", "completed"},
                               {"usage", json{{"wall_time_ms", 50U},
                                              {"model_tokens", 0U},
                                              {"monetary_microunits", 0U},
                                              {"program_operations", 1U},
                                              {"core_steps", 0U},
                                              {"peak_concurrency", 0U}}}};
    const auto completed_entry =
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            2, digest('2'), 1,
            JavaScriptCommand::call_core("journal:store", "main", json{{"input", 1}}), digest('8'),
            terminal});

    auto over_refund                   = budget();
    over_refund.wall_time_ms           = 951;
    over_refund.max_program_operations = 0;
    const auto invalid =
        javascript_command_publication(pending, completed_entry, 30, over_refund, RunBudget{});
    EXPECT_EQ(store.compare_publish("owner-a", pending.journal_record.id, 1, invalid),
              ProgramTransitionPublishResult::Conflict);

    auto settled                   = budget();
    settled.wall_time_ms           = 950;
    settled.max_program_operations = 0;
    const auto completed =
        javascript_command_publication(pending, completed_entry, 30, settled, RunBudget{});
    ASSERT_EQ(store.compare_publish("owner-a", pending.journal_record.id, 1, completed),
              ProgramTransitionPublishResult::Published);
    const auto latest = store.latest("owner-a", "run-1");
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->remaining_budget, settled);
    EXPECT_EQ(latest->inflight_reservation, RunBudget{});
}

ProgramTransitionPublication terminal_publication(const ProgramTransitionPublication& start,
                                                  ProgramTerminalStatus               status,
                                                  ContinuationState                   state,
                                                  std::int64_t                        time = 20,
                                                  bool provider_custody = false,
                                                  json output = json{{"ok", true}}) {
    const auto        cp             = checkpoint();
    const auto        event_sequence = start.run_record.event_sequence() + 1;
    auto              journal        = ProgramJournalRecord::create({start.journal_record.id,
                                                                     "run-1",
                                                                     digest('1'),
                                                                     digest('2'),
                                                                     start.journal_record.sequence + 1,
                                                                     {"root", state, 1},
                                                                     budget(),
                                                                     {},
                                                                     cp,
                                                                     time});
    ProgramResultData outcome;
    outcome.status             = status;
    outcome.run_id             = "run-1";
    outcome.program_version_id = digest('1');
    outcome.bundle_id          = digest('2');
    outcome.attempt            = 1;
    outcome.output             = std::move(output);
    outcome.remaining_budget   = budget();
    outcome.checkpoint         = cp;
    if (provider_custody)
        outcome.provider_budget_authority = neograph::UsageAccumulator::AuthoritySnapshot{};
    if (status == ProgramTerminalStatus::Failed) {
        outcome.failure = ProgramFailure{"P_TEST", "failed", "root", "main", 1, json::object()};
    }
    auto                 result = ProgramResult::create(std::move(outcome));
    ProgramRunRecordData data;
    data.owner_scope         = "owner-a";
    data.run_id              = "run-1";
    data.program_version_id  = digest('1');
    data.bundle_id           = digest('2');
    data.binding_fingerprint = digest('3');
    data.invocation          = start.run_record.invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.exact_checkpoint    = cp;
    data.terminal_result     = result;
    data.journal_head        = journal.id;
    data.event_sequence      = event_sequence;
    data.created_at_ms       = 10;
    data.updated_at_ms       = time;
    return {ProgramRunRecord::create(std::move(data)),
            journal,
            {event(event_sequence, ProgramEventKind::Terminal, ProgramTerminalEvent{status}, time)},
            {}};
}


/** The parent's next ordinary publication after `start` (a later journal record, no relation part). */
ProgramTransitionPublication next_parent_publication(const ProgramTransitionPublication& start,
                                                     std::int64_t                        time = 20) {
    auto journal             = ProgramJournalRecord::create({start.journal_record.id,
                                                             "run-1",
                                                             digest('1'),
                                                             digest('2'),
                                                             start.journal_record.sequence + 1,
                                                             {"root", ContinuationState::Running, 1},
                                                             budget(),
                                                             {},
                                                             std::nullopt,
                                                             time});
    auto data                = ProgramRunRecordData{};
    data.owner_scope         = "owner-a";
    data.run_id              = "run-1";
    data.program_version_id  = digest('1');
    data.bundle_id           = digest('2');
    data.binding_fingerprint = digest('3');
    data.invocation          = start.run_record.invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.journal_head        = journal.id;
    data.event_sequence      = start.run_record.event_sequence();
    data.effect_sequence     = start.run_record.effect_sequence();
    data.created_at_ms       = start.run_record.created_at_ms();
    data.updated_at_ms       = time;
    return {ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
}

ProgramPendingEffect pending_effect(std::string effect_id = "effect-one") {
    ProgramPendingEffectData data;
    data.operation_id         = "root";
    data.call_id              = "effect-call";
    data.effect_id            = std::move(effect_id);
    data.result_schema        = {{"type", "object"}, {"additionalProperties", true}};
    data.payload              = {{"kind", "publish"}};
    data.expires_at_unix_ms   = 5000;
    data.effect_mode          = EffectMode::Brokered;
    data.idempotency          = ProgramEffectIdempotency::NonIdempotent;
    data.core_node            = "main";
    data.core_interrupt_value = {{"value", "effect"}};
    return ProgramPendingEffect(std::move(data));
}

ProgramTransitionPublication interrupted_effect_publication(
    const ProgramTransitionPublication& start, std::optional<RunBudget> remaining = std::nullopt) {
    const auto        kept    = remaining ? *remaining : budget();
    auto              pending = pending_effect();
    const auto        cp      = checkpoint();
    auto              journal = ProgramJournalRecord::create({start.journal_record.id,
                                                              "run-1",
                                                              digest('1'),
                                                              digest('2'),
                                                              2,
                                                              {"root", ContinuationState::Interrupted, 1},
                                                              kept,
                                                              {},
                                                              cp,
                                                              20});
    ProgramResultData result_data;
    result_data.status             = ProgramTerminalStatus::Interrupted;
    result_data.run_id             = "run-1";
    result_data.program_version_id = digest('1');
    result_data.bundle_id          = digest('2');
    result_data.attempt            = 1;
    result_data.output             = json::object();
    result_data.remaining_budget   = kept;
    result_data.checkpoint         = cp;
    result_data.interrupt =
        ProgramInterrupt{"main", pending.core_interrupt_value(), std::nullopt, pending};

    ProgramRunRecordData data;
    data.owner_scope         = "owner-a";
    data.run_id              = "run-1";
    data.program_version_id  = digest('1');
    data.bundle_id           = digest('2');
    data.binding_fingerprint = digest('3');
    data.invocation          = start.run_record.invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.exact_checkpoint    = cp;
    data.pending_effect      = pending;
    data.terminal_result     = ProgramResult::create(std::move(result_data));
    data.journal_head        = journal.id;
    data.event_sequence      = 2;
    data.effect_sequence     = 1;
    data.created_at_ms       = start.run_record.created_at_ms();
    data.updated_at_ms       = 20;
    return {ProgramRunRecord::create(std::move(data)),
            journal,
            {event(2, ProgramEventKind::Terminal,
                   ProgramTerminalEvent{ProgramTerminalStatus::Interrupted})},
            {{1, std::move(pending)}}};
}
ProgramTransitionPublication resumed_effect_publication(
    const ProgramTransitionPublication& interrupted) {
    const auto old_run = interrupted.run_record;
    const auto pending = *old_run.pending_effect();
    const auto consumed =
        pending.submit(pending.call_id(), pending.effect_id(), json{{"result", "recorded"}}, 30)
            .value;
    const auto           cp      = checkpoint();
    auto                 journal = ProgramJournalRecord::create({interrupted.journal_record.id,
                                                                 "run-1",
                                                                 digest('1'),
                                                                 digest('2'),
                                                                 3,
                                                                 {"root", ContinuationState::Running, 2},
                                                                 budget(),
                                                                 {},
                                                                 cp,
                                                                 30});
    ProgramRunRecordData data;
    data.owner_scope         = old_run.owner_scope();
    data.run_id              = old_run.run_id();
    data.program_version_id  = old_run.program_version_id();
    data.bundle_id           = old_run.bundle_id();
    data.binding_fingerprint = old_run.binding_fingerprint();
    data.invocation          = old_run.invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.exact_checkpoint    = cp;
    data.pending_effect      = consumed;
    data.journal_head        = journal.id;
    data.event_sequence      = 3;
    data.effect_sequence     = 1;
    data.created_at_ms       = old_run.created_at_ms();
    data.updated_at_ms       = 30;
    return {ProgramRunRecord::create(std::move(data)),
            std::move(journal),
            {event(3, ProgramEventKind::Started, ProgramStartedEvent{budget()}, 30, 2)},
            {}};
}
ForkCompatibilityReceipt legacy_fork_receipt() {
    json stored{{"format", "neograph-program-fork-compatibility"},
                {"id", "sha256:8d44faba019e258d1f64257069c3acded03428562409999265cc12ae1e067245"},
                {"owner_scope", "owner-a"},
                {"source_checkpoint_id", "checkpoint-1"},
                {"source_program_version_id", digest('1')},
                {"source_run_id", "run-1"},
                {"status", "compatible"},
                {"storage_schema_version", 1},
                {"target_program_version_id", digest('1')},
                {"witnesses", json::array()}};
    return ForkCompatibilityReceipt::parse(stored.dump());
}

void attach_fork_receipt(ProgramTransitionPublication& publication,
                         std::optional<std::string>    pending_id   = std::string("effect-call"),
                         json                          resume_value = json{{"result", "recorded"}},
                         bool                          retain_target_pending = true,
                         bool                          legacy_receipt        = false) {
    const auto           run = publication.run_record;
    ProgramRunRecordData data;
    data.owner_scope                      = run.owner_scope();
    data.run_id                           = run.run_id();
    data.program_version_id               = run.program_version_id();
    data.bundle_id                        = run.bundle_id();
    data.binding_fingerprint              = run.binding_fingerprint();
    data.invocation                       = run.invocation();
    data.continuation                     = run.continuation();
    data.remaining_budget                 = run.remaining_budget();
    data.exact_checkpoint                 = run.exact_checkpoint();
    data.exact_checkpoint_content_id      = run.exact_checkpoint_content_id();
    data.pending_input                    = run.pending_input();
    data.pending_effect                   = run.pending_effect();
    if (retain_target_pending) {
        const auto pending = pending_effect();
        const auto applied = pending.submit(pending.call_id(), pending.effect_id(),
                                            json{{"result", "recorded"}}, 30);
        if (applied.disposition != ProgramPendingDisposition::Applied) {
            throw std::logic_error("Test fork pending effect could not be consumed");
        }
        data.pending_effect = applied.value;
    }
    data.terminal_result                  = run.terminal_result();
    auto receipt                          = legacy_receipt
                                                ? legacy_fork_receipt()
                                                : ForkCompatibilityReceipt(
                             ForkCompatibilityReceiptData{"owner-a",
                                                          "run-1",
                                                          digest('1'),
                                                          "checkpoint-1",
                                                          digest('1'),
                                                          ForkCompatibilityStatus::Compatible,
                                                                                   {}})
                             .with_initial_resume_binding(std::move(pending_id), resume_value);
    data.fork_receipt                     = std::move(receipt);
    data.journal_head                     = run.journal_head();
    data.recorded_binding_set_fingerprint = run.recorded_binding_set_fingerprint();
    data.event_sequence                   = run.event_sequence();
    data.effect_sequence                  = run.effect_sequence();
    data.created_at_ms                    = run.created_at_ms();
    data.updated_at_ms                    = run.updated_at_ms();
    publication.run_record                = ProgramRunRecord::create(std::move(data));
}
json publication_reference_body(const ProgramTransitionPublication& publication) {
    json events = json::array();
    for (const auto& event : publication.events) {
        events.push_back(detail::parse_json_strict(event.serialize_canonical()));
    }

    json effects = json::array();
    for (const auto& effect : publication.effects) {
        effects.push_back(detail::parse_json_strict(effect.serialize_canonical()));
    }

    return {{"format", "neograph-program-transition-publication"},
             {"storage_schema_version", 5},
            {"run_record", detail::parse_json_strict(publication.run_record.serialize_canonical())},
            {"journal_record",
             detail::parse_json_strict(publication.journal_record.serialize_canonical())},
            {"events", std::move(events)},
            {"effects", std::move(effects)},
              {"commands", json::array()},
              {"context_publication", nullptr},
              {"hook_outbox_entries", json::array()},
            {"migration_plan",
             publication.migration_plan
                 ? detail::parse_json_strict(publication.migration_plan->serialize_canonical())
                 : json(nullptr)}};
}
class CommandReadUnsupportedStore final : public SyncProgramTransitionStore {
public:
    // The store holds nothing: no relation rows, and every relation write is refused.
    std::optional<ProgramChildRelationHead> load_child_relation_head_sync(std::string_view,
                                                                          std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramChildRelation> load_child_relation_sync(std::string_view, std::string_view,
                                                                  std::string_view) const override {
        return std::nullopt;
    }
    std::vector<ProgramChildRelation> load_child_relations_sync(std::string_view, std::string_view,
                                                                 bool) const override {
        return {};
    }
    ProgramChildRelationOutcome insert_child_relation_sync(std::string_view, std::string_view, std::uint64_t,
                                                           ProgramChildRecord) override {
        return {};
    }
    ProgramChildRelationOutcome update_child_relation_sync(std::string_view, std::string_view, std::uint64_t,
                                                           std::optional<std::uint64_t>,
                                                           ProgramChildRecord) override {
        return {};
    }
    std::optional<ProgramRunRecord> load_sync(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramJournalRecord> latest_sync(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::vector<ProgramEvent> load_events_sync(std::string_view,
                                          std::string_view,
                                          std::uint64_t) const override {
        return {};
    }
    std::vector<ProgramEffectOutboxEntry> load_effects_sync(std::string_view,
                                                       std::string_view,
                                                       std::uint64_t) const override {
        return {};
    }
    ProgramTransitionPublishResult compare_publish_sync(std::string_view,
                                                   std::string_view,
                                                   std::uint64_t,
                                                   ProgramTransitionPublication) override {
        return ProgramTransitionPublishResult::Conflict;
    }
    ProgramTransitionPublishResult compare_publish_takeover_sync(std::string_view,
                                                                 std::string_view,
                                                                 std::string_view,
                                                                 std::uint64_t) override {
        return ProgramTransitionPublishResult::Conflict;
    }
};

#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
class TestSqliteDatabase final {
public:
    explicit TestSqliteDatabase(const std::string& path) {
        if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                            nullptr) != SQLITE_OK) {
            const std::string error = db_ ? sqlite3_errmsg(db_) : "SQLite unavailable";
            if (db_) sqlite3_close_v2(db_);
            db_ = nullptr;
            throw std::runtime_error("test SQLite open: " + error);
        }
        detail::SqliteStoreShadowAccess::register_writer_generation(db_);
    }

    TestSqliteDatabase(const TestSqliteDatabase&)            = delete;
    TestSqliteDatabase& operator=(const TestSqliteDatabase&) = delete;

    ~TestSqliteDatabase() {
        if (db_) sqlite3_close_v2(db_);
    }

    void execute(std::string_view sql) {
        char* error = nullptr;
        if (sqlite3_exec(db_, sql.data(), nullptr, nullptr, &error) != SQLITE_OK) {
            const std::string message = error ? error : sqlite3_errmsg(db_);
            sqlite3_free(error);
            throw std::runtime_error("test SQLite execute: " + message);
        }
    }

    std::int64_t scalar(std::string_view sql) {
        sqlite3_stmt* statement = nullptr;
        if (sqlite3_prepare_v2(db_, sql.data(), static_cast<int>(sql.size()), &statement,
                               nullptr) != SQLITE_OK)
            throw std::runtime_error("test SQLite prepare: " + std::string(sqlite3_errmsg(db_)));
        const int result = sqlite3_step(statement);
        if (result != SQLITE_ROW) {
            const std::string error = sqlite3_errmsg(db_);
            sqlite3_finalize(statement);
            throw std::runtime_error("test SQLite scalar: " + error);
        }
        const auto value = sqlite3_column_int64(statement, 0);
        sqlite3_finalize(statement);
        return value;
    }

    void insert_legacy(std::string_view owner_scope,
                       std::string_view run_id,
                       std::string_view canonical_bytes,
                       std::string_view last_publication_bytes) {
        sqlite3_stmt*              statement = nullptr;
        constexpr std::string_view sql =
            "INSERT INTO program_transition_runs"
            "(owner_scope, run_id, canonical_bytes, last_publication_bytes) "
            "VALUES(?1, ?2, ?3, ?4)";
        if (sqlite3_prepare_v2(db_, sql.data(), static_cast<int>(sql.size()), &statement,
                               nullptr) != SQLITE_OK)
            throw std::runtime_error("test SQLite prepare: " + std::string(sqlite3_errmsg(db_)));
        const auto bind = [&](int index, std::string_view value, bool blob) {
            const int result =
                blob ? sqlite3_bind_blob(statement, index, value.data(),
                                         static_cast<int>(value.size()), SQLITE_TRANSIENT)
                     : sqlite3_bind_text(statement, index, value.data(),
                                         static_cast<int>(value.size()), SQLITE_TRANSIENT);
            if (result != SQLITE_OK) throw std::runtime_error("test SQLite bind");
        };
        try {
            bind(1, owner_scope, false);
            bind(2, run_id, false);
            bind(3, canonical_bytes, true);
            bind(4, last_publication_bytes, true);
            if (sqlite3_step(statement) != SQLITE_DONE)
                throw std::runtime_error("test SQLite insert: " + std::string(sqlite3_errmsg(db_)));
        } catch (...) {
            sqlite3_finalize(statement);
            throw;
        }
        sqlite3_finalize(statement);
    }

private:
    sqlite3* db_ = nullptr;
};
#endif

void exercise_initial_reservation_is_rejected(BlockingProgramTransitionStore& store) {
    auto reservation                     = RunBudget{};
    reservation.wall_time_ms             = 1;
    auto                         journal = ProgramJournalRecord::create({{},
                                                                         "run-1",
                                                                         digest('1'),
                                                                         digest('2'),
                                                                         1,
                                                                         {"root", ContinuationState::Running, 1},
                                                                         budget(),
                                                                         reservation,
                                                                         std::nullopt,
                                                                         10});
    ProgramTransitionPublication publication{
        start_run(journal),
        journal,
        {event(1, ProgramEventKind::Started, ProgramStartedEvent{budget()})},
        {}};
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, std::move(publication)),
              ProgramTransitionPublishResult::Conflict);
}
void exercise_commandless_running_checkpoint_requires_host_evidence(
    BlockingProgramTransitionStore& store) {
    auto initial = start_publication();
    attach_initial_lineage(initial);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, initial),
              ProgramTransitionPublishResult::Published);
    const auto lineage = store.load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(lineage);

    const auto installed_checkpoint = checkpoint();
    auto journal = ProgramJournalRecord::create({
        initial.journal_record.id, "run-1", digest('1'), digest('2'), 2,
        {"root", ContinuationState::Running, 1}, budget(), {},
        installed_checkpoint, 20});
    auto data = copy_run_record_data(initial.run_record);
    data.exact_checkpoint = installed_checkpoint;
    data.exact_checkpoint_content_id = digest('7');
    data.journal_head = journal.id;
    data.event_sequence = 2;
    data.updated_at_ms = 20;
    ProgramTransitionPublication update{
        ProgramRunRecord::create(std::move(data)), std::move(journal),
        {event(2, ProgramEventKind::CheckpointPublished,
               ProgramCheckpointEvent{installed_checkpoint}, 20)}, {}};
    attach_same_generation_lineage(update, *lineage);

    EXPECT_EQ(store.compare_publish("owner-a", initial.journal_record.id, 1,
                                    std::move(update)),
              ProgramTransitionPublishResult::Conflict);
}
void exercise_cross_thread_call_core_settlement(BlockingProgramTransitionStore& store,
                                                bool                    exact_command_coordinate) {
    const auto start = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);

    auto available                   = budget();
    available.wall_time_ms           = 800;
    available.max_program_operations = 0;
    RunBudget reservation;
    reservation.wall_time_ms = 200;
    const auto pending = javascript_command_publication(start, javascript_command_entry(1, false),
                                                        20, available, reservation);
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, pending),
              ProgramTransitionPublishResult::Published);

    auto unrelated_checkpoint = checkpoint();
    if (exact_command_coordinate) {
        std::string identity = "run-1";
        identity.push_back('\0');
        identity.append("root.javascript.1");
        identity.push_back('\0');
        identity.append(digest('4'));
        unrelated_checkpoint.core_thread_id =
            detail::sha256_identity("program-core-thread/v1", identity);
    } else {
        unrelated_checkpoint.core_thread_id = "sibling-command-thread";
    }
    unrelated_checkpoint.checkpoint_id = "checkpoint-2";
    auto settled                       = available;
    settled.wall_time_ms               = 950;
    const ProgramUsage usage{50, 0, 0, 0, 0, 0};
    auto               journal = ProgramJournalRecord::create({pending.journal_record.id,
                                                               "run-1",
                                                               digest('1'),
                                                               digest('2'),
                                                               3,
                                                               {"root", ContinuationState::Interrupted, 1},
                                                               settled,
                                                               {},
                                                               unrelated_checkpoint,
                                                               30});

    ProgramPendingInputData pending_data;
    pending_data.operation_id         = "root.javascript.1";
    pending_data.call_id              = "call-1";
    pending_data.kind                 = ProgramPendingInputKind::Input;
    pending_data.result_schema        = json::object();
    pending_data.payload              = json::object();
    pending_data.core_node            = "main";
    pending_data.core_interrupt_value = json::object();
    auto pending_input                = ProgramPendingInput(std::move(pending_data));

    ProgramResultData result_data;
    result_data.status             = ProgramTerminalStatus::Interrupted;
    result_data.run_id             = "run-1";
    result_data.program_version_id = digest('1');
    result_data.bundle_id          = digest('2');
    result_data.attempt            = 1;
    result_data.usage              = usage;
    result_data.remaining_budget   = settled;
    result_data.checkpoint         = unrelated_checkpoint;
    result_data.interrupt = ProgramInterrupt{"main", json::object(), pending_input, std::nullopt};
    auto result           = ProgramResult::create(std::move(result_data));

    const auto           old_run = pending.run_record;
    ProgramRunRecordData data;
    data.owner_scope         = old_run.owner_scope();
    data.run_id              = old_run.run_id();
    data.program_version_id  = old_run.program_version_id();
    data.bundle_id           = old_run.bundle_id();
    data.binding_fingerprint = old_run.binding_fingerprint();
    data.invocation          = old_run.invocation();
    data.child_depth         = old_run.child_depth();
    data.continuation        = journal.continuation;
    data.remaining_budget    = settled;
    data.exact_checkpoint    = unrelated_checkpoint;
    data.pending_input       = pending_input;
    data.terminal_result     = result;
    data.journal_head        = journal.id;
    data.event_sequence      = 3;
    data.effect_sequence     = old_run.effect_sequence();
    data.created_at_ms       = old_run.created_at_ms();
    data.updated_at_ms       = 30;
    ProgramTransitionPublication invalid{
        ProgramRunRecord::create(std::move(data)),
        std::move(journal),
        {event(2, ProgramEventKind::CheckpointPublished,
               ProgramCheckpointEvent{unrelated_checkpoint}, 30),
         event(3, ProgramEventKind::Terminal,
               ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 30)},
        {}};
    EXPECT_EQ(store.compare_publish("owner-a", pending.journal_record.id, 1, std::move(invalid)),
              exact_command_coordinate ? ProgramTransitionPublishResult::Published
                                       : ProgramTransitionPublishResult::Conflict);
}

void exercise_interrupted_call_core_release_after_earlier_command(
    BlockingProgramTransitionStore& store) {
    const auto              granted            = budget();
    constexpr std::uint64_t reservation_wall   = 200;
    constexpr std::uint64_t c1_usage_wall      = 150U;
    constexpr std::uint64_t c2_usage_wall      = 50U;
    const std::uint64_t     whole_wall         = granted.wall_time_ms - c1_usage_wall;
    const std::uint64_t     attempt_usage_wall = c1_usage_wall + c2_usage_wall;
    const auto              make_event         = [](const std::string&  run_id,
                                                    std::uint64_t       sequence,
                                                    ProgramEventKind    kind,
                                                    ProgramEventPayload payload,
                                                    std::int64_t        time) {
        ProgramEvent value;
        value.sequence           = sequence;
        value.timestamp_ms       = time;
        value.run_id             = run_id;
        value.program_version_id = digest('1');
        value.bundle_id          = digest('2');
        value.operation_id       = "root";
        value.core_generation_id = digest('4');
        value.core_run_id        = program_root_core_thread_id(value.run_id, digest('4'));
        value.trace_id           = "trace-" + value.run_id;
        value.kind               = kind;
        value.payload            = std::move(payload);
        value.attempt            = 1;
        return ProgramEvent::create(std::move(value));
    };
    const auto run_case = [&](std::string run_id, std::uint64_t released_wall) {
        SCOPED_TRACE(run_id);
        const auto start =
            start_publication_for(run_id, digest('1'), digest('2'), granted, 10);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
                  ProgramTransitionPublishResult::Published);

        auto c1_available                   = granted;
        c1_available.wall_time_ms           = granted.wall_time_ms - reservation_wall;
        c1_available.max_program_operations = granted.max_program_operations - 1;
        RunBudget reservation;
        reservation.wall_time_ms = reservation_wall;
        const auto c1_pending    = javascript_command_publication(
            start, javascript_command_entry(1, false, 1), 20, c1_available, reservation);
        ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, c1_pending),
                  ProgramTransitionPublishResult::Published);

        const auto terminal = json{{"status", "completed"},
                                   {"usage", json{{"wall_time_ms", c1_usage_wall},
                                                  {"model_tokens", 0U},
                                                  {"monetary_microunits", 0U},
                                                  {"program_operations", 1U},
                                                  {"core_steps", 0U},
                                                  {"peak_concurrency", 0U}}}};
        const auto completed_entry =
            ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
                2, digest('2'), 1,
                JavaScriptCommand::call_core("journal:store", "main", json{{"input", 1}}),
                digest('8'), terminal});
        auto c1_settled                   = granted;
        c1_settled.wall_time_ms           = whole_wall;
        c1_settled.max_program_operations = c1_available.max_program_operations;
        const auto c1_completed           = javascript_command_publication(
            c1_pending, completed_entry, 24, c1_settled, RunBudget{});
        ASSERT_EQ(store.compare_publish("owner-a", c1_pending.journal_record.id, 1, c1_completed),
                  ProgramTransitionPublishResult::Published);

        auto c2_available                   = granted;
        c2_available.wall_time_ms           = whole_wall - reservation_wall;
        c2_available.max_program_operations = c1_settled.max_program_operations;
        const auto c2_pending               = javascript_command_publication(
            c1_completed, javascript_command_entry(3, false, 2), 26, c2_available, reservation);
        ASSERT_EQ(
            store.compare_publish("owner-a", c1_completed.journal_record.id, 1, c2_pending),
            ProgramTransitionPublishResult::Published);

        auto        release_checkpoint = checkpoint();
        std::string identity           = run_id;
        identity.push_back('\0');
        identity.append("root.javascript.2");
        identity.push_back('\0');
        identity.append(digest('4'));
        release_checkpoint.core_thread_id =
            detail::sha256_identity("program-core-thread/v1", identity);
        release_checkpoint.checkpoint_id = "checkpoint-2";

        auto released                   = granted;
        released.wall_time_ms           = released_wall;
        released.max_program_operations = c2_available.max_program_operations;
        const ProgramUsage usage{attempt_usage_wall, 0, 0, 0, 0, 0};
        auto               journal = ProgramJournalRecord::create(
            {c2_pending.journal_record.id,
             run_id,
             digest('1'),
             digest('2'),
             c2_pending.journal_record.sequence + 1,
             {"root", ContinuationState::Interrupted, 1},
             released,
             {},
             release_checkpoint,
             30});

        ProgramPendingInputData pending_data;
        pending_data.operation_id         = "root.javascript.2";
        pending_data.call_id              = "call-1";
        pending_data.kind                 = ProgramPendingInputKind::Input;
        pending_data.result_schema        = json::object();
        pending_data.payload              = json::object();
        pending_data.core_node            = "main";
        pending_data.core_interrupt_value = json::object();
        auto pending_input                = ProgramPendingInput(std::move(pending_data));

        ProgramResultData result_data;
        result_data.status             = ProgramTerminalStatus::Interrupted;
        result_data.run_id             = run_id;
        result_data.program_version_id = digest('1');
        result_data.bundle_id          = digest('2');
        result_data.attempt            = 1;
        result_data.usage              = usage;
        result_data.remaining_budget   = released;
        result_data.checkpoint         = release_checkpoint;
        result_data.interrupt =
            ProgramInterrupt{"main", json::object(), pending_input, std::nullopt};
        auto result = ProgramResult::create(std::move(result_data));

        const auto           old_run = c2_pending.run_record;
        ProgramRunRecordData data;
        data.owner_scope         = old_run.owner_scope();
        data.run_id              = old_run.run_id();
        data.program_version_id  = old_run.program_version_id();
        data.bundle_id           = old_run.bundle_id();
        data.binding_fingerprint = old_run.binding_fingerprint();
        data.invocation          = old_run.invocation();
        data.child_depth         = old_run.child_depth();
        data.continuation        = journal.continuation;
        data.remaining_budget    = released;
        data.exact_checkpoint    = release_checkpoint;
        data.pending_input       = pending_input;
        data.terminal_result     = result;
        data.journal_head        = journal.id;
        data.event_sequence      = old_run.event_sequence() + 2;
        data.effect_sequence     = old_run.effect_sequence();
        data.created_at_ms       = old_run.created_at_ms();
        data.updated_at_ms       = 30;
        ProgramTransitionPublication release{
            ProgramRunRecord::create(std::move(data)),
            std::move(journal),
            {make_event(run_id, 2, ProgramEventKind::CheckpointPublished,
                        ProgramCheckpointEvent{release_checkpoint}, 30),
             make_event(run_id, 3, ProgramEventKind::Terminal,
                        ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 30)},
            {}};
        EXPECT_EQ(
            store.compare_publish("owner-a", c2_pending.journal_record.id, 1, std::move(release)),
            ProgramTransitionPublishResult::Published);
        const auto latest = store.latest("owner-a", run_id);
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->remaining_budget, released);
        EXPECT_EQ(latest->inflight_reservation, RunBudget{});
    };

    run_case("run-1", whole_wall - c2_usage_wall);
    run_case("run-2", (whole_wall - attempt_usage_wall) + c2_usage_wall);
}

void exercise_interrupted_call_core_release_with_retry_ceiling(
    BlockingProgramTransitionStore& store) {
    constexpr std::uint64_t granted_ceiling  = 5;
    constexpr std::uint64_t retries_used     = 2;
    constexpr std::uint64_t reservation_wall = 200;
    constexpr std::uint64_t call_usage_wall  = 50;
    const std::uint64_t     lowered_ceiling  = granted_ceiling - retries_used;
    const auto              make_event       = [](const std::string&  run_id,
                                                  std::uint64_t       sequence,
                                                  ProgramEventKind    kind,
                                                  ProgramEventPayload payload,
                                                  std::int64_t        time) {
        ProgramEvent value;
        value.sequence           = sequence;
        value.timestamp_ms       = time;
        value.run_id             = run_id;
        value.program_version_id = digest('1');
        value.bundle_id          = digest('2');
        value.operation_id       = "root";
        value.core_generation_id = digest('4');
        value.core_run_id        = program_root_core_thread_id(value.run_id, digest('4'));
        value.trace_id           = "trace-" + value.run_id;
        value.kind               = kind;
        value.payload            = std::move(payload);
        value.attempt            = 1;
        return ProgramEvent::create(std::move(value));
    };
    const auto run_case = [&](std::string run_id, std::uint64_t released_ceiling) {
        SCOPED_TRACE(run_id);
        auto granted             = budget();
        granted.max_node_retries = granted_ceiling;
        const auto start =
            start_publication_for(run_id, digest('1'), digest('2'), granted, 10);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
                  ProgramTransitionPublishResult::Published);

        auto available                   = granted;
        available.wall_time_ms           = granted.wall_time_ms - reservation_wall;
        available.max_program_operations = granted.max_program_operations - 1;
        RunBudget reservation;
        reservation.wall_time_ms = reservation_wall;
        const auto pending       = javascript_command_publication(
            start, javascript_command_entry(1, false, 1), 20, available, reservation);
        ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, pending),
                  ProgramTransitionPublishResult::Published);

        auto        release_checkpoint = checkpoint();
        std::string identity           = run_id;
        identity.push_back('\0');
        identity.append("root.javascript.1");
        identity.push_back('\0');
        identity.append(digest('4'));
        release_checkpoint.core_thread_id =
            detail::sha256_identity("program-core-thread/v1", identity);
        release_checkpoint.checkpoint_id = "checkpoint-2";

        auto released                   = budget();
        released.wall_time_ms           = granted.wall_time_ms - call_usage_wall;
        released.max_program_operations = available.max_program_operations;
        released.max_node_retries       = released_ceiling;
        ProgramUsage usage{call_usage_wall, 0, 0, 0, 0, 0};
        usage.node_retries = retries_used;
        auto journal       = ProgramJournalRecord::create(
            {pending.journal_record.id,
             run_id,
             digest('1'),
             digest('2'),
             pending.journal_record.sequence + 1,
             {"root", ContinuationState::Interrupted, 1},
             released,
             {},
             release_checkpoint,
             30});

        ProgramPendingInputData pending_data;
        pending_data.operation_id         = "root.javascript.1";
        pending_data.call_id              = "call-1";
        pending_data.kind                 = ProgramPendingInputKind::Input;
        pending_data.result_schema        = json::object();
        pending_data.payload              = json::object();
        pending_data.core_node            = "main";
        pending_data.core_interrupt_value = json::object();
        auto pending_input                = ProgramPendingInput(std::move(pending_data));

        ProgramResultData result_data;
        result_data.status             = ProgramTerminalStatus::Interrupted;
        result_data.run_id             = run_id;
        result_data.program_version_id = digest('1');
        result_data.bundle_id          = digest('2');
        result_data.attempt            = 1;
        result_data.usage              = usage;
        result_data.remaining_budget   = released;
        result_data.checkpoint         = release_checkpoint;
        result_data.interrupt =
            ProgramInterrupt{"main", json::object(), pending_input, std::nullopt};
        auto result = ProgramResult::create(std::move(result_data));

        const auto           old_run = pending.run_record;
        ProgramRunRecordData data;
        data.owner_scope         = old_run.owner_scope();
        data.run_id              = old_run.run_id();
        data.program_version_id  = old_run.program_version_id();
        data.bundle_id           = old_run.bundle_id();
        data.binding_fingerprint = old_run.binding_fingerprint();
        data.invocation          = old_run.invocation();
        data.child_depth         = old_run.child_depth();
        data.continuation        = journal.continuation;
        data.remaining_budget    = released;
        data.exact_checkpoint    = release_checkpoint;
        data.pending_input       = pending_input;
        data.terminal_result     = result;
        data.journal_head        = journal.id;
        data.event_sequence      = old_run.event_sequence() + 2;
        data.effect_sequence     = old_run.effect_sequence();
        data.created_at_ms       = old_run.created_at_ms();
        data.updated_at_ms       = 30;
        ProgramTransitionPublication release{
            ProgramRunRecord::create(std::move(data)),
            std::move(journal),
            {make_event(run_id, 2, ProgramEventKind::CheckpointPublished,
                        ProgramCheckpointEvent{release_checkpoint}, 30),
             make_event(run_id, 3, ProgramEventKind::Terminal,
                        ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 30)},
            {}};
        EXPECT_EQ(
            store.compare_publish("owner-a", pending.journal_record.id, 1, std::move(release)),
            ProgramTransitionPublishResult::Published);
        const auto latest = store.latest("owner-a", run_id);
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->remaining_budget, released);
        EXPECT_EQ(latest->inflight_reservation, RunBudget{});
    };

    run_case("run-1", lowered_ceiling);
    run_case("run-2", (lowered_ceiling + granted_ceiling) / 2);
}

void exercise_execution_lease_fences_ordinary_publication(
    BlockingProgramTransitionStore& store) {
    auto start = start_publication();
    attach_initial_lineage(start);
    const auto lease = execution_lease(start);
    ASSERT_EQ(store.compare_publish_execution(
                  "owner-a", "", 1, start, std::nullopt, lease),
              ProgramTransitionPublishResult::Published);
    const auto durable_lease = store.load_execution_lease("owner-a", "run-1");
    ASSERT_TRUE(durable_lease);
    EXPECT_EQ(durable_lease->id(), lease.id());

    auto terminal = terminal_publication(
        start, ProgramTerminalStatus::Completed, ContinuationState::Completed);
    attach_same_generation_lineage(terminal, *start.run_lineage);
    EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.load("owner-a", "run-1")->id(), start.run_record.id());

    const auto wrong_lease = execution_lease(start, digest('7'));
    EXPECT_EQ(store.compare_publish_execution(
                  "owner-a", start.journal_record.id, 1, terminal, wrong_lease,
                  std::nullopt),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.compare_publish_execution(
                  "owner-a", start.journal_record.id, 1, terminal, lease,
                  std::nullopt),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(store.load_execution_lease("owner-a", "run-1"));
}
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
void set_pg_test_writer_generation(PGconn* connection) {
    auto* result = PQexec(connection, "SELECT pg_catalog.set_config('neograph.writer_generation', '1', false)");
    const auto status = result ? PQresultStatus(result) : PGRES_FATAL_ERROR;
    if (status != PGRES_TUPLES_OK && status != PGRES_COMMAND_OK) {
        const auto message =
            result ? std::string(PQresultErrorMessage(result)) : std::string(PQerrorMessage(connection));
        if (result) PQclear(result);
        throw std::runtime_error("PostgreSQL transition test writer_generation setup failed: " + message);
    }
    PQclear(result);
}

void reset_postgres_transition_schema(const char* url) {
    auto* connection = PQconnectdb(url);
    if (!connection || PQstatus(connection) != CONNECTION_OK) {
        const auto message = connection ? std::string(PQerrorMessage(connection))
                                        : std::string("null PostgreSQL connection");
        if (connection) PQfinish(connection);
        throw std::runtime_error("PostgreSQL transition test reset failed: " + message);
    }
    auto* database = PQexec(connection, "SELECT current_database()");
    const bool database_query_succeeded = database &&
        PQresultStatus(database) == PGRES_TUPLES_OK && PQntuples(database) == 1 &&
        PQnfields(database) == 1;
    if (!database_query_succeeded ||
        std::string(PQgetvalue(database, 0, 0)) != "neograph_test") {
        const auto actual = database_query_succeeded
            ? std::string(PQgetvalue(database, 0, 0))
            : std::string("unknown");
        if (database) PQclear(database);
        PQfinish(connection);
        throw std::runtime_error(
            "PostgreSQL transition tests require the disposable neograph_test database; got " +
            actual);
    }
    PQclear(database);
    neograph::program::detail::postgres_v3::drop_v3_tables(connection);
    const char* sql    = R"SQL(
DROP TABLE IF EXISTS neograph_program_child_relations_v1;
DROP TABLE IF EXISTS neograph_program_child_relation_migration_v1;
DROP TABLE IF EXISTS neograph_program_child_relation_heads_v1;
DROP TABLE IF EXISTS neograph_program_execution_leases_v1;
DROP TABLE IF EXISTS neograph_program_graph_migration_capsules_v1;
DROP TABLE IF EXISTS neograph_program_run_lineage_runs_v1;
DROP TABLE IF EXISTS neograph_program_run_lineage_history_v1;
DROP TABLE IF EXISTS neograph_program_run_generation_publications_v1;
DROP TABLE IF EXISTS neograph_program_run_generations_v1;
DROP TABLE IF EXISTS neograph_program_run_lineage_heads_v1;
DROP TABLE IF EXISTS neograph_program_transition_synthesis_log_v1;
DROP TABLE IF EXISTS neograph_program_transition_hook_outbox_log_v1;
DROP TABLE IF EXISTS neograph_program_transition_context_log_v1;
DROP TABLE IF EXISTS neograph_program_transition_javascript_command_log_v2;
DROP TABLE IF EXISTS neograph_program_transition_effect_log_v2;
DROP TABLE IF EXISTS neograph_program_transition_event_log_v2;
DROP TABLE IF EXISTS neograph_program_transition_run_heads_v2;
DROP FUNCTION IF EXISTS neograph_program_v2_v3_stream_guard() CASCADE;
DROP FUNCTION IF EXISTS neograph_program_v2_write_guard() CASCADE;
)SQL";
    auto* result = PQexec(connection, sql);
    const auto status = result ? PQresultStatus(result) : PGRES_FATAL_ERROR;
    if (status != PGRES_COMMAND_OK) {
        const auto message = result ? std::string(PQresultErrorMessage(result))
                                    : std::string(PQerrorMessage(connection));
        if (result) PQclear(result);
        PQfinish(connection);
        throw std::runtime_error("PostgreSQL transition test reset failed: " + message);
    }
    PQclear(result);
    PQfinish(connection);
}
#endif
}  // namespace

// The contract every ProgramTransitionStore meets, run on each backend in
// tests/fixtures/program_store_backends.h. A clause the in-memory stores cannot
// meet is skipped for them with its reason; PostgreSQL cases skip without
// NEOGRAPH_TEST_POSTGRES_URL.
namespace {
using neograph::program::test_support::StoreBackend;
using neograph::program::test_support::StoreCase;
using neograph::program::test_support::StoreDeployment;
using neograph::program::test_support::WriteStage;

class ProgramTransitionStoreConformance : public ::testing::TestWithParam<StoreCase> {
protected:
    void SetUp() override {
        if (const auto reason =
                neograph::program::test_support::backend_unavailable_reason(GetParam().backend))
            GTEST_SKIP() << *reason;
        deployment_.emplace(GetParam().backend, GetParam().form, GetParam().path, GetParam().memory);
        store_ = deployment_->blocking_transition_store();
    }
    void TearDown() override {
        // How many writes the two in-memory stores of a Differential case were compared on, every deployment of the
        // test included.
        if (GetParam().memory == neograph::program::test_support::MemoryStoreKind::Differential)
            neograph::program::test_support::report_differential_writes_compared();
        store_.reset();
        deployment_.reset();
    }

    StoreDeployment& deployment() { return *deployment_; }
    // Another deployment of the case's backend, form and in-memory store kind, on the default PostgreSQL path.
    StoreDeployment fresh_deployment() const {
        return StoreDeployment(GetParam().backend, GetParam().form, neograph::program::test_support::PostgresPath::Default,
                               GetParam().memory);
    }
    // The store the case writes through. A second `deployment().transition_store()` is a
    // second writer on a database backend, and the same store in memory.
    // Called in the form of the case: through a synchronous store's own operations, or through its awaitable ones.
    BlockingProgramTransitionStore& primary_store() { return *store_; }
    std::shared_ptr<BlockingProgramTransitionStore> second_store() {
        return deployment_->blocking_transition_store();
    }
    // Closes the primary store and opens another over the same data, as after a process restart.
    void restart_store() {
        store_.reset();
        store_ = deployment_->blocking_transition_store();
    }

private:
    std::optional<StoreDeployment>                  deployment_;
    std::shared_ptr<BlockingProgramTransitionStore> store_;
};

constexpr const char* NOT_DURABLE =
    "the in-memory store keeps typed values in the process: durability, restart and "
    "stored-byte tamper detection need a durable backend (declared capability, #556)";

INSTANTIATE_TEST_SUITE_P(
    Backends, ProgramTransitionStoreConformance,
    ::testing::ValuesIn(neograph::program::test_support::transition_store_cases()),
    [](const ::testing::TestParamInfo<StoreCase>& info) {
        return neograph::program::test_support::case_name(info.param);
    });
}  // namespace

TEST(ProgramTransitionStoreTest, MissingJavaScriptCommandReadSupportFailsClosed) {
    CommandReadUnsupportedStore    unsupported;
    BlockingProgramTransitionStore store(unsupported);
    EXPECT_THROW((void)store.load_javascript_commands("owner-a", "run-1"), std::runtime_error);
    // The awaitable form refuses too, when it is awaited.
    EXPECT_THROW(
        {
            BlockingProgramTransitionStore awaiting(unsupported, [] {
                BlockingStorePolicy policy;
                policy.await_synchronous_stores = true;
                return policy;
            }());
            (void)awaiting.load_javascript_commands("owner-a", "run-1");
        },
        std::runtime_error);
}

TEST(ProgramTransitionStoreTest, CanonicalValuesRejectTamper) {
    auto publication  = terminal_publication(start_publication(), ProgramTerminalStatus::Completed,
                                             ContinuationState::Completed);
    auto result_bytes = publication.run_record.terminal_result()->serialize_canonical();
    result_bytes.replace(result_bytes.find("completed"), 9, "cancelled");
    EXPECT_THROW((void)ProgramResult::parse(result_bytes), std::invalid_argument);
    auto event_bytes = publication.events.front().serialize_canonical();
    event_bytes.replace(event_bytes.find("run-1"), 5, "run-2");
    EXPECT_THROW((void)ProgramEvent::parse(event_bytes), std::invalid_argument);
    auto run_bytes = publication.run_record.serialize_canonical();
    run_bytes.replace(run_bytes.find("owner-a"), 7, "owner-b");
    EXPECT_THROW((void)ProgramRunRecord::parse(run_bytes), std::invalid_argument);
}

TEST(ProgramTransitionStoreTest, AttemptResumeValueRoundTripsAndLeavesOtherRecordIdsUnchanged) {
    // #377: only a record that carries the value of a resumed attempt uses
    // storage schema 5; every other record keeps its schema and its id.
    const auto start      = start_publication();
    const auto plain      = start.run_record.serialize_canonical();
    const auto has_schema = [](const std::string& bytes, int version) {
        return bytes.find("\"storage_schema_version\":" + std::to_string(version)) !=
               std::string::npos;
    };
    EXPECT_TRUE(has_schema(plain, 3));
    EXPECT_EQ(plain.find("attempt_resume"), std::string::npos);
    EXPECT_EQ(ProgramRunRecord::parse(plain).id(), start.run_record.id());
    EXPECT_FALSE(ProgramRunRecord::parse(plain).attempt_resume());

    auto data             = copy_run_record_data(start.run_record);
    data.exact_checkpoint = checkpoint();
    const auto without    = ProgramRunRecord::create(data);
    data.attempt_resume =
        ProgramAttemptResume{checkpoint().checkpoint_id, json{{"approved", true}}};
    const auto resumed = ProgramRunRecord::create(data);
    const auto bytes   = resumed.serialize_canonical();
    EXPECT_TRUE(has_schema(without.serialize_canonical(), 3));
    EXPECT_TRUE(has_schema(bytes, 5));
    EXPECT_NE(resumed.id(), without.id());
    const auto parsed = ProgramRunRecord::parse(bytes);
    EXPECT_EQ(parsed.id(), resumed.id());
    EXPECT_EQ(parsed.serialize_canonical(), bytes);
    ASSERT_TRUE(parsed.attempt_resume());
    EXPECT_EQ(*parsed.attempt_resume(), *data.attempt_resume);

    // A legacy record cannot carry the value.
    auto legacy = bytes;
    legacy.replace(legacy.find("\"storage_schema_version\":5"), 26,
                   "\"storage_schema_version\":4");
    EXPECT_THROW((void)ProgramRunRecord::parse(legacy), std::invalid_argument);

    // The value binds the running attempt's exact checkpoint.
    auto other_checkpoint = data;
    other_checkpoint.attempt_resume->checkpoint_id = "checkpoint-2";
    EXPECT_THROW((void)ProgramRunRecord::create(other_checkpoint), std::invalid_argument);
    auto no_checkpoint             = data;
    no_checkpoint.exact_checkpoint = std::nullopt;
    EXPECT_THROW((void)ProgramRunRecord::create(no_checkpoint), std::invalid_argument);
}

TEST(ProgramTransitionStoreTest, SettledBranchesRoundTripAndLeaveOtherRecordIdsUnchanged) {
    // #384: only a record that carries the branches a paused plan-level
    // parallel recorded uses storage schema 6; every other record keeps its
    // schema and its id.
    const auto has_schema = [](const std::string& bytes, int version) {
        return bytes.find("\"storage_schema_version\":" + std::to_string(version)) !=
               std::string::npos;
    };
    auto data             = copy_run_record_data(start_publication().run_record);
    data.exact_checkpoint = checkpoint();
    data.attempt_resume   = ProgramAttemptResume{checkpoint().checkpoint_id, json{{"ok", true}}};
    const auto without    = ProgramRunRecord::create(data);
    EXPECT_TRUE(has_schema(without.serialize_canonical(), 5));
    EXPECT_FALSE(without.settled_branches());

    const json branches{{"root.0", json{{"kind", "settled"}, {"returned", false},
                                        {"result", json{{"status", "completed"}}}}}};
    data.settled_branches = branches;
    const auto settled    = ProgramRunRecord::create(data);
    const auto bytes      = settled.serialize_canonical();
    EXPECT_TRUE(has_schema(bytes, 6));
    EXPECT_NE(settled.id(), without.id());
    const auto parsed = ProgramRunRecord::parse(bytes);
    EXPECT_EQ(parsed.id(), settled.id());
    EXPECT_EQ(parsed.serialize_canonical(), bytes);
    ASSERT_TRUE(parsed.settled_branches());
    EXPECT_EQ(*parsed.settled_branches(), branches);

    // A legacy record cannot carry them.
    auto legacy = bytes;
    legacy.replace(legacy.find("\"storage_schema_version\":6"), 26,
                   "\"storage_schema_version\":5");
    EXPECT_THROW((void)ProgramRunRecord::parse(legacy), std::invalid_argument);

    // They belong to an exact checkpoint, and are never empty.
    auto empty             = data;
    empty.settled_branches = json::object();
    EXPECT_THROW((void)ProgramRunRecord::create(empty), std::invalid_argument);
    auto no_checkpoint             = data;
    no_checkpoint.attempt_resume   = std::nullopt;
    no_checkpoint.exact_checkpoint = std::nullopt;
    EXPECT_THROW((void)ProgramRunRecord::create(no_checkpoint), std::invalid_argument);
}

TEST(ProgramTransitionStoreTest, ARunRecordOfVersionFiveOrSixWithoutItsMemberIsRefused) {
    // A record of a version states the member that version exists for: the value of a resumed attempt in version 5,
    // the settled branches in version 6.
    const auto reseal = [](const std::string& bytes, std::string_view member) {
        json body = json::object();
        for (const auto& [key, value] : detail::parse_json_strict(bytes).items()) {
            if (key != "id" && key != member) body[key] = value;
        }
        body["id"] = detail::sha256_identity("program-run-record/v1", detail::canonical_json_bytes(body));
        return detail::canonical_json_bytes(body);
    };
    auto data             = copy_run_record_data(start_publication().run_record);
    data.exact_checkpoint = checkpoint();
    data.attempt_resume   = ProgramAttemptResume{checkpoint().checkpoint_id, json{{"ok", true}}};
    const auto resumed    = ProgramRunRecord::create(data).serialize_canonical();
    EXPECT_NO_THROW((void)ProgramRunRecord::parse(resumed));
    EXPECT_THROW((void)ProgramRunRecord::parse(reseal(resumed, "attempt_resume")), std::invalid_argument);

    data.settled_branches = json{{"root.0", json{{"kind", "settled"}}}};
    const auto settled    = ProgramRunRecord::create(data).serialize_canonical();
    EXPECT_NO_THROW((void)ProgramRunRecord::parse(settled));
    EXPECT_THROW((void)ProgramRunRecord::parse(reseal(settled, "settled_branches")), std::invalid_argument);
}

TEST(ProgramTransitionStoreTest, PublicationCanonicalWireMatchesReferenceTree) {
    const auto start       = start_publication();
    const auto publication = interrupted_effect_publication(start);

    EXPECT_EQ(publication.serialize_canonical(),
              detail::canonical_json_bytes(publication_reference_body(publication)));
}

TEST(ProgramTransitionStoreTest, APublicationWithoutItsCommandJournalOrMigrationPlanMemberIsRefused) {
    const auto body = publication_reference_body(interrupted_effect_publication(start_publication()));
    EXPECT_NO_THROW((void)ProgramTransitionPublication::parse(detail::canonical_json_bytes(body)));
    for (const std::string_view member : {"commands", "migration_plan"}) {
        json without = json::object();
        for (const auto& [key, value] : body.items()) {
            if (key != member) without[key] = value;
        }
        EXPECT_THROW((void)ProgramTransitionPublication::parse(detail::canonical_json_bytes(without)),
                     std::invalid_argument)
            << member;
    }
}

TEST(ProgramTransitionStoreTest, PublishResultWireNamesRoundTrip) {
    const std::pair<ProgramTransitionPublishResult, const char*> rows[] = {
        {ProgramTransitionPublishResult::Published, "published"},
        {ProgramTransitionPublishResult::AlreadyPresent, "already_present"},
        {ProgramTransitionPublishResult::Conflict, "conflict"},
        {ProgramTransitionPublishResult::Stale, "stale"},
        {ProgramTransitionPublishResult::Unknown, "unknown"},
        {ProgramTransitionPublishResult::Collected, "collected"},
        {ProgramTransitionPublishResult::RetryableConflict, "retryable_conflict"},
    };
    for (const auto& [value, name] : rows) {
        const auto encoded = neograph::wasm::Codec<ProgramTransitionPublishResult>::encode(value);
        ASSERT_EQ(encoded, json(name)) << name;
        EXPECT_EQ(neograph::wasm::Codec<ProgramTransitionPublishResult>::decode(encoded), value);
    }
}

TEST(ProgramTransitionStoreTest, ContextPublicationV4RoundTripsAndReadsLegacyPublications) {
    auto publication = start_publication();
    publication.context_publication = context_publication(1);
    const auto canonical = publication.serialize_canonical();
    const auto parsed = ProgramTransitionPublication::parse(canonical);
    ASSERT_TRUE(parsed.context_publication);
    EXPECT_EQ(parsed.context_publication->epoch.id(), publication.context_publication->epoch.id());
    EXPECT_EQ(parsed.context_publication->assembly_receipt.id(),
              publication.context_publication->assembly_receipt.id());

    const auto legacy_bytes = [](const ProgramTransitionPublication& value,
                                 std::uint32_t schema_version) {
        auto bytes = value.serialize_canonical();
        bytes.replace(bytes.find(",\"context_publication\":null"),
                       std::string(",\"context_publication\":null").size(), "");
        bytes.replace(bytes.find(",\"hook_outbox_entries\":[]"),
                       std::string(",\"hook_outbox_entries\":[]").size(), "");
        bytes.replace(bytes.find("\"storage_schema_version\":5"),
                       std::string("\"storage_schema_version\":5").size(),
                      "\"storage_schema_version\":" + std::to_string(schema_version));
        return bytes;
    };
    const auto parsed_legacy = ProgramTransitionPublication::parse(
        legacy_bytes(start_publication(), 1));
    EXPECT_FALSE(parsed_legacy.context_publication);
    EXPECT_EQ(detail::parse_json_strict(parsed_legacy.serialize_canonical())
                  .at("storage_schema_version"),
              5);

    auto v2 = start_publication();
    attach_initial_lineage(v2);
    EXPECT_FALSE(ProgramTransitionPublication::parse(legacy_bytes(v2, 2)).context_publication);

    auto source = start_publication();
    attach_initial_lineage(source);
    auto interrupted = interrupted_effect_publication(source);
    attach_same_generation_lineage(interrupted, *source.run_lineage);
    auto v3 = start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(v3);
    v3.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(v3, *interrupted.run_lineage);
    EXPECT_FALSE(ProgramTransitionPublication::parse(legacy_bytes(v3, 3)).context_publication);
}

TEST_P(ProgramTransitionStoreConformance, ContextPublicationIsAtomicAppendOnlyAndOwnerScoped) {
    auto& store = primary_store();
    auto initial = start_publication();
    initial.context_publication = context_publication(1);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, initial),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, initial),
              ProgramTransitionPublishResult::AlreadyPresent);

    auto next = javascript_command_publication(initial, javascript_command_entry(1, false), 20);
    next.context_publication = context_publication(2, initial.context_publication->epoch.id());
    ASSERT_EQ(store.compare_publish("owner-a", initial.journal_record.id, 1, next),
              ProgramTransitionPublishResult::Published);
    const auto history = store.load_context_publications("owner-a", "run-1");
    ASSERT_EQ(history.size(), 2U);
    EXPECT_EQ(store.load_context_publications("owner-a", "run-1", 1).size(), 1U);
    EXPECT_TRUE(store.load_context_publications("owner-b", "run-1").empty());

    auto out_of_order = javascript_command_publication(next, javascript_command_entry(2, true), 30);
    out_of_order.context_publication = context_publication(4, next.context_publication->epoch.id());
    EXPECT_EQ(store.compare_publish("owner-a", next.journal_record.id, 1, out_of_order),
              ProgramTransitionPublishResult::Conflict);

    auto hook = start_publication_for("run-2", digest('1'), digest('2'), budget(), 10);
    hook.context_publication =
        context_publication(1, std::nullopt, {hook_output_artifact()}, "run-2");
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, hook), ProgramTransitionPublishResult::Conflict);
}

TEST_P(ProgramTransitionStoreConformance, ContextPublicationVerifiesAClaimToExtendItsPredecessor) {
    auto& store = primary_store();
    const auto skill = context_skill("Verify before editing.");
    auto initial = start_publication();
    initial.context_publication = ordered_context_publication(
        1, std::nullopt, 3, {skill, context_note("reading 1")}, std::nullopt);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, initial), ProgramTransitionPublishResult::Published);

    auto next = javascript_command_publication(initial, javascript_command_entry(1, false), 20);
    next.context_publication = ordered_context_publication(
        2, initial.context_publication->epoch.id(), 5, {skill, context_note("reading 2")},
        ContextPrefixClaim::Extends);
    ASSERT_EQ(store.compare_publish("owner-a", initial.journal_record.id, 1, next),
              ProgramTransitionPublishResult::Published);

    // A Stable artifact changed, or the window did not grow: the claim does not hold, so nothing is written.
    const auto head = next.context_publication->epoch.id();
    auto changed = javascript_command_publication(next, javascript_command_entry(2, true), 30);
    changed.context_publication = ordered_context_publication(
        3, head, 7, {context_skill("Verify twice."), context_note("reading 3")}, ContextPrefixClaim::Extends);
    EXPECT_EQ(store.compare_publish("owner-a", next.journal_record.id, 1, changed),
              ProgramTransitionPublishResult::Conflict);
    auto stalled = javascript_command_publication(next, javascript_command_entry(2, true), 30);
    stalled.context_publication = ordered_context_publication(
        3, head, 5, {skill, context_note("reading 3")}, ContextPrefixClaim::Extends);
    EXPECT_EQ(store.compare_publish("owner-a", next.journal_record.id, 1, stalled),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.load_context_publications("owner-a", "run-1").size(), 2U);

    // The same change is a publishable break when the epoch says so, or claims nothing.
    auto unclaimed = javascript_command_publication(next, javascript_command_entry(2, true), 30);
    unclaimed.context_publication = ordered_context_publication(
        3, head, 7, {context_skill("Verify twice."), context_note("reading 3")}, std::nullopt);
    ASSERT_EQ(store.compare_publish("owner-a", next.journal_record.id, 1, unclaimed),
              ProgramTransitionPublishResult::Published);
    const auto history = store.load_context_publications("owner-a", "run-1");
    ASSERT_EQ(history.size(), 3U);
    ASSERT_TRUE(history[1].epoch.prefix_claim());
    EXPECT_EQ(*history[1].epoch.prefix_claim(), ContextPrefixClaim::Extends);
    EXPECT_EQ(history[1].epoch.ordered_artifact_ids(), next.context_publication->epoch.ordered_artifact_ids());
    ASSERT_TRUE(history[1].assembly_receipt.assembled_artifact_ids());
    EXPECT_EQ(history[1].assembly_receipt.encoder_family(), std::optional<std::string>("openai.chat"));
}

TEST_P(ProgramTransitionStoreConformance, ContextPublicationRequiresALayoutChangeToBeDeclared) {
    auto& store = primary_store();
    const auto skill = context_skill("Verify before editing.");
    auto initial = start_publication();
    initial.context_publication = ordered_context_publication(1, std::nullopt, 3, {skill}, std::nullopt);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, initial), ProgramTransitionPublishResult::Published);
    const auto head = initial.context_publication->epoch.id();
    const auto stable_first = neograph::AssemblyLayout::StableFirst;

    auto undeclared = javascript_command_publication(initial, javascript_command_entry(1, false), 20);
    undeclared.context_publication = ordered_context_publication(2, head, 5, {skill}, std::nullopt, "run-1", stable_first);
    EXPECT_EQ(store.compare_publish("owner-a", initial.journal_record.id, 1, undeclared),
              ProgramTransitionPublishResult::Conflict);
    auto extending = javascript_command_publication(initial, javascript_command_entry(1, false), 20);
    extending.context_publication = ordered_context_publication(
        2, head, 5, {skill}, ContextPrefixClaim::Extends, "run-1", stable_first);
    EXPECT_EQ(store.compare_publish("owner-a", initial.journal_record.id, 1, extending),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.load_context_publications("owner-a", "run-1").size(), 1U);

    auto declared = javascript_command_publication(initial, javascript_command_entry(1, false), 20);
    declared.context_publication = ordered_context_publication(
        2, head, 5, {skill}, ContextPrefixClaim::Breaks, "run-1", stable_first,
        neograph::ContextBreakReason::LayoutChange);
    ASSERT_EQ(store.compare_publish("owner-a", initial.journal_record.id, 1, declared),
              ProgramTransitionPublishResult::Published);
    const auto history = store.load_context_publications("owner-a", "run-1");
    ASSERT_EQ(history.size(), 2U);
    EXPECT_EQ(history[1].epoch.assembly_layout(), stable_first);
    EXPECT_EQ(history[1].assembly_receipt.break_reason(), std::optional<neograph::ContextBreakReason>(
                                                              neograph::ContextBreakReason::LayoutChange));
}

TEST_P(ProgramTransitionStoreConformance, ForkedContextKeepsTheOrderAndTheReceiptPrefixFields) {
    auto& store = primary_store();
    const auto source_context = ordered_context_publication(
        1, std::nullopt, 3, {context_skill("Verify before editing."), context_note("reading 1")},
        std::nullopt, "run-1", neograph::AssemblyLayout::StableFirst);
    auto source_start = start_publication();
    source_start.context_publication = source_context;
    attach_initial_lineage(source_start);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source_start), ProgramTransitionPublishResult::Published);
    auto source = interrupted_effect_publication(source_start);
    attach_same_generation_lineage(source, *source_start.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", source_start.journal_record.id, 1, source),
              ProgramTransitionPublishResult::Published);

    auto base = start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(base);
    base.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    // A copy that lost the order, or the prefix fields of the receipt, is not the source's context.
    const auto copy = [&](bool keep_order, bool keep_prefix_fields, bool keep_layout = true, bool keep_rule = true) {
        ContextEpochData data{"run-2", 1, std::nullopt, source_context.epoch.feed_id(),
                              source_context.epoch.raw_from_sequence(),
                              source_context.epoch.raw_through_sequence(),
                              source_context.epoch.raw_window_digest(), source_context.epoch.artifact_ids(),
                              source_context.epoch.guarantee_profile()};
        if (keep_order) data.ordered_artifact_ids = source_context.epoch.ordered_artifact_ids();
        if (keep_order && keep_layout) data.assembly_layout = source_context.epoch.assembly_layout();
        auto epoch = ContextEpoch::create(std::move(data));
        const auto& source_receipt = source_context.assembly_receipt;
        ContextAssemblyReceiptData receipt_data{
            epoch.id(), source_receipt.normalized_request_digest(), source_receipt.message_window_digest(),
            source_receipt.artifact_ids(), source_receipt.required_skill_artifact_ids(),
            source_receipt.raw_from_sequence(), source_receipt.raw_through_sequence(),
            source_receipt.estimated_input_tokens(), source_receipt.mandatory_input_tokens()};
        if (keep_prefix_fields) {
            receipt_data.assembled_artifact_ids = source_receipt.assembled_artifact_ids();
            receipt_data.artifact_classes = source_receipt.artifact_classes();
            receipt_data.class_sources = source_receipt.class_sources();
            receipt_data.class_rule_version = source_receipt.class_rule_version();
            // Another rule version is a valid receipt of its own, and it is not the source's.
            if (!keep_rule) receipt_data.class_rule_version = *source_receipt.class_rule_version() + 1;
            receipt_data.encoder_family = source_receipt.encoder_family();
        }
        auto receipt = ContextAssemblyReceipt::create(std::move(receipt_data), epoch, source_context.artifacts);
        return ProgramContextPublication{std::move(epoch), source_context.artifacts, std::move(receipt)};
    };
    for (const auto& [keep_order, keep_prefix_fields, keep_layout, keep_rule] :
         std::vector<std::tuple<bool, bool, bool, bool>>{{false, true, true, true}, {true, false, true, true},
                                                         {false, false, true, true}, {true, true, false, true},
                                                         {true, true, true, false}}) {
        auto dropped = base;
        dropped.context_publication = copy(keep_order, keep_prefix_fields, keep_layout, keep_rule);
        attach_fork_split(dropped, *source.run_lineage);
        EXPECT_EQ(store.compare_publish("owner-a", {}, 1, dropped), ProgramTransitionPublishResult::Conflict)
            << keep_order << keep_prefix_fields << keep_layout << keep_rule;
    }

    // The first epoch of the target has no predecessor, so it claims nothing about a prefix.
    {
        auto claiming = copy(true, true);
        ContextEpochData data{"run-2", 1, std::nullopt, claiming.epoch.feed_id(),
                              claiming.epoch.raw_from_sequence(), claiming.epoch.raw_through_sequence(),
                              claiming.epoch.raw_window_digest(), claiming.epoch.artifact_ids(),
                              claiming.epoch.guarantee_profile()};
        data.ordered_artifact_ids = claiming.epoch.ordered_artifact_ids();
        data.prefix_claim = ContextPrefixClaim::Breaks;
        data.break_reason = neograph::ContextBreakReason::Explicit;
        auto epoch = ContextEpoch::create(std::move(data));
        const auto& copied = claiming.assembly_receipt;
        ContextAssemblyReceiptData receipt_data{
            epoch.id(), copied.normalized_request_digest(), copied.message_window_digest(),
            copied.artifact_ids(), copied.required_skill_artifact_ids(), copied.raw_from_sequence(),
            copied.raw_through_sequence(), copied.estimated_input_tokens(), copied.mandatory_input_tokens()};
        receipt_data.assembled_artifact_ids = copied.assembled_artifact_ids();
        receipt_data.artifact_classes = copied.artifact_classes();
        receipt_data.class_sources = copied.class_sources();
        receipt_data.class_rule_version = copied.class_rule_version();
        receipt_data.encoder_family = copied.encoder_family();
        receipt_data.break_reason = neograph::ContextBreakReason::Explicit;
        auto receipt = ContextAssemblyReceipt::create(std::move(receipt_data), epoch, claiming.artifacts);
        auto target = base;
        target.context_publication =
            ProgramContextPublication{std::move(epoch), claiming.artifacts, std::move(receipt)};
        attach_fork_split(target, *source.run_lineage);
        EXPECT_EQ(store.compare_publish("owner-a", {}, 1, target), ProgramTransitionPublishResult::Conflict);
    }

    auto kept = base;
    kept.context_publication = transferred_context_publication(source_context, "run-2");
    attach_fork_split(kept, *source.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, kept), ProgramTransitionPublishResult::Published);
    const auto contexts = store.load_context_publications("owner-a", "run-2");
    ASSERT_EQ(contexts.size(), 1U);
    EXPECT_EQ(contexts.front().epoch.ordered_artifact_ids(), source_context.epoch.ordered_artifact_ids());
    EXPECT_EQ(contexts.front().epoch.assembly_layout(), neograph::AssemblyLayout::StableFirst);
    EXPECT_EQ(contexts.front().assembly_receipt.artifact_classes(), source_context.assembly_receipt.artifact_classes());
}

TEST(ProgramTransitionStoreTest, ContextPublicationFaultLeavesNoPartialSnapshotAndRetries) {
    OwnedTransitionStore<InMemoryProgramTransitionStore> store;
    auto publication = start_publication();
    publication.context_publication = context_publication(1);
    store.store().fail_next_publication_for_testing(ProgramTransitionFaultPoint::AfterContextSnapshot);
    EXPECT_THROW((void)store.compare_publish("owner-a", {}, 1, publication), std::runtime_error);
    EXPECT_FALSE(store.load("owner-a", "run-1"));
    EXPECT_TRUE(store.load_context_publications("owner-a", "run-1").empty());
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, publication),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.load_context_publications("owner-a", "run-1").size(), 1U);
}

// #391: when each await of a command started, in a pending entry of its
// coordinate. Other entries keep schema 1 and their ids.
ProgramJavaScriptCommandJournalEntry await_start_entry(std::uint64_t       sequence,
                                                       std::optional<json> terminal,
                                                       std::optional<json> starts) {
    auto data = ProgramJavaScriptCommandJournalEntryData{
        sequence, digest('2'), 1,
        JavaScriptCommand::call_core("journal:store", "main", json{{"input", 1}}), digest('8'),
        std::move(terminal)};
    data.await_started_at = std::move(starts);
    return ProgramJavaScriptCommandJournalEntry(std::move(data));
}

std::uint64_t stored_schema(const ProgramJavaScriptCommandJournalEntry& entry) {
    return detail::parse_json_strict(entry.serialize_canonical())
        .at("storage_schema_version")
        .get<std::uint64_t>();
}

void exercise_await_start_history(BlockingProgramTransitionStore& store) {
    const auto start = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);
    // A head never carries await starts.
    const auto head_with_starts = javascript_command_publication(
        start, await_start_entry(1, std::nullopt, json{{"root.javascript.1", 7}}), 20);
    EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, head_with_starts),
              ProgramTransitionPublishResult::Conflict);
    const auto head =
        javascript_command_publication(start, javascript_command_entry(1, false), 20);
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, head),
              ProgramTransitionPublishResult::Published);
    const auto started = javascript_command_publication(
        head, await_start_entry(2, std::nullopt, json{{"root.javascript.1", 1'700'000'000'000ULL}}),
        25);
    ASSERT_EQ(store.compare_publish("owner-a", head.journal_record.id, 1, started),
              ProgramTransitionPublishResult::Published);
    const auto completed =
        javascript_command_publication(started, javascript_command_entry(3, true), 30);
    ASSERT_EQ(store.compare_publish("owner-a", started.journal_record.id, 1, completed),
              ProgramTransitionPublishResult::Published);
    const auto commands = store.load_javascript_commands("owner-a", "run-1", 0);
    ASSERT_EQ(commands.size(), 3U);
    ASSERT_TRUE(commands[1].await_started_at());
    EXPECT_EQ(*commands[1].await_started_at(), (json{{"root.javascript.1", 1'700'000'000'000ULL}}));
    EXPECT_FALSE(commands[0].await_started_at());
    EXPECT_EQ(commands[0].coordinate_id(), commands[1].coordinate_id());
}

ProgramJavaScriptCommandJournalEntry settled_join_entry(std::uint64_t       sequence,
                                                        std::uint64_t       ordinal,
                                                        std::optional<json> terminal,
                                                        std::optional<json> settled_members,
                                                        std::optional<json> starts) {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence,
        digest('2'),
        ordinal,
        JavaScriptCommand::join(
            "journal:store", "all",
            {JavaScriptCommand::call_core("journal:store:0", "main", json{{"branch", 0}}),
             JavaScriptCommand::await(
                 "journal:store:1",
                 JavaScriptCommand::spawn("journal:store:spawn:1", "child-1", json{{"branch", 1}}),
                 100)}),
        digest('8'),
        std::move(terminal),
        std::move(settled_members),
        std::move(starts)});
}

void exercise_settled_join_members_history(BlockingProgramTransitionStore& store) {
    const auto start = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);

    auto available                   = budget();
    available.wall_time_ms           = 800;
    available.max_program_operations = 0;
    RunBudget reservation;
    reservation.wall_time_ms = 200;

    const json settled_zero = {{"0", {{"kind", "settled"}}}};
    const auto head_with_settled =
        javascript_command_publication(start,
                                       settled_join_entry(1, 1, std::nullopt, settled_zero,
                                                          std::nullopt),
                                       20, available, reservation);
    EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, head_with_settled),
              ProgramTransitionPublishResult::Conflict);

    const auto head = javascript_command_publication(
        start, settled_join_entry(1, 1, std::nullopt, std::nullopt, std::nullopt), 20, available,
        reservation);
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, head),
              ProgramTransitionPublishResult::Published);

    const json settled_members = {
        {"0",
         {{"kind", "settled"},
          {"returned", false},
          {"result", {{"status", "completed"}, {"output", 7}}}}}};
    const auto settled_update = javascript_command_publication(
        head, settled_join_entry(2, 1, std::nullopt, settled_members, std::nullopt), 24, available,
        reservation);
    ASSERT_EQ(store.compare_publish("owner-a", head.journal_record.id, 1, settled_update),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.compare_publish("owner-a", head.journal_record.id, 1, settled_update),
              ProgramTransitionPublishResult::AlreadyPresent);

    const json await_starts = {{"1", 35}};
    const auto settled_and_started = javascript_command_publication(
        settled_update, settled_join_entry(3, 1, std::nullopt, settled_members, await_starts), 28,
        available, reservation);
    ASSERT_EQ(store.compare_publish("owner-a", settled_update.journal_record.id, 1,
                                    settled_and_started),
              ProgramTransitionPublishResult::Published);

    const json terminal = {{"status", "completed"},
                           {"usage", json{{"wall_time_ms", 50U},
                                          {"model_tokens", 0U},
                                          {"monetary_microunits", 0U},
                                          {"program_operations", 1U},
                                          {"core_steps", 0U},
                                          {"peak_concurrency", 0U}}}};
    auto settled         = available;
    settled.wall_time_ms = 950;
    const auto completed = javascript_command_publication(
        settled_and_started, settled_join_entry(4, 1, terminal, std::nullopt, std::nullopt), 32,
        settled, RunBudget{});
    ASSERT_EQ(store.compare_publish("owner-a", settled_and_started.journal_record.id, 1, completed),
              ProgramTransitionPublishResult::Published);

    const auto second_with_settled = javascript_command_publication(
        completed, settled_join_entry(5, 2, std::nullopt, settled_zero, std::nullopt), 36, settled,
        RunBudget{});
    EXPECT_EQ(store.compare_publish("owner-a", completed.journal_record.id, 1, second_with_settled),
              ProgramTransitionPublishResult::Conflict);

    const auto commands = store.load_javascript_commands("owner-a", "run-1", 0);
    ASSERT_EQ(commands.size(), 4U);
    EXPECT_FALSE(commands[0].settled_members());
    EXPECT_FALSE(commands[0].await_started_at());
    EXPECT_TRUE(commands[0].pending());
    ASSERT_TRUE(commands[1].settled_members());
    EXPECT_EQ(*commands[1].settled_members(), settled_members);
    EXPECT_FALSE(commands[1].await_started_at());
    EXPECT_TRUE(commands[1].pending());
    ASSERT_TRUE(commands[2].settled_members());
    EXPECT_EQ(*commands[2].settled_members(), settled_members);
    ASSERT_TRUE(commands[2].await_started_at());
    EXPECT_EQ(*commands[2].await_started_at(), await_starts);
    EXPECT_TRUE(commands[2].pending());
    EXPECT_TRUE(commands[3].completed());
    ASSERT_TRUE(commands[3].terminal_result());
    EXPECT_EQ(*commands[3].terminal_result(), terminal);
    EXPECT_EQ(commands[0].coordinate_id(), commands[1].coordinate_id());
    EXPECT_EQ(commands[1].coordinate_id(), commands[2].coordinate_id());
    EXPECT_EQ(commands[2].coordinate_id(), commands[3].coordinate_id());
}

TEST(ProgramTransitionStoreTest, CommandJournalAwaitStartsUseSchemaThreeAndRoundTrip) {
    const auto plain = javascript_command_entry(1, false);
    EXPECT_EQ(stored_schema(plain), 1U) << "an entry without await starts keeps its bytes and id";
    EXPECT_EQ(ProgramJavaScriptCommandJournalEntry::parse(plain.serialize_canonical()).id(),
              plain.id());

    const auto starts  = json{{"root.javascript.1", 1'700'000'000'000ULL},
                              {"root.javascript.1/member/0", 1'700'000'000'250ULL}};
    const auto started = await_start_entry(2, std::nullopt, starts);
    EXPECT_EQ(stored_schema(started), 3U);
    const auto parsed = ProgramJavaScriptCommandJournalEntry::parse(started.serialize_canonical());
    EXPECT_EQ(parsed.id(), started.id());
    ASSERT_TRUE(parsed.await_started_at());
    EXPECT_EQ(*parsed.await_started_at(), starts);
    EXPECT_EQ(parsed.coordinate_id(), plain.coordinate_id()) << "the coordinate is unchanged";

    EXPECT_THROW((void)await_start_entry(4, json{{"status", "completed"}}, starts),
                 std::invalid_argument)
        << "a terminal result carries no await starts";
    EXPECT_THROW((void)await_start_entry(4, std::nullopt, json::object()), std::invalid_argument);
    EXPECT_THROW((void)await_start_entry(4, std::nullopt, json::array({1})), std::invalid_argument);
    EXPECT_THROW((void)await_start_entry(4, std::nullopt, json{{"root.javascript.1", -1}}),
                 std::invalid_argument);
    EXPECT_THROW((void)await_start_entry(4, std::nullopt, json{{"root.javascript.1", "now"}}),
                 std::invalid_argument);

    // The version and the field agree.
    auto tampered = detail::parse_json_strict(started.serialize_canonical());
    tampered["storage_schema_version"] = 2;
    EXPECT_THROW((void)ProgramJavaScriptCommandJournalEntry::parse(
                     detail::canonical_json_bytes(tampered)),
                 std::invalid_argument);
    const auto full    = detail::parse_json_strict(started.serialize_canonical());
    auto       missing = json::object();
    for (const auto& [key, value] : full.items())
        if (key != "await_started_at") missing[key] = value;
    EXPECT_THROW((void)ProgramJavaScriptCommandJournalEntry::parse(
                     detail::canonical_json_bytes(missing)),
                 std::invalid_argument);
}

TEST_P(ProgramTransitionStoreConformance, AcceptsAnAwaitStartBeforeTheCommandResult) {
    exercise_await_start_history(primary_store());
}

TEST_P(ProgramTransitionStoreConformance, AcceptsSettledJoinMembersBeforeTheCommandResult) {
    exercise_settled_join_members_history(primary_store());
}

TEST_P(ProgramTransitionStoreConformance, JavaScriptCommandHistoryIsAppendOnly) {
    exercise_javascript_command_history(primary_store());
}
TEST(ProgramTransitionStoreTest, CommandPublicationHeadSupportsLegacyWrappers) {
    LegacyCommandHeadStore             legacy;
    BlockingProgramTransitionStore     store(legacy);
    exercise_javascript_command_history(store);
}
TEST(ProgramTransitionStoreTest, CommandPublicationHeadRejectsTornLegacyReads) {
    LegacyCommandHeadStore         legacy;
    BlockingProgramTransitionStore store(legacy);
    const auto start = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    const auto pending = javascript_command_publication(start, javascript_command_entry(1, false), 20);
    legacy.after_command_read = [&] {
        ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, pending),
                  ProgramTransitionPublishResult::Published);
    };
    EXPECT_FALSE(store.load_command_publication_head("owner-a", "run-1"));
    const auto fresh = store.load_command_publication_head("owner-a", "run-1");
    ASSERT_TRUE(fresh && fresh->latest_command);
    EXPECT_EQ(fresh->run_record.id(), pending.run_record.id());
}
// A second connection reads the head while the first writes: every read is one committed snapshot.
TEST_P(ProgramTransitionStoreConformance, CommandPublicationHeadIsCoherentDuringWrites) {
    const auto reader = second_store();
    exercise_command_head_concurrency(primary_store(), *reader);
}
TEST_P(ProgramTransitionStoreConformance, CommandSettlementRefundIsUsageBounded) {
    exercise_javascript_command_reservation_settlement(primary_store());
}
TEST_P(ProgramTransitionStoreConformance, CommandlessRunningCheckpointRequiresHostEvidence) {
    exercise_commandless_running_checkpoint_requires_host_evidence(primary_store());
}
TEST_P(ProgramTransitionStoreConformance, ExecutionLeaseFencesOrdinaryPublication) {
    exercise_execution_lease_fences_ordinary_publication(primary_store());
}

TEST_P(ProgramTransitionStoreConformance, InitialPublicationCannotHoldAReservation) {
    exercise_initial_reservation_is_rejected(primary_store());
}
TEST_P(ProgramTransitionStoreConformance, ReservationIsRefusedForASiblingCommandCoordinate) {
    exercise_cross_thread_call_core_settlement(primary_store(), false);
}
TEST_P(ProgramTransitionStoreConformance, ReservationIsBoundToItsExactCommandCoordinate) {
    exercise_cross_thread_call_core_settlement(primary_store(), true);
}

TEST_P(ProgramTransitionStoreConformance,
       InterruptedCallCoreReleaseCountsTheAttemptUsageOfAnEarlierCommand) {
    exercise_interrupted_call_core_release_after_earlier_command(primary_store());
}

TEST_P(ProgramTransitionStoreConformance,
       InterruptedCallCoreReleaseLowersTheRetryCeilingByTheRetriesUsed) {
    exercise_interrupted_call_core_release_with_retry_ceiling(primary_store());
}

TEST_P(ProgramTransitionStoreConformance, FirstPublishRetryAndOwnerIsolation) {
    auto& store = primary_store();
    auto                           publication = start_publication();
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, publication),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, publication),
              ProgramTransitionPublishResult::AlreadyPresent);
    ASSERT_TRUE(store.load("owner-a", "run-1"));
    EXPECT_FALSE(store.load("owner-b", "run-1"));
    EXPECT_FALSE(store.latest("owner-b", "run-1"));
    EXPECT_TRUE(store.load_events("owner-b", "run-1").empty());
}
// The awaitable operations, called from a coroutine on the host's executor, give the answers the blocking form gives.
// (The Awaited form of every case in this suite already calls them; this one calls them from a coroutine.)
TEST_P(ProgramTransitionStoreConformance, AnAwaitingCoroutineSeesTheAnswersOfTheBlockingForm) {
    if (GetParam().form == neograph::program::test_support::StoreForm::Awaited)
        GTEST_SKIP() << "every call of the Awaited form is an awaitable call";
    const auto raw   = primary_store().store();
    const auto start = start_publication();
    const auto terminal =
        terminal_publication(start, ProgramTerminalStatus::Completed, ContinuationState::Completed);

    struct Observed {
        ProgramTransitionPublishResult first   = ProgramTransitionPublishResult::Conflict;
        ProgramTransitionPublishResult retry   = ProgramTransitionPublishResult::Conflict;
        ProgramTransitionPublishResult stale   = ProgramTransitionPublishResult::Published;
        ProgramTransitionPublishResult last    = ProgramTransitionPublishResult::Conflict;
        std::optional<ProgramRunRecord>     loaded;
        std::optional<ProgramRunRecord>     foreign;
        std::optional<ProgramJournalRecord> journal;
        std::size_t                         events = 0;
    } seen;
    std::exception_ptr failure;
    asio::io_context   io;
    asio::co_spawn(
        io,
        [&]() -> asio::awaitable<void> {
            seen.first   = co_await raw->compare_publish("owner-a", {}, 1, start);
            seen.retry   = co_await raw->compare_publish("owner-a", {}, 1, start);
            seen.stale   = co_await raw->compare_publish("owner-a", "not-the-head", 1, terminal);
            seen.last    = co_await raw->compare_publish("owner-a", start.journal_record.id, 1, terminal);
            seen.loaded  = co_await raw->load("owner-a", "run-1");
            seen.foreign = co_await raw->load("owner-b", "run-1");
            seen.journal = co_await raw->latest("owner-a", "run-1");
            seen.events  = (co_await raw->load_events("owner-a", "run-1")).size();
        },
        [&](std::exception_ptr error) { failure = error; });
    io.run();
    if (failure) std::rethrow_exception(failure);

    EXPECT_EQ(seen.first, ProgramTransitionPublishResult::Published);
    EXPECT_EQ(seen.retry, ProgramTransitionPublishResult::AlreadyPresent);
    EXPECT_EQ(seen.stale, ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(seen.last, ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(seen.foreign);
    ASSERT_TRUE(seen.loaded);
    ASSERT_TRUE(seen.journal);
    // What the coroutine read is what a blocking read gives afterwards.
    const auto blocking = primary_store().load("owner-a", "run-1");
    ASSERT_TRUE(blocking);
    EXPECT_EQ(seen.loaded->id(), blocking->id());
    EXPECT_EQ(seen.journal->id, primary_store().latest("owner-a", "run-1")->id);
    EXPECT_EQ(seen.events, primary_store().load_events("owner-a", "run-1").size());
}

TEST_P(ProgramTransitionStoreConformance, MigrationPublicationIsDurableAndInheritedAcrossReplay) {
    auto& store = primary_store();
    auto                           source_start = start_publication();
    attach_initial_lineage(source_start);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source_start),
              ProgramTransitionPublishResult::Published);
    auto source = interrupted_effect_publication(source_start);
    attach_same_generation_lineage(source, *source_start.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", source_start.journal_record.id, 1, source),
              ProgramTransitionPublishResult::Published);

    auto publication =
        start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(publication);
    publication.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(publication, *source.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, publication),
              ProgramTransitionPublishResult::Published);
    const auto stored = store.load_migration_plan("owner-a", "run-2");
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(stored->id(), publication.migration_plan->id());

    const auto bytes    = publication.serialize_canonical();
    const auto reparsed = ProgramTransitionPublication::parse(bytes);
    ASSERT_TRUE(reparsed.migration_plan.has_value());
    EXPECT_EQ(reparsed.migration_plan->id(), publication.migration_plan->id());
}

TEST_P(ProgramTransitionStoreConformance, ForkAtomicallyClonesContextButNotSourceHookOwnership) {
    auto& store = primary_store();
    const auto source_context = context_publication(1);
    auto source_start = start_publication();
    source_start.context_publication = source_context;
    attach_initial_lineage(source_start);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source_start),
              ProgramTransitionPublishResult::Published);
    auto source = interrupted_effect_publication(source_start);
    attach_same_generation_lineage(source, *source_start.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", source_start.journal_record.id, 1, source),
              ProgramTransitionPublishResult::Published);

    auto omitted = start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(omitted);
    omitted.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(omitted, *source.run_lineage);
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, omitted),
              ProgramTransitionPublishResult::Conflict);

    auto target = omitted;
    target.context_publication = transferred_context_publication(source_context, "run-2");
    attach_fork_split(target, *source.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, target),
              ProgramTransitionPublishResult::Published);
    const auto contexts = store.load_context_publications("owner-a", "run-2");
    ASSERT_EQ(contexts.size(), 1U);
    EXPECT_EQ(contexts.front().epoch.run_id(), "run-2");
    EXPECT_TRUE(store.load_hook_outbox_entries("owner-a", "run-2").empty());
}

TEST_P(ProgramTransitionStoreConformance, ForkPublicationRequiresDurableMigrationProof) {
    auto& store = primary_store();
    auto                           source_start = start_publication();
    attach_initial_lineage(source_start);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source_start),
              ProgramTransitionPublishResult::Published);
    auto source = interrupted_effect_publication(source_start);
    attach_same_generation_lineage(source, *source_start.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", source_start.journal_record.id, 1, source),
              ProgramTransitionPublishResult::Published);
    auto publication =
        start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(publication);
    attach_fork_split(publication, *source.run_lineage);
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, publication),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2").has_value());
}

TEST_P(ProgramTransitionStoreConformance, ForkPublicationRejectsMismatchedInitialResumeBinding) {
    auto& store = primary_store();
    auto                           source_start = start_publication();
    attach_initial_lineage(source_start);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source_start),
              ProgramTransitionPublishResult::Published);
    auto source = interrupted_effect_publication(source_start);
    attach_same_generation_lineage(source, *source_start.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", source_start.journal_record.id, 1, source),
              ProgramTransitionPublishResult::Published);

    auto target = start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(target, std::string("wrong-pending"), json{{"result", "recorded"}});
    target.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(target, *source.run_lineage);

    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, target),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2"));
}

TEST_P(ProgramTransitionStoreConformance, ForkPublicationCannotDropSourcePendingEffect) {
    auto& store = primary_store();
    auto                           source_start = start_publication();
    attach_initial_lineage(source_start);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source_start),
              ProgramTransitionPublishResult::Published);
    auto source = interrupted_effect_publication(source_start);
    attach_same_generation_lineage(source, *source_start.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", source_start.journal_record.id, 1, source),
              ProgramTransitionPublishResult::Published);

    auto target = start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(target, std::nullopt, json(), false);
    target.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(target, *source.run_lineage);

    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, target),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2"));
}

TEST_P(ProgramTransitionStoreConformance, ForkPublicationRejectsPendingExpiredAtDurableTargetTime) {
    auto& store = primary_store();
    auto                           source_start = start_publication();
    attach_initial_lineage(source_start);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source_start),
              ProgramTransitionPublishResult::Published);
    auto source = interrupted_effect_publication(source_start);
    attach_same_generation_lineage(source, *source_start.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", source_start.journal_record.id, 1, source),
              ProgramTransitionPublishResult::Published);

    auto target = start_publication_for("run-2", digest('1'), digest('2'), budget(), 6000);
    attach_fork_receipt(target);
    target.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(target, *source.run_lineage);

    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, target),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2"));
}

TEST_P(ProgramTransitionStoreConformance, FreshForkPublicationRejectsLegacyReceiptDowngrade) {
    auto& store = primary_store();
    auto                           source_start = start_publication();
    attach_initial_lineage(source_start);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source_start),
              ProgramTransitionPublishResult::Published);
    auto source = interrupted_effect_publication(source_start);
    attach_same_generation_lineage(source, *source_start.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", source_start.journal_record.id, 1, source),
              ProgramTransitionPublishResult::Published);

    auto target = start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(target, std::string("effect-call"), json{{"result", "recorded"}}, true,
                        true);
    target.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(target, *source.run_lineage);

    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, target),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2"));
}

// #414: a fork's max_concurrency is its own limit. A store accepts a fork that
// leaves the source's concurrency as it was, and refuses the debit that took it.
template <typename Store>
void exercise_fork_leaves_concurrency_alone(Store& store) {
    auto source_start = start_publication();
    attach_initial_lineage(source_start);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source_start),
              ProgramTransitionPublishResult::Published);
    auto source = interrupted_effect_publication(source_start);
    attach_same_generation_lineage(source, *source_start.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", source_start.journal_record.id, 1, source),
              ProgramTransitionPublishResult::Published);
    ASSERT_GT(source.run_lineage->remaining_budget().max_concurrency, 0U);

    auto debited = start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(debited);
    debited.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(debited, *source.run_lineage, /*debit_concurrency=*/true);
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, debited),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2"));

    auto limit = start_publication_for("run-3", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(limit);
    limit.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(limit, *source.run_lineage);
    ASSERT_EQ(limit.fork_source_lineage->remaining_budget().max_concurrency,
              source.run_lineage->remaining_budget().max_concurrency);
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, limit),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.load_run_lineage("owner-a", "run-1")->remaining_budget().max_concurrency,
              source.run_lineage->remaining_budget().max_concurrency);
}

TEST_P(ProgramTransitionStoreConformance, ForkPublicationLeavesTheSourcesConcurrencyAlone) {
    exercise_fork_leaves_concurrency_alone(primary_store());
}

TEST_P(ProgramTransitionStoreConformance, ForkPublicationRequiresAtomicSourceDebit) {
    auto& store = primary_store();
    auto source_start = start_publication();
    attach_initial_lineage(source_start);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source_start),
              ProgramTransitionPublishResult::Published);
    auto source = interrupted_effect_publication(source_start);
    attach_same_generation_lineage(source, *source_start.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", source_start.journal_record.id, 1, source),
              ProgramTransitionPublishResult::Published);

    auto target = start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(target);
    target.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(target, *source.run_lineage);
    target.fork_source_lineage.reset();
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, target),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2"));
    EXPECT_EQ(store.load_run_lineage("owner-a", "run-1")->id(), source.run_lineage->id());

    attach_fork_split(target, *source.run_lineage);
    target.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        source.run_lineage->owner_scope(), source.run_lineage->lineage_id(),
        source.run_lineage->root_run_id(), source.run_lineage->active_generation(),
        source.run_lineage->active_generation_id(),
        source.run_lineage->active_run_record_id(), source.run_lineage->active_journal_head(),
        source.run_lineage->remaining_budget(), source.run_lineage->inflight_reservation(),
        source.run_lineage->id(), source.run_lineage->created_at_ms(), 30,
        source.run_lineage->committed_descendant_budget()});
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, target),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2"));
    EXPECT_EQ(store.load_run_lineage("owner-a", "run-1")->id(), source.run_lineage->id());

    auto partial_budget         = budget();
    partial_budget.wall_time_ms = 500;
    auto over_debited =
        start_publication_for("run-3", digest('1'), digest('2'), partial_budget, 30);
    attach_fork_receipt(over_debited);
    over_debited.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(over_debited, *source.run_lineage);
    over_debited.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        source.run_lineage->owner_scope(), source.run_lineage->lineage_id(),
        source.run_lineage->root_run_id(), source.run_lineage->active_generation(),
        source.run_lineage->active_generation_id(),
        source.run_lineage->active_run_record_id(), source.run_lineage->active_journal_head(),
        RunBudget{}, source.run_lineage->inflight_reservation(), source.run_lineage->id(),
        source.run_lineage->created_at_ms(), 30,
        source.run_lineage->committed_descendant_budget()});
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, over_debited),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-3"));
    EXPECT_EQ(store.load_run_lineage("owner-a", "run-1")->id(), source.run_lineage->id());
}

TEST_P(ProgramTransitionStoreConformance, ForkPublicationRequiresAnInterruptedSource) {
    auto& running_store = primary_store();
    auto running_source = start_publication();
    attach_initial_lineage(running_source);
    ASSERT_EQ(running_store.compare_publish("owner-a", {}, 1, running_source),
              ProgramTransitionPublishResult::Published);
    auto running_fork =
        start_publication_for("run-4", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(running_fork);
    running_fork.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(running_fork, *running_source.run_lineage);
    EXPECT_EQ(running_store.compare_publish("owner-a", {}, 1, running_fork),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(running_store.load("owner-a", "run-4"));
}

TEST_P(ProgramTransitionStoreConformance, NonForkMigrationPlanCannotPublishForkLineage) {
    auto& store = primary_store();
    auto                           source_start = start_publication();
    attach_initial_lineage(source_start);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source_start),
              ProgramTransitionPublishResult::Published);
    auto source = interrupted_effect_publication(source_start);
    attach_same_generation_lineage(source, *source_start.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", source_start.journal_record.id, 1, source),
              ProgramTransitionPublishResult::Published);
    auto publication =
        start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(publication);
    publication.migration_plan = MigrationPlan::create(
        MigrationPlanData{digest('1'),
                          digest('1'),
                          "owner-a",
                          MigrationCompatibility::Blocked,
                          {"authority_profile"},
                          {MigrationDiagnostic{MigrationDimension::Authority, "authority_profile",
                                               "authority changed", json{{"profile", "source"}},
                           json{{"profile", "target"}}}},
                          {}});
    attach_fork_split(publication, *source.run_lineage);
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, std::move(publication)),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2").has_value());
}

TEST_P(ProgramTransitionStoreConformance, EffectOutboxMustBindExactAwaitingPendingEffect) {
    auto& store = primary_store();
    const auto                     start = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);
    auto interrupted    = interrupted_effect_publication(start);
    interrupted.effects = {ProgramEffectOutboxEntry(1, pending_effect("different-effect"))};
    EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, interrupted),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.latest("owner-a", "run-1")->id, start.journal_record.id);
    EXPECT_TRUE(store.load_effects("owner-a", "run-1").empty());
}

TEST_P(ProgramTransitionStoreConformance, ConflictingCasAndInvalidPublicationRollBack) {
    auto& store = primary_store();
    auto                           start = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);
    auto terminal =
        terminal_publication(start, ProgramTerminalStatus::Completed, ContinuationState::Completed);
    EXPECT_EQ(store.compare_publish("owner-a", digest('9'), 1, terminal),
              ProgramTransitionPublishResult::Conflict);

    auto bad_event                    = terminal;
    bad_event.events.front().sequence = 7;
    EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, bad_event),
              ProgramTransitionPublishResult::Conflict);
    auto latest = store.latest("owner-a", "run-1");
    ASSERT_TRUE(latest);
    EXPECT_EQ(latest->id, start.journal_record.id);
    EXPECT_FALSE(store.load("owner-a", "run-1")->terminal_result());
}

TEST_P(ProgramTransitionStoreConformance, ExactTerminalRetryIsAlreadyPresent) {
    auto& store = primary_store();
    auto                           start = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);
    auto terminal =
        terminal_publication(start, ProgramTerminalStatus::Completed, ContinuationState::Completed);
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::AlreadyPresent);
}

TEST_P(ProgramTransitionStoreConformance, HistoryRetainsOrderedEventAndEffectHistory) {
    auto& store = primary_store();
    const auto                     start = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);

    const auto interrupted = interrupted_effect_publication(start);
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, interrupted),
              ProgramTransitionPublishResult::Published);

    const auto resumed = resumed_effect_publication(interrupted);
    ASSERT_EQ(store.compare_publish("owner-a", interrupted.journal_record.id, 1, resumed),
              ProgramTransitionPublishResult::Published);

    const auto events = store.load_events("owner-a", "run-1");
    ASSERT_EQ(events.size(), 3U);
    EXPECT_EQ(events[0].sequence, 1U);
    EXPECT_EQ(events[1].sequence, 2U);
    EXPECT_EQ(events[2].sequence, 3U);

    const auto after_first = store.load_events("owner-a", "run-1", 1);
    ASSERT_EQ(after_first.size(), 2U);
    EXPECT_EQ(after_first.front().sequence, 2U);
    EXPECT_EQ(after_first.back().sequence, 3U);

    const auto effects = store.load_effects("owner-a", "run-1");
    ASSERT_EQ(effects.size(), 1U);
    EXPECT_EQ(effects.front().sequence(), 1U);
    EXPECT_TRUE(store.load_effects("owner-a", "run-1", 1).empty());
}

TEST(ProgramTransitionStoreTest, FaultAtEachPublishBoundaryPreservesCommittedState) {
    const std::array faults{
        ProgramTransitionFaultPoint::AfterRunSnapshot,
        ProgramTransitionFaultPoint::AfterJournalSnapshot,
        ProgramTransitionFaultPoint::AfterEventSnapshot,
        ProgramTransitionFaultPoint::AfterEffectSnapshot,
        ProgramTransitionFaultPoint::AfterLineageSnapshot,
        ProgramTransitionFaultPoint::BeforeCommit,
    };

    for (const auto fault : faults) {
        OwnedTransitionStore<InMemoryProgramTransitionStore> store;
        auto                           start = start_publication();
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
                  ProgramTransitionPublishResult::Published);
        auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                             ContinuationState::Completed);
        store.store().fail_next_publication_for_testing(fault);
        EXPECT_THROW(store.compare_publish("owner-a", start.journal_record.id, 1, std::move(terminal)),
                     std::runtime_error);

        const auto latest = store.latest("owner-a", "run-1");
        ASSERT_TRUE(latest);
        EXPECT_EQ(latest->id, start.journal_record.id);

        EXPECT_FALSE(store.load("owner-a", "run-1")->terminal_result());
        EXPECT_EQ(store.load_events("owner-a", "run-1").size(), 1u);
        EXPECT_TRUE(store.load_effects("owner-a", "run-1").empty());

        EXPECT_EQ(
            store.compare_publish("owner-a", start.journal_record.id, 1,
                                  terminal_publication(start, ProgramTerminalStatus::Completed,
                                                       ContinuationState::Completed)),
            ProgramTransitionPublishResult::Published);
    }
}
TEST(ProgramTransitionStoreTest, EffectPublicationFaultsPreserveSourceAndOutbox) {
    const std::array faults{
        ProgramTransitionFaultPoint::AfterRunSnapshot,
        ProgramTransitionFaultPoint::AfterJournalSnapshot,
        ProgramTransitionFaultPoint::AfterEventSnapshot,
        ProgramTransitionFaultPoint::AfterEffectSnapshot,
        ProgramTransitionFaultPoint::AfterLineageSnapshot,
        ProgramTransitionFaultPoint::BeforeCommit,
    };
    for (const auto fault : faults) {
        OwnedTransitionStore<InMemoryProgramTransitionStore> store;
        const auto                     start = start_publication();
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
                  ProgramTransitionPublishResult::Published);
        const auto interrupted = interrupted_effect_publication(start);
        store.store().fail_next_publication_for_testing(fault);
        EXPECT_THROW(store.compare_publish("owner-a", start.journal_record.id, 1, interrupted),
                     std::runtime_error);

        const auto source = store.load("owner-a", "run-1");
        ASSERT_TRUE(source.has_value());
        EXPECT_EQ(source->serialize_canonical(), start.run_record.serialize_canonical());
        EXPECT_EQ(store.latest("owner-a", "run-1")->id, start.journal_record.id);
        EXPECT_EQ(store.load_events("owner-a", "run-1").size(), 1U);
        EXPECT_TRUE(store.load_effects("owner-a", "run-1").empty());

        EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, interrupted),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.load_effects("owner-a", "run-1").size(), 1U);
    }
}

// Two writers race for the same head: one publishes and the other is refused.
TEST_P(ProgramTransitionStoreConformance, ConcurrentCasHasOneWinner) {
    auto& store = primary_store();
    const auto other = second_store();
    auto                           start = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);
    auto completed = terminal_publication(start, ProgramTerminalStatus::Completed,
                                          ContinuationState::Completed, 20);
    auto failed =
        terminal_publication(start, ProgramTerminalStatus::Failed, ContinuationState::Failed, 21);
#if NEOGRAPH_BUILD_THREADS
    std::barrier ready(3);
    auto         publish = [&](BlockingProgramTransitionStore& writer, ProgramTransitionPublication value) {
        ready.arrive_and_wait();
        return writer.compare_publish("owner-a", start.journal_record.id, 1, std::move(value));
    };
    auto a = std::async(std::launch::async, [&] { return publish(store, completed); });
    auto b = std::async(std::launch::async, [&] { return publish(*other, failed); });
    ready.arrive_and_wait();
    auto ar = a.get();
    auto br = b.get();
#else
    // A build without threads has one thread: the two writers take turns, and the second one finds the head moved.
    auto ar = store.compare_publish("owner-a", start.journal_record.id, 1, completed);
    auto br = other->compare_publish("owner-a", start.journal_record.id, 1, failed);
#endif
    EXPECT_NE(ar, br);
    EXPECT_TRUE((ar == ProgramTransitionPublishResult::Published &&
                 br == ProgramTransitionPublishResult::Conflict) ||
                (br == ProgramTransitionPublishResult::Published &&
                 ar == ProgramTransitionPublishResult::Conflict));
    const auto run = store.load("owner-a", "run-1");
    ASSERT_TRUE(run && run->terminal_result());
    EXPECT_EQ(run->terminal_result()->status(),
              ar == ProgramTransitionPublishResult::Published ? ProgramTerminalStatus::Completed
                                                              : ProgramTerminalStatus::Failed);
}

TEST_P(ProgramTransitionStoreConformance, LineageAwarePublicationRoundTripsAndLoadsGeneration) {
    auto& store = primary_store();
    auto publication = start_publication();
    attach_initial_lineage(publication);

    const auto parsed = ProgramTransitionPublication::parse(publication.serialize_canonical());
    ASSERT_TRUE(parsed.run_generation.has_value());
    ASSERT_TRUE(parsed.run_lineage.has_value());
    EXPECT_EQ(parsed.run_generation->id(), publication.run_generation->id());
    EXPECT_EQ(parsed.run_lineage->id(), publication.run_lineage->id());

    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, publication),
              ProgramTransitionPublishResult::Published);
    const auto lineage = store.load_lineage("owner-a", publication.run_lineage->lineage_id());
    ASSERT_TRUE(lineage.has_value());
    EXPECT_EQ(lineage->id(), publication.run_lineage->id());
    EXPECT_EQ(store.load_run_lineage("owner-a", publication.run_record.run_id())->id(),
              lineage->id());
    EXPECT_FALSE(store.load_run_lineage("owner-b", publication.run_record.run_id()));
    const auto generation = store.load_generation("owner-a", lineage->lineage_id(), 1);
    ASSERT_TRUE(generation.has_value());
    EXPECT_EQ(generation->id(), publication.run_generation->id());
    EXPECT_FALSE(store.load_lineage("owner-b", lineage->lineage_id()).has_value());
}

TEST_P(ProgramTransitionStoreConformance, LineageAwareRunCannotBypassHeadAccounting) {
    auto& store = primary_store();
    auto start = start_publication();
    attach_initial_lineage(start);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);

    auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                         ContinuationState::Completed);
    EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Conflict);

    attach_same_generation_lineage(terminal, *start.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.load_lineage("owner-a", start.run_lineage->lineage_id())->id(),
              terminal.run_lineage->id());
    EXPECT_EQ(store.load_lineage_head("owner-a", start.run_lineage->lineage_id(),
                                      start.run_lineage->id())
                  ->id(),
              start.run_lineage->id());
    EXPECT_EQ(store.load_lineage_head("owner-a", start.run_lineage->lineage_id(),
                                      terminal.run_lineage->id())
                  ->id(),
              terminal.run_lineage->id());
}

TEST_P(ProgramTransitionStoreConformance, LineageGenerationRejectsReceiptlessSuccessors) {
    auto& store = primary_store();
    auto source = start_publication();
    attach_initial_lineage(source);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source),
              ProgramTransitionPublishResult::Published);

    auto first = start_publication_for("run-2", digest('7'), digest('8'), budget(), 20);
    auto second = start_publication_for("run-3", digest('9'), digest('a'), budget(), 20);
    attach_successor_lineage(first, *source.run_lineage);
    attach_successor_lineage(second, *source.run_lineage);

    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, first),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, second),
              ProgramTransitionPublishResult::Conflict);

    const auto lineage = store.load_lineage("owner-a", source.run_lineage->lineage_id());
    ASSERT_TRUE(lineage.has_value());
    EXPECT_EQ(lineage->id(), source.run_lineage->id());
    EXPECT_EQ(lineage->active_generation(), 1U);
    EXPECT_EQ(lineage->active_generation_id(), source.run_generation->id());
    ASSERT_TRUE(store.load_generation("owner-a", lineage->lineage_id(), 1).has_value());
    EXPECT_FALSE(store.load_generation("owner-a", lineage->lineage_id(), 2).has_value());
    EXPECT_FALSE(store.load("owner-a", "run-2").has_value());
    EXPECT_FALSE(store.load("owner-a", "run-3").has_value());
}

// Two writers race to replace the same generation: exactly one successor is published.
TEST_P(ProgramTransitionStoreConformance, ExactCheckpointReplacementPublishesOneSuccessor) {
    auto& store = primary_store();
    const auto other = second_store();
    const auto boundary = publish_replacement_boundary(store);
    const auto lineage = store.load_run_lineage("owner-a", boundary.publication.run_record.run_id());
    ASSERT_TRUE(lineage);
    const auto predecessor =
        store.load_generation("owner-a", lineage->lineage_id(), lineage->active_generation());
    ASSERT_TRUE(predecessor);

    const auto input = json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}},
                            {"previous_run_id", "run-1"}};
    const auto successor_budget = program_replacement_remaining_budget(
        boundary.publication.run_record, *lineage, 40);
    auto first =
        start_publication_for("run-2", digest('7'), digest('8'), successor_budget, 40, input);
    auto second =
        start_publication_for("run-3", digest('9'), digest('a'), successor_budget, 40, input);
    attach_replacement_successor(first, *lineage, *predecessor,
                                 boundary.publication.run_record,
                                 boundary.completed_checkpoint);
    attach_replacement_successor(second, *lineage, *predecessor,
                                 boundary.publication.run_record,
                                 boundary.completed_checkpoint);

#if NEOGRAPH_BUILD_THREADS
    std::barrier ready(3);
    auto publish = [&](BlockingProgramTransitionStore& writer, ProgramTransitionPublication value) {
        ready.arrive_and_wait();
        return writer.compare_publish("owner-a", {}, 1, std::move(value));
    };
    auto first_result = std::async(std::launch::async, [&] { return publish(store, first); });
    auto second_result = std::async(std::launch::async, [&] { return publish(*other, second); });
    ready.arrive_and_wait();
    const auto a = first_result.get();
    const auto b = second_result.get();
#else
    // A build without threads has one thread: the two writers take turns, and the second one finds the lineage moved.
    const auto a = store.compare_publish("owner-a", {}, 1, first);
    const auto b = other->compare_publish("owner-a", {}, 1, second);
#endif
    EXPECT_TRUE((a == ProgramTransitionPublishResult::Published &&
                 b == ProgramTransitionPublishResult::Conflict) ||
                (b == ProgramTransitionPublishResult::Published &&
                 a == ProgramTransitionPublishResult::Conflict));

    const auto& winner = a == ProgramTransitionPublishResult::Published ? first : second;
    const auto& loser  = a == ProgramTransitionPublishResult::Published ? second : first;
    const auto current = store.load_lineage("owner-a", lineage->lineage_id());
    ASSERT_TRUE(current);
    EXPECT_EQ(current->active_generation(), 2U);
    EXPECT_EQ(current->active_generation_id(), winner.run_generation->id());
    EXPECT_EQ(current->remaining_budget(), successor_budget);
    EXPECT_TRUE(store.load("owner-a", winner.run_record.run_id()));
    EXPECT_FALSE(store.load("owner-a", loser.run_record.run_id()));
    const auto generation = store.load_generation("owner-a", lineage->lineage_id(), 2);
    ASSERT_TRUE(generation);
    ASSERT_TRUE(generation->replacement_receipt());
    EXPECT_EQ(generation->replacement_receipt()->checkpoint_entry_id(),
              boundary.completed_checkpoint.id());
    const auto parsed = ProgramRunGeneration::parse(generation->serialize_canonical());
    ASSERT_TRUE(parsed.replacement_receipt());
    EXPECT_EQ(parsed.id(), generation->id());
    EXPECT_EQ(parsed.replacement_receipt()->id(), generation->replacement_receipt()->id());
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, winner),
              ProgramTransitionPublishResult::AlreadyPresent);
}

TEST_P(ProgramTransitionStoreConformance, ReplacementAtomicallyTransfersContextAndUnresolvedHookOwnership) {
    auto& store = primary_store();
    const auto source_context = context_publication(1);
    const auto source_hook = pending_hook_outbox_entry();
    const auto boundary = publish_replacement_boundary(
        store, false, source_context, {source_hook});
    const auto lineage = store.load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(lineage);
    const auto predecessor = store.load_generation(
        "owner-a", lineage->lineage_id(), lineage->active_generation());
    ASSERT_TRUE(predecessor);

    const auto successor_budget = program_replacement_remaining_budget(
        boundary.publication.run_record, *lineage, 40);
    auto successor = start_publication_for(
        "run-2", digest('7'), digest('8'), successor_budget, 40,
        json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}},
             {"previous_run_id", "run-1"}});
    successor.context_publication =
        transferred_context_publication(source_context, "run-2");
    attach_replacement_successor(
        successor, *lineage, *predecessor, boundary.publication.run_record,
        boundary.completed_checkpoint, {source_context}, {source_hook});

    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, successor),
              ProgramTransitionPublishResult::Published);
    const auto effective = store.load_effective_runtime_state("owner-a", "run-2");
    ASSERT_TRUE(effective.transfer_receipt);
    ASSERT_EQ(effective.context_publications.size(), 1U);
    EXPECT_EQ(effective.context_publications.front().epoch.run_id(), "run-2");
    ASSERT_EQ(effective.inherited_hook_outbox_entries.size(), 1U);
    EXPECT_EQ(effective.inherited_hook_outbox_entries.front().id(), source_hook.id());
    EXPECT_EQ(effective.inherited_hook_outbox_entries.front().data().event.run_id(), "run-1");
    EXPECT_EQ(store.load_context_publications("owner-a", "run-1").front().epoch.id(),
              source_context.epoch.id());
    EXPECT_EQ(store.load_hook_outbox_entries("owner-a", "run-1").front().id(),
              source_hook.id());
}

TEST_P(ProgramTransitionStoreConformance, ReplacementRejectsTransferredContextAssemblyProvenanceDrift) {
    auto& store = primary_store();
    const auto source_context = context_publication(1);
    const auto boundary = publish_replacement_boundary(store, false, source_context);
    const auto lineage = store.load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(lineage);
    const auto predecessor = store.load_generation(
        "owner-a", lineage->lineage_id(), lineage->active_generation());
    ASSERT_TRUE(predecessor);

    auto successor = start_publication_for(
        "run-2", digest('7'), digest('8'),
        program_replacement_remaining_budget(boundary.publication.run_record, *lineage, 40),
        40, json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}},
                 {"previous_run_id", "run-1"}});
    auto transferred = transferred_context_publication(source_context, "run-2");
    ContextAssemblyReceiptData altered_receipt{
        transferred.epoch.id(), digest('c'),
        transferred.assembly_receipt.message_window_digest(),
        transferred.assembly_receipt.artifact_ids(),
        transferred.assembly_receipt.required_skill_artifact_ids(),
        transferred.assembly_receipt.raw_from_sequence(),
        transferred.assembly_receipt.raw_through_sequence(),
        transferred.assembly_receipt.estimated_input_tokens(),
        transferred.assembly_receipt.mandatory_input_tokens()};
    transferred.assembly_receipt = ContextAssemblyReceipt::create(
        std::move(altered_receipt), transferred.epoch, transferred.artifacts);
    successor.context_publication = std::move(transferred);
    attach_replacement_successor(
        successor, *lineage, *predecessor, boundary.publication.run_record,
        boundary.completed_checkpoint, {source_context});

    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, successor),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2"));
}

TEST_P(ProgramTransitionStoreConformance, ReplacementCarriesInheritedHookAcrossSuccessorChain) {
    auto& store = primary_store();
    const auto source_context = context_publication(1);
    const auto source_hook = pending_hook_outbox_entry();
    const auto first_boundary = publish_replacement_boundary(
        store, false, source_context, {source_hook});
    const auto first_lineage = store.load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(first_lineage);
    const auto first_generation = store.load_generation(
        "owner-a", first_lineage->lineage_id(), first_lineage->active_generation());
    ASSERT_TRUE(first_generation);

    auto second = start_publication_for(
        "run-2", digest('7'), digest('8'),
        program_replacement_remaining_budget(
            first_boundary.publication.run_record, *first_lineage, 40),
        40, json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}},
                 {"previous_run_id", "run-1"}});
    second.context_publication = transferred_context_publication(source_context, "run-2");
    attach_replacement_successor(
        second, *first_lineage, *first_generation,
        first_boundary.publication.run_record, first_boundary.completed_checkpoint,
        {source_context}, {source_hook});
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, second),
              ProgramTransitionPublishResult::Published);

    const json second_handoff{{"cursor", 9}, {"state", "ready"}};
    auto second_pending = javascript_command_publication(
        second, replacement_checkpoint_entry(1, false, second_handoff, digest('8')), 50);
    attach_same_generation_lineage(second_pending, *second.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", second.journal_record.id, 1, second_pending),
              ProgramTransitionPublishResult::Published);
    auto second_checkpoint = replacement_checkpoint_entry(2, true, second_handoff, digest('8'));
    auto second_boundary = javascript_command_publication(
        second_pending, second_checkpoint, 60);
    attach_same_generation_lineage(second_boundary, *second_pending.run_lineage);
    ASSERT_EQ(store.compare_publish(
                  "owner-a", second_pending.journal_record.id, 1, second_boundary),
              ProgramTransitionPublishResult::Published);

    const auto second_lineage = store.load_run_lineage("owner-a", "run-2");
    ASSERT_TRUE(second_lineage);
    const auto second_generation = store.load_generation(
        "owner-a", second_lineage->lineage_id(), second_lineage->active_generation());
    ASSERT_TRUE(second_generation);
    auto third = start_publication_for(
        "run-3", digest('9'), digest('a'),
        program_replacement_remaining_budget(second_boundary.run_record, *second_lineage, 70),
        70, json{{"handoff", second_handoff}, {"previous_run_id", "run-2"}});
    third.context_publication = transferred_context_publication(
        *second.context_publication, "run-3");
    attach_replacement_successor(
        third, *second_lineage, *second_generation, second_boundary.run_record,
        second_checkpoint, {*second.context_publication});
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, third),
              ProgramTransitionPublishResult::Published);

    const auto effective = store.load_effective_runtime_state("owner-a", "run-3");
    ASSERT_EQ(effective.inherited_hook_outbox_entries.size(), 1U);
    EXPECT_EQ(effective.inherited_hook_outbox_entries.front().id(), source_hook.id());
    EXPECT_EQ(effective.inherited_hook_outbox_entries.front().data().event.run_id(), "run-1");
}

TEST_P(ProgramTransitionStoreConformance, ReplacementCannotOmitRequiredRuntimeStateTransfer) {
    auto& store = primary_store();
    const auto source_context = context_publication(1);
    const auto source_hook = pending_hook_outbox_entry();
    const auto boundary = publish_replacement_boundary(
        store, false, source_context, {source_hook});
    const auto lineage = store.load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(lineage);
    const auto predecessor = store.load_generation(
        "owner-a", lineage->lineage_id(), lineage->active_generation());
    ASSERT_TRUE(predecessor);
    auto successor = start_publication_for(
        "run-2", digest('7'), digest('8'),
        program_replacement_remaining_budget(boundary.publication.run_record, *lineage, 40),
        40, json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}},
                 {"previous_run_id", "run-1"}});
    attach_replacement_successor(successor, *lineage, *predecessor,
                                 boundary.publication.run_record,
                                 boundary.completed_checkpoint);
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, successor),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2"));
    EXPECT_EQ(store.load_lineage("owner-a", lineage->lineage_id())->id(), lineage->id());
}

TEST(ProgramTransitionStoreTest, RuntimeStateTransferFaultLeavesSourceAsOnlyOwner) {
    for (const auto fault : {ProgramTransitionFaultPoint::AfterContextSnapshot,
                             ProgramTransitionFaultPoint::AfterLineageSnapshot,
                             ProgramTransitionFaultPoint::BeforeCommit}) {
        OwnedTransitionStore<InMemoryProgramTransitionStore> store;
        const auto source_context = context_publication(1);
        const auto source_hook = pending_hook_outbox_entry();
        const auto boundary = publish_replacement_boundary(
            store, false, source_context, {source_hook});
        const auto lineage = store.load_run_lineage("owner-a", "run-1");
        ASSERT_TRUE(lineage);
        const auto predecessor = store.load_generation(
            "owner-a", lineage->lineage_id(), lineage->active_generation());
        ASSERT_TRUE(predecessor);
        auto successor = start_publication_for(
            "run-2", digest('7'), digest('8'),
            program_replacement_remaining_budget(boundary.publication.run_record, *lineage, 40),
            40, json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}},
                     {"previous_run_id", "run-1"}});
        successor.context_publication =
            transferred_context_publication(source_context, "run-2");
        attach_replacement_successor(
            successor, *lineage, *predecessor, boundary.publication.run_record,
            boundary.completed_checkpoint, {source_context}, {source_hook});

        store.store().fail_next_publication_for_testing(fault);
        EXPECT_THROW((void)store.compare_publish("owner-a", {}, 1, successor), std::runtime_error);
        EXPECT_FALSE(store.load("owner-a", "run-2"));
        EXPECT_EQ(store.load_lineage("owner-a", lineage->lineage_id())->id(), lineage->id());
        EXPECT_EQ(store.load_context_publications("owner-a", "run-1").front().epoch.id(),
                  source_context.epoch.id());
        EXPECT_EQ(store.load_hook_outbox_entries("owner-a", "run-1").front().id(),
                  source_hook.id());
    }
}

TEST_P(ProgramTransitionStoreConformance, HistoricalReplacementInspectionRevalidatesAtoBtoC) {
    auto& store = primary_store();
    const auto first_boundary = publish_replacement_boundary(store);
    const auto first_lineage = store.load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(first_lineage);
    const auto first_generation = store.load_generation(
        "owner-a", first_lineage->lineage_id(), 1);
    ASSERT_TRUE(first_generation);

    const json second_handoff{{"cursor", 9}, {"state", "ready"}};
    const auto second_budget = program_replacement_remaining_budget(
        first_boundary.publication.run_record, *first_lineage, 40);
    auto second = start_publication_for(
        "run-2", digest('7'), digest('8'), second_budget, 40,
        json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}},
             {"previous_run_id", "run-1"}});
    attach_replacement_successor(second, *first_lineage, *first_generation,
                                 first_boundary.publication.run_record,
                                 first_boundary.completed_checkpoint);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, second),
              ProgramTransitionPublishResult::Published);

    auto second_pending = javascript_command_publication(
        second, replacement_checkpoint_entry(1, false, second_handoff, digest('8')), 50);
    attach_same_generation_lineage(second_pending, *second.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", second.journal_record.id, 1, second_pending),
              ProgramTransitionPublishResult::Published);
    auto second_checkpoint = replacement_checkpoint_entry(2, true, second_handoff, digest('8'));
    auto second_boundary = javascript_command_publication(
        second_pending, second_checkpoint, 60);
    attach_same_generation_lineage(second_boundary, *second_pending.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", second_pending.journal_record.id,
                                    1, second_boundary),
              ProgramTransitionPublishResult::Published);

    const auto second_lineage = store.load_run_lineage("owner-a", "run-2");
    ASSERT_TRUE(second_lineage);
    const auto second_generation = store.load_generation(
        "owner-a", second_lineage->lineage_id(), 2);
    ASSERT_TRUE(second_generation);
    const auto third_budget = program_replacement_remaining_budget(
        second_boundary.run_record, *second_lineage, 70);
    auto third = start_publication_for(
        "run-3", digest('9'), digest('a'), third_budget, 70,
        json{{"handoff", second_handoff}, {"previous_run_id", "run-2"}});
    attach_replacement_successor(third, *second_lineage, *second_generation,
                                 second_boundary.run_record, second_checkpoint);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, third),
              ProgramTransitionPublishResult::Published);

    const auto chain = inspect_program_replacement_chain(store, "owner-a", "run-1");
    EXPECT_EQ(chain.anchor().active_generation(), 3U);
    ASSERT_EQ(chain.generations().size(), 3U);
    ASSERT_EQ(chain.replacements().size(), 2U);
    EXPECT_EQ(chain.replacements()[0].source_run().run_id(), "run-1");
    EXPECT_EQ(chain.replacements()[0].target_generation().run_id(), "run-2");
    EXPECT_EQ(chain.replacements()[1].source_run().run_id(), "run-2");
    EXPECT_EQ(chain.replacements()[1].target_generation().run_id(), "run-3");
    EXPECT_EQ(chain.replacements()[0].target_initial_publication().run_record.id(),
              second.run_record.id());
    EXPECT_NE(chain.replacements()[0].target_initial_publication().run_record.id(),
              second_boundary.run_record.id());

    const auto from_middle = inspect_program_replacement_chain(store, "owner-a", "run-2");
    const auto from_active = inspect_program_replacement_chain(store, "owner-a", "run-3");
    EXPECT_EQ(from_middle.anchor().id(), chain.anchor().id());
    EXPECT_EQ(from_active.anchor().id(), chain.anchor().id());
    EXPECT_THROW((void)inspect_program_replacement_chain(store, "owner-b", "run-2"),
                 std::invalid_argument);
}

TEST_P(ProgramTransitionStoreConformance, ReplacementReceiptRejectsWrongHandoffWithoutMutation) {
    auto& store = primary_store();
    const auto boundary = publish_replacement_boundary(store);
    const auto lineage = store.load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(lineage);
    const auto predecessor = store.load_generation("owner-a", lineage->lineage_id(), 1);
    ASSERT_TRUE(predecessor);

    const auto successor_budget = program_replacement_remaining_budget(
        boundary.publication.run_record, *lineage, 40);
    auto target = start_publication_for(
        "run-2", digest('7'), digest('8'), successor_budget, 40,
        json{{"handoff", json{{"cursor", 8}, {"state", "wrong"}}},
             {"previous_run_id", "run-1"}});
    attach_replacement_successor(target, *lineage, *predecessor,
                                 boundary.publication.run_record,
                                 boundary.completed_checkpoint);
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, target),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2"));
    EXPECT_EQ(store.load_lineage("owner-a", lineage->lineage_id())->id(), lineage->id());
}

TEST_P(ProgramTransitionStoreConformance, ReplacementReceiptRejectsRetargetedInitialSnapshot) {
    auto& store = primary_store();
    const auto boundary = publish_replacement_boundary(store);
    const auto lineage = store.load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(lineage);
    const auto predecessor = store.load_generation("owner-a", lineage->lineage_id(), 1);
    ASSERT_TRUE(predecessor);
    const auto successor_budget = program_replacement_remaining_budget(
        boundary.publication.run_record, *lineage, 40);
    auto target = start_publication_for(
        "run-2", digest('7'), digest('8'), successor_budget, 40,
        json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}},
             {"previous_run_id", "run-1"}});
    attach_replacement_successor(target, *lineage, *predecessor,
                                 boundary.publication.run_record,
                                 boundary.completed_checkpoint);

    auto retargeted_data = copy_run_record_data(target.run_record);
    retargeted_data.binding_fingerprint = digest('b');
    target.run_record = ProgramRunRecord::create(std::move(retargeted_data));
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        target.run_record.owner_scope(), lineage->lineage_id(), 2, target.run_record.run_id(),
        target.run_record.program_version_id(), target.run_record.bundle_id(),
        target.run_record.id(), target.run_record.journal_head(), predecessor->id(),
        target.run_record.created_at_ms(), target.run_record.child_depth(),
        target.run_generation->replacement_receipt()});
    target.run_generation = generation;
    target.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        lineage->owner_scope(), lineage->lineage_id(), lineage->root_run_id(), 2,
        generation.id(), target.run_record.id(), target.run_record.journal_head(),
        successor_budget, RunBudget{}, lineage->id(), lineage->created_at_ms(),
        target.run_record.updated_at_ms(), lineage->committed_descendant_budget()});

    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, target),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2"));
    EXPECT_EQ(store.load_lineage("owner-a", lineage->lineage_id())->id(), lineage->id());
}

TEST_P(ProgramTransitionStoreConformance, RecordedReplaySourceCannotPublishLiveReplacement) {
    auto& store = primary_store();
    const auto boundary = publish_replacement_boundary(store, true);
    const auto lineage = store.load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(lineage);
    const auto predecessor = store.load_generation("owner-a", lineage->lineage_id(), 1);
    ASSERT_TRUE(predecessor);
    const auto successor_budget = program_replacement_remaining_budget(
        boundary.publication.run_record, *lineage, 40);
    auto target = start_publication_for(
        "run-2", digest('7'), digest('8'), successor_budget, 40,
        json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}},
             {"previous_run_id", "run-1"}});
    attach_replacement_successor(target, *lineage, *predecessor,
                                 boundary.publication.run_record,
                                 boundary.completed_checkpoint);

    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, target),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2"));
    EXPECT_EQ(store.load_lineage("owner-a", lineage->lineage_id())->id(), lineage->id());
}

TEST_P(ProgramTransitionStoreConformance, LineageSuccessorCannotReplenishBudget) {
    auto& store = primary_store();
    auto source = start_publication();
    attach_initial_lineage(source);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source),
              ProgramTransitionPublishResult::Published);

    auto replenished_budget = budget();
    ++replenished_budget.max_dynamic_compiles;
    auto target = start_publication_for("run-2", digest('7'), digest('8'), replenished_budget, 20);
    attach_successor_lineage(target, *source.run_lineage);
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, target),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2").has_value());
    EXPECT_EQ(store.load_lineage("owner-a", source.run_lineage->lineage_id())->id(),
              source.run_lineage->id());
}

TEST_P(ProgramTransitionStoreConformance, LineageCannotMoveRunsWithoutSuccessorGeneration) {
    auto& store = primary_store();
    auto source = start_publication();
    attach_initial_lineage(source);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source),
              ProgramTransitionPublishResult::Published);

    auto target = start_publication_for("run-2", digest('7'), digest('8'), budget(), 20);
    attach_same_generation_lineage(target, *source.run_lineage);
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, target),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-2").has_value());
    EXPECT_EQ(store.load_lineage("owner-a", source.run_lineage->lineage_id())->id(),
              source.run_lineage->id());
}

TEST_P(ProgramTransitionStoreConformance, LegacyRunCanAdoptLineageWithoutRenewingBudget) {
    auto& store = primary_store();
    const auto legacy = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, legacy),
              ProgramTransitionPublishResult::Published);

    auto terminal = terminal_publication(legacy, ProgramTerminalStatus::Completed,
                                         ContinuationState::Completed);
    attach_initial_lineage(terminal);
    ASSERT_EQ(store.compare_publish("owner-a", legacy.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Published);
    const auto lineage = store.load_lineage("owner-a", terminal.run_lineage->lineage_id());
    ASSERT_TRUE(lineage.has_value());
    EXPECT_EQ(lineage->remaining_budget(), terminal.journal_record.remaining_budget);
    EXPECT_EQ(store.load_generation("owner-a", lineage->lineage_id(), 1)->initial_run_record_id(),
              terminal.run_record.id());

    auto bypass = terminal_publication(legacy, ProgramTerminalStatus::Failed,
                                       ContinuationState::Failed, 21);
    EXPECT_EQ(store.compare_publish("owner-a", legacy.journal_record.id, 1, bypass),
              ProgramTransitionPublishResult::Conflict);
}

TEST_P(ProgramTransitionStoreConformance, LegacyRunTakenOverBeforeAdoptingLineageVerifiesAndReadsHistory) {
    auto& store = primary_store();
    const auto legacy = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, legacy),
              ProgramTransitionPublishResult::Published);

    ASSERT_EQ(store.compare_publish_takeover("owner-a", "run-1", legacy.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    const auto taken_head = store.load_run_publication_head("owner-a", "run-1");
    ASSERT_TRUE(taken_head.has_value());
    EXPECT_EQ(taken_head->run_record.continuation().fence, 2U);

    ProgramTransitionPublication taken_base{taken_head->run_record, taken_head->journal_record};
    auto adopted = javascript_command_publication(taken_base, javascript_command_entry(1, false), 20);
    attach_initial_lineage(adopted);
    ASSERT_EQ(store.compare_publish("owner-a", taken_head->journal_record.id, 2, adopted),
              ProgramTransitionPublishResult::Published);

    EXPECT_NO_THROW(store.verify_stored_history("owner-a", "run-1"));
    EXPECT_EQ(store.load_events("owner-a", "run-1", 0).size(), 1U);
    EXPECT_EQ(store.load_javascript_commands("owner-a", "run-1", 0).size(), 1U);
    EXPECT_TRUE(store.load_context_publications("owner-a", "run-1", 0).empty());
    const auto lineage = store.load_lineage("owner-a", adopted.run_lineage->lineage_id());
    ASSERT_TRUE(lineage.has_value());
    EXPECT_EQ(lineage->id(), adopted.run_lineage->id());
    const auto generation = store.load_generation("owner-a", lineage->lineage_id(), 1);
    ASSERT_TRUE(generation.has_value());
    EXPECT_EQ(generation->initial_run_record_id(), adopted.run_record.id());

    ASSERT_EQ(store.compare_publish_takeover("owner-a", "run-1", adopted.journal_record.id, 2),
              ProgramTransitionPublishResult::Published);
    const auto second_head = store.latest("owner-a", "run-1");
    ASSERT_TRUE(second_head.has_value());
    EXPECT_NO_THROW(store.verify_stored_history("owner-a", "run-1"));
    EXPECT_EQ(store.load_events("owner-a", "run-1", 0).size(), 1U);
    const auto post_takeover_lineage = store.load_lineage("owner-a", lineage->lineage_id());
    ASSERT_TRUE(post_takeover_lineage.has_value());
    EXPECT_EQ(post_takeover_lineage->active_journal_head(), second_head->id);
}

TEST_P(ProgramTransitionStoreConformance, TerminalResultCannotPublishWithoutTerminalOutbox) {
    auto& store = primary_store();
    auto                           start = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);
    auto terminal =
        terminal_publication(start, ProgramTerminalStatus::Completed, ContinuationState::Completed);
    terminal.events.clear();
    EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Conflict);
    auto visible = store.load("owner-a", "run-1");

    ASSERT_TRUE(visible);
    EXPECT_FALSE(visible->terminal_result());
    EXPECT_EQ(store.load_events("owner-a", "run-1").size(), 1U);
}

// ---------------------------------------------------------------------------
// Child relation rows (#661): the contract of the relation operations on every backend.
// ---------------------------------------------------------------------------
namespace {
RunBudget relation_parent_budget() { return {100000, 1000, 1000, 4, 100, 100, 4, 3, 8}; }
RunBudget relation_child_grant() { return {100, 10, 10, 1, 5, 5, 0, 0, 0}; }
// What one such child keeps charged to the parent for good: no concurrency lease, one child for itself.
RunBudget relation_child_reservation() { return {100, 10, 10, 0, 5, 5, 0, 0, 1}; }

ProgramTransitionPublication relation_parent_start() {
    return start_publication_for("run-1", digest('1'), digest('2'), relation_parent_budget(), 10);
}

ProgramChildRecord relation_child(std::string id = "child-1",
                                  ProgramChildState state = ProgramChildState::Publishing,
                                  RunBudget grant = relation_child_grant(),
                                  std::string trace = "child-trace") {
    return ProgramChildRecord{
        std::move(id), digest('7'), "link-receipt",
        ProgramPersistedInvocation{{{"child", true}}, grant, std::move(trace), "run-1", 1}, state};
}

ProgramResult relation_child_result(const std::string& child_id,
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
    if (status == ProgramTerminalStatus::Interrupted) {
        const auto pending = pending_effect();
        data.interrupt     = ProgramInterrupt{"main", pending.core_interrupt_value(), std::nullopt, pending};
    }
    return ProgramResult::create(std::move(data));
}

// A child's pause: its row stays open (Dispatched) and carries the Interrupted result of `result_run_id` (the child's
// own run unless one is named).
ProgramChildRecord relation_child_paused(const ProgramChildRecord& before, std::string result_run_id = {}) {
    auto next            = before;
    next.state           = ProgramChildState::Dispatched;
    next.terminal_result = relation_child_result(result_run_id.empty() ? before.child_run_id : result_run_id,
                                                 ProgramTerminalStatus::Interrupted);
    return next;
}

ProgramChildRecord relation_child_after(const ProgramChildRecord& before, ProgramChildState state,
                                        ProgramTerminalStatus status = ProgramTerminalStatus::Completed) {
    auto next = before;
    next.state = state;
    if (state == ProgramChildState::Completed || state == ProgramChildState::Cancelled)
        next.terminal_result = relation_child_result(before.child_run_id, status);
    return next;
}

// An ordinary publication of the parent: it changes nothing but the journal head.
ProgramTransitionPublication relation_running_publication(const ProgramTransitionPublication& previous,
                                                          std::int64_t                        time,
                                                          std::optional<RunBudget>            remaining = std::nullopt) {
    auto journal = ProgramJournalRecord::create({previous.journal_record.id,
                                                 "run-1",
                                                 digest('1'),
                                                 digest('2'),
                                                 previous.journal_record.sequence + 1,
                                                 {"root", ContinuationState::Running, 1},
                                                 remaining ? *remaining : previous.journal_record.remaining_budget,
                                                 {},
                                                 std::nullopt,
                                                 time});
    auto data              = copy_run_record_data(previous.run_record);
    data.continuation      = journal.continuation;
    data.remaining_budget  = journal.remaining_budget;
    data.journal_head      = journal.id;
    data.updated_at_ms     = time;
    return {ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
}

ProgramChildRelationPart epoch_guard(std::uint64_t epoch) {
    ProgramChildRelationPart part;
    part.expected_epoch = epoch;
    return part;
}

// The first publication of a child run of "run-1".
ProgramTransitionPublication relation_child_start(const std::string& child_id,
                                                  RunBudget          grant = relation_child_grant()) {
    auto journal = ProgramJournalRecord::create({{},
                                                 child_id,
                                                 digest('5'),
                                                 digest('6'),
                                                 1,
                                                 {"root", ContinuationState::Running, 1},
                                                 grant,
                                                 {},
                                                 std::nullopt,
                                                 20});
    RunInvocation invocation;
    invocation.owner_scope        = "owner-a";
    invocation.agent_id           = "agent-a";
    invocation.program_version_id = digest('5');
    invocation.run_id             = child_id;
    invocation.parent_run_id      = "run-1";
    invocation.budget             = grant;
    invocation.input              = json{{"child", true}};
    invocation.message_sequence   = 1;
    invocation.idempotency_key    = "idem-" + child_id;
    invocation.correlation_id     = "child-trace";

    ProgramRunRecordData data;
    data.owner_scope         = "owner-a";
    data.run_id              = child_id;
    data.program_version_id  = digest('5');
    data.bundle_id           = digest('6');
    data.binding_fingerprint = digest('3');
    data.invocation          = std::move(invocation);
    data.child_depth         = 1;
    data.continuation        = journal.continuation;
    data.remaining_budget    = grant;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = 20;
    data.updated_at_ms       = 20;
    auto run                 = ProgramRunRecord::create(std::move(data));

    ProgramEvent started;
    started.sequence           = 1;
    started.timestamp_ms       = 20;
    started.run_id             = child_id;
    started.program_version_id = digest('5');
    started.bundle_id          = digest('6');
    started.operation_id       = "root";
    started.core_generation_id = digest('4');
    started.core_run_id        = program_root_core_thread_id(child_id, digest('4'));
    started.trace_id           = "child-trace";
    started.kind               = ProgramEventKind::Started;
    started.payload            = ProgramStartedEvent{grant};
    started.attempt            = 1;
    return {std::move(run), std::move(journal), {ProgramEvent::create(std::move(started))}, {}};
}

ProgramTransitionPublication relation_spawn_publication(const std::string& child_id, std::uint64_t parent_fence,
                                                        ProgramChildState state = ProgramChildState::Dispatched,
                                                        RunBudget grant = relation_child_grant()) {
    auto publication = relation_child_start(child_id, grant);
    ProgramChildRelationPart part;
    part.spawn = ProgramChildRelationSpawn{"run-1", parent_fence,
                                           relation_child(child_id, state, grant)};
    publication.child_relations = std::move(part);
    return publication;
}

// The child's terminal publication: Completed, with its result.
ProgramTransitionPublication relation_child_terminal(const ProgramTransitionPublication& start,
                                                     const std::string& child_id) {
    const auto result = relation_child_result(child_id);
    const auto cp = *result.checkpoint();
    auto journal = ProgramJournalRecord::create({start.journal_record.id,
                                                 child_id,
                                                 digest('5'),
                                                 digest('6'),
                                                 2,
                                                 {"root", ContinuationState::Completed, 1},
                                                 relation_child_grant(),
                                                 {},
                                                 cp,
                                                 30});
    auto data              = copy_run_record_data(start.run_record);
    data.continuation      = journal.continuation;
    data.remaining_budget  = journal.remaining_budget;
    data.exact_checkpoint  = cp;
    data.terminal_result   = result;
    data.journal_head      = journal.id;
    data.event_sequence    = 2;
    data.updated_at_ms     = 30;
    ProgramEvent terminal;
    terminal.sequence           = 2;
    terminal.timestamp_ms       = 30;
    terminal.run_id             = child_id;
    terminal.program_version_id = digest('5');
    terminal.bundle_id          = digest('6');
    terminal.operation_id       = "root";
    terminal.core_generation_id = digest('4');
    terminal.core_run_id        = program_root_core_thread_id(child_id, digest('4'));
    terminal.trace_id           = "child-trace";
    terminal.kind               = ProgramEventKind::Terminal;
    terminal.payload            = ProgramTerminalEvent{ProgramTerminalStatus::Completed};
    terminal.attempt            = 1;
    return {ProgramRunRecord::create(std::move(data)), std::move(journal),
            {ProgramEvent::create(std::move(terminal))}, {}};
}

void expect_refused(const ProgramChildRelationOutcome& outcome, ProgramChildRelationRefusal refusal) {
    EXPECT_EQ(outcome.status, ProgramChildRelationStatus::Refused);
    EXPECT_EQ(outcome.refusal, refusal) << "refused as " << to_string(outcome.refusal);
}
}  // namespace

TEST_P(ProgramTransitionStoreConformance, ChildRelationInsertCountsTheRowAndTheBudget) {
    auto& store = primary_store();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, relation_parent_start()),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(store.load_child_relation_head("owner-a", "run-1").has_value());
    EXPECT_TRUE(store.load_child_relations("owner-a", "run-1").empty());

    const auto first = store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-1"));
    ASSERT_EQ(first.status, ProgramChildRelationStatus::Applied);
    ASSERT_TRUE(first.relation && first.head);
    EXPECT_EQ(first.relation->ordinal(), 0U);
    EXPECT_EQ(first.relation->row_version(), 1U);
    EXPECT_EQ(first.head->epoch(), 1U);
    EXPECT_EQ(first.head->count(), 1U);
    EXPECT_EQ(first.head->open_count(), 1U);
    EXPECT_EQ(first.head->committed_budget(), relation_child_reservation());
    EXPECT_FALSE(first.head->closed());

    const auto second =
        store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-2", ProgramChildState::Dispatched));
    ASSERT_EQ(second.status, ProgramChildRelationStatus::Applied);
    EXPECT_EQ(second.relation->ordinal(), 1U);
    EXPECT_EQ(second.head->epoch(), 2U);
    EXPECT_EQ(second.head->count(), 2U);
    EXPECT_EQ(second.head->committed_budget().max_total_children, 2U);
    EXPECT_EQ(second.head->committed_budget().wall_time_ms, 200U);

    const auto head = store.load_child_relation_head("owner-a", "run-1");
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->id(), second.head->id());
    const auto rows = store.load_child_relations("owner-a", "run-1");
    ASSERT_EQ(rows.size(), 2U);
    EXPECT_EQ(rows[0].child_run_id(), "child-1");
    EXPECT_EQ(rows[1].child_run_id(), "child-2");
    const auto one = store.load_child_relation("owner-a", "run-1", "child-2");
    ASSERT_TRUE(one.has_value());
    EXPECT_EQ(one->id(), second.relation->id());
    EXPECT_EQ(one->child().state, ProgramChildState::Dispatched);
    EXPECT_FALSE(store.load_child_relation("owner-a", "run-1", "child-3").has_value());
    // Other owners and other parents see nothing.
    EXPECT_FALSE(store.load_child_relation("owner-b", "run-1", "child-1").has_value());
    EXPECT_FALSE(store.load_child_relation_head("owner-a", "run-2").has_value());
    // Rows round-trip through their stored text.
    EXPECT_EQ(ProgramChildRelation::parse(one->serialize_canonical()).id(), one->id());
    EXPECT_EQ(ProgramChildRelationHead::parse(head->serialize_canonical()).id(), head->id());
}

TEST_P(ProgramTransitionStoreConformance, ChildRelationInsertRepeatIsAlreadyPresentAndIdentityIsFixed) {
    auto& store = primary_store();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, relation_parent_start()),
              ProgramTransitionPublishResult::Published);
    const auto first = store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-1"));
    ASSERT_EQ(first.status, ProgramChildRelationStatus::Applied);

    const auto repeat = store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-1"));
    EXPECT_EQ(repeat.status, ProgramChildRelationStatus::AlreadyPresent);
    ASSERT_TRUE(repeat.relation && repeat.head);
    EXPECT_EQ(repeat.relation->id(), first.relation->id());
    EXPECT_EQ(repeat.head->id(), first.head->id());

    // The same child id with another trace is another child: refused, nothing changes.
    expect_refused(store.insert_child_relation("owner-a", "run-1", 1,
                                               relation_child("child-1", ProgramChildState::Publishing,
                                                              relation_child_grant(), "other-trace")),
                   ProgramChildRelationRefusal::RowConflict);
    EXPECT_EQ(store.load_child_relation_head("owner-a", "run-1")->id(), first.head->id());
    EXPECT_EQ(store.load_child_relation("owner-a", "run-1", "child-1")->id(), first.relation->id());
}

TEST_P(ProgramTransitionStoreConformance, ChildRelationInsertRefusalsChangeNothing) {
    auto& store = primary_store();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, relation_parent_start()),
              ProgramTransitionPublishResult::Published);
    const auto nothing_stored = [&] {
        EXPECT_FALSE(store.load_child_relation_head("owner-a", "run-1").has_value());
        EXPECT_TRUE(store.load_child_relations("owner-a", "run-1").empty());
    };

    // A writer that does not hold the parent's fence.
    expect_refused(store.insert_child_relation("owner-a", "run-1", 2, relation_child()),
                   ProgramChildRelationRefusal::FenceMismatch);
    // A parent that is not stored.
    expect_refused(store.insert_child_relation("owner-a", "run-9", 1, relation_child()),
                   ProgramChildRelationRefusal::ParentAbsent);
    // A row is inserted before the child ends: not in a terminal state, not with a result.
    expect_refused(store.insert_child_relation(
                       "owner-a", "run-1", 1,
                       relation_child_after(relation_child(), ProgramChildState::Completed)),
                   ProgramChildRelationRefusal::Invalid);
    // A child of another depth or another parent does not bind this parent.
    auto deeper = relation_child();
    deeper.invocation.child_depth = 2;
    expect_refused(store.insert_child_relation("owner-a", "run-1", 1, deeper),
                   ProgramChildRelationRefusal::Invalid);
    auto stranger = relation_child();
    stranger.invocation.parent_run_id = "run-7";
    expect_refused(store.insert_child_relation("owner-a", "run-1", 1, stranger),
                   ProgramChildRelationRefusal::Invalid);
    // A grant that does not fit the parent's remainder, or its child count.
    auto too_long = relation_child_grant();
    too_long.wall_time_ms = relation_parent_budget().wall_time_ms + 1;
    expect_refused(store.insert_child_relation(
                       "owner-a", "run-1", 1,
                       relation_child("child-1", ProgramChildState::Publishing, too_long)),
                   ProgramChildRelationRefusal::BudgetExceeded);
    auto too_many = relation_child_grant();
    too_many.max_total_children = relation_parent_budget().max_total_children;
    expect_refused(store.insert_child_relation(
                       "owner-a", "run-1", 1,
                       relation_child("child-1", ProgramChildState::Publishing, too_many)),
                   ProgramChildRelationRefusal::BudgetExceeded);
    nothing_stored();
}

TEST_P(ProgramTransitionStoreConformance, ChildRelationAggregateBoundsTheSumOfTheChildren) {
    auto& store = primary_store();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, relation_parent_start()),
              ProgramTransitionPublishResult::Published);
    auto grant = relation_child_grant();
    grant.wall_time_ms = relation_parent_budget().wall_time_ms * 2 / 5;  // 40% of the parent's wall time
    for (const char* id : {"child-1", "child-2"})
        ASSERT_EQ(store.insert_child_relation("owner-a", "run-1", 1,
                                              relation_child(id, ProgramChildState::Publishing, grant))
                      .status,
                  ProgramChildRelationStatus::Applied);
    const auto before = store.load_child_relation_head("owner-a", "run-1");
    ASSERT_TRUE(before.has_value());
    // The third would commit 120% of the parent's wall time.
    expect_refused(store.insert_child_relation("owner-a", "run-1", 1,
                                               relation_child("child-3", ProgramChildState::Publishing, grant)),
                   ProgramChildRelationRefusal::BudgetExceeded);
    EXPECT_EQ(store.load_child_relation_head("owner-a", "run-1")->id(), before->id());
    EXPECT_EQ(store.load_child_relations("owner-a", "run-1").size(), 2U);
    // A smaller child still fits.
    EXPECT_EQ(store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-4")).status,
              ProgramChildRelationStatus::Applied);
}

// Spawn c1, validate a spend, spawn c2, publish the spend: a spend counts the children granted up to its own commit.
TEST_P(ProgramTransitionStoreConformance, ChildRelationSpendIsCheckedAgainstTheChildrenGrantedBeforeItsCommit) {
    auto& store = primary_store();
    const auto start = relation_parent_start();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-1")).status,
              ProgramChildRelationStatus::Applied);

    // The spend leaves room for one child's permanent share only (one child unit), which is all it saw.
    auto leaves_one = relation_parent_budget();
    leaves_one.max_total_children = 1;
    const auto spend = relation_running_publication(start, 20, leaves_one);
    // The second child is granted after the spend was built and before it commits.
    ASSERT_EQ(store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-2")).status,
              ProgramChildRelationStatus::Applied);
    EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, spend),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.latest("owner-a", "run-1")->id, start.journal_record.id);

    // A spend that leaves room for both children commits, and then no third child fits.
    auto leaves_two = relation_parent_budget();
    leaves_two.max_total_children = 2;
    const auto fitting = relation_running_publication(start, 21, leaves_two);
    EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, fitting),
              ProgramTransitionPublishResult::Published);
    expect_refused(store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-3")),
                   ProgramChildRelationRefusal::BudgetExceeded);

    // A publication that spends nothing does not read the children: it commits whatever they hold.
    EXPECT_EQ(store.compare_publish("owner-a", fitting.journal_record.id, 1,
                                    relation_running_publication(fitting, 22)),
              ProgramTransitionPublishResult::Published);
}

TEST_P(ProgramTransitionStoreConformance, ChildRelationInsertDoesNotRestoreInflightProgramOperations) {
    using neograph::program::detail::transition::child_relation_insert_admits;
    const RunBudget zero_rem{0, 0, 0, 1, 0, 0, 0, 1, 1};
    const RunBudget inflight_op{100, 10, 10, 0, 1, 5, 0, 0, 0};
    EXPECT_FALSE(
        child_relation_insert_admits(zero_rem, inflight_op, RunBudget{}, RunBudget{100, 10, 10, 1, 1, 5, 0, 0, 0})
            .has_value());
    EXPECT_TRUE(
        child_relation_insert_admits(zero_rem, inflight_op, RunBudget{}, RunBudget{100, 10, 10, 1, 0, 5, 0, 0, 0})
            .has_value());

    auto&           store = primary_store();
    const RunBudget parent_budget{1000, 100, 100, 2, 1, 20, 0, 2, 2};
    const auto      start = start_publication_for("run-1", digest('1'), digest('2'), parent_budget, 10);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);

    const RunBudget avail_no_op{0, 0, 0, 2, 0, 0, 0, 2, 2};
    const RunBudget inflight_with_op{1000, 100, 100, 0, 1, 20, 0, 0, 0};
    const auto      pending = javascript_command_publication(
        start, javascript_command_entry(1, false), 20, avail_no_op, inflight_with_op);
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, pending),
              ProgramTransitionPublishResult::Published);
    expect_refused(store.insert_child_relation(
                       "owner-a", "run-1", 1,
                       relation_child("child-1", ProgramChildState::Publishing, RunBudget{100, 10, 10, 1, 1, 5, 0, 0, 0})),
                   ProgramChildRelationRefusal::BudgetExceeded);
    EXPECT_FALSE(store.load_child_relation_head("owner-a", "run-1").has_value());

    // Non-operation in-flight capacity (clock, tokens, money, Core steps) remains restorable when an operation remains.
    const auto start2 = start_publication_for("run-2", digest('1'), digest('2'), parent_budget, 10);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start2), ProgramTransitionPublishResult::Published);
    const RunBudget avail_with_op{0, 0, 0, 2, 1, 0, 0, 2, 2};
    const RunBudget inflight_non_op{1000, 100, 100, 0, 0, 20, 0, 0, 0};
    const auto      pending2 = javascript_command_publication(
        start2, javascript_command_entry(1, false), 20, avail_with_op, inflight_non_op);
    ASSERT_EQ(store.compare_publish("owner-a", start2.journal_record.id, 1, pending2),
              ProgramTransitionPublishResult::Published);
    auto child2                        = relation_child("child-2", ProgramChildState::Publishing,
                                                      RunBudget{100, 10, 10, 1, 1, 5, 0, 0, 0});
    child2.invocation.parent_run_id    = "run-2";
    EXPECT_EQ(store.insert_child_relation("owner-a", "run-2", 1, std::move(child2)).status,
              ProgramChildRelationStatus::Applied);
}

// The end of a child is the child's own write: it is checked against the child's fence and reads no parent head, so a
// parent that was taken over, or never read again, changes nothing about it.
TEST_P(ProgramTransitionStoreConformance, ChildRelationEndIsRecordedUnderTheChildsFenceWhateverTheParentDid) {
    auto& store = primary_store();
    const auto parent = relation_parent_start();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, parent), ProgramTransitionPublishResult::Published);
    const auto spawn = relation_spawn_publication("child-1", 1);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, spawn), ProgramTransitionPublishResult::Published);
    // The child ends in its own record (no relation part), then the parent is taken over: its fence is 2.
    const auto child_end = relation_child_terminal(spawn, "child-1");
    ASSERT_EQ(store.compare_publish("owner-a", spawn.journal_record.id, 1, child_end),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_takeover("owner-a", "run-1", parent.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);

    const auto completed = relation_child_after(relation_child("child-1"), ProgramChildState::Completed);
    // The writer of a child's end holds the child's fence (1), not the parent's (2).
    expect_refused(store.update_child_relation("owner-a", "run-1", 2, std::nullopt, completed),
                   ProgramChildRelationRefusal::FenceMismatch);
    const auto recorded = store.update_child_relation("owner-a", "run-1", 1, std::nullopt, completed);
    ASSERT_EQ(recorded.status, ProgramChildRelationStatus::Applied);
    EXPECT_EQ(recorded.relation->child().state, ProgramChildState::Completed);
    EXPECT_EQ(recorded.head->open_count(), 0U);
}

// The pause of a child (its row stays open and carries the Interrupted result of its run) is the child's own write too:
// the child's run holds the fence, not the parent.
TEST_P(ProgramTransitionStoreConformance, ChildRelationPauseIsRecordedUnderTheChildsFenceNotTheParents) {
    auto& store = primary_store();
    const auto parent = relation_parent_start();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, parent), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, relation_spawn_publication("child-1", 1)),
              ProgramTransitionPublishResult::Published);
    // The parent is taken over: its fence is 2, and the child's run still runs under 1.
    ASSERT_EQ(store.compare_publish_takeover("owner-a", "run-1", parent.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);

    const auto paused = relation_child_paused(relation_child("child-1", ProgramChildState::Dispatched));
    expect_refused(store.update_child_relation("owner-a", "run-1", 2, std::nullopt, paused),
                   ProgramChildRelationRefusal::FenceMismatch);
    ASSERT_TRUE(store.load_child_relation("owner-a", "run-1", "child-1").has_value());
    EXPECT_FALSE(store.load_child_relation("owner-a", "run-1", "child-1")->child().terminal_result.has_value());

    const auto recorded = store.update_child_relation("owner-a", "run-1", 1, std::nullopt, paused);
    ASSERT_EQ(recorded.status, ProgramChildRelationStatus::Applied);
    EXPECT_EQ(recorded.relation->child().state, ProgramChildState::Dispatched);
    ASSERT_TRUE(recorded.relation->child().terminal_result.has_value());
    EXPECT_EQ(recorded.relation->child().terminal_result->status(), ProgramTerminalStatus::Interrupted);
    EXPECT_EQ(recorded.head->open_count(), 1U);
}

// A pause is the result of a run, so a row with no run behind it takes none. Only a terminal state may be written for
// such a row, by the parent's process under the parent's fence.
TEST_P(ProgramTransitionStoreConformance, ChildRelationPauseNamingARunThatDoesNotExistIsRefused) {
    auto& store = primary_store();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, relation_parent_start()),
              ProgramTransitionPublishResult::Published);
    const auto dispatched = relation_child("child-1", ProgramChildState::Dispatched);
    ASSERT_EQ(store.insert_child_relation("owner-a", "run-1", 1, dispatched).status,
              ProgramChildRelationStatus::Applied);
    ASSERT_FALSE(store.load("owner-a", "child-1").has_value());

    expect_refused(store.update_child_relation("owner-a", "run-1", 1, std::nullopt, relation_child_paused(dispatched)),
                   ProgramChildRelationRefusal::InvalidTransition);
    EXPECT_FALSE(store.load_child_relation("owner-a", "run-1", "child-1")->child().terminal_result.has_value());

    const auto ended = store.update_child_relation(
        "owner-a", "run-1", 1, std::nullopt,
        relation_child_after(dispatched, ProgramChildState::Cancelled, ProgramTerminalStatus::Cancelled));
    ASSERT_EQ(ended.status, ProgramChildRelationStatus::Applied);
    EXPECT_FALSE(ended.relation->is_open());
}

TEST_P(ProgramTransitionStoreConformance, ChildRelationUpdateFollowsTheStateRule) {
    auto& store = primary_store();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, relation_parent_start()),
              ProgramTransitionPublishResult::Published);
    const auto publishing = relation_child("child-1");
    ASSERT_EQ(store.insert_child_relation("owner-a", "run-1", 1, publishing).status,
              ProgramChildRelationStatus::Applied);

    const auto dispatched = relation_child_after(publishing, ProgramChildState::Dispatched);
    const auto to_dispatched = store.update_child_relation("owner-a", "run-1", 1, 1, dispatched);
    ASSERT_EQ(to_dispatched.status, ProgramChildRelationStatus::Applied);
    EXPECT_EQ(to_dispatched.relation->row_version(), 2U);
    EXPECT_EQ(to_dispatched.relation->child().state, ProgramChildState::Dispatched);
    EXPECT_EQ(to_dispatched.head->epoch(), 2U);
    EXPECT_EQ(to_dispatched.head->open_count(), 1U);
    EXPECT_EQ(to_dispatched.head->count(), 1U);
    EXPECT_EQ(to_dispatched.head->committed_budget(), relation_child_reservation());

    // The same update again changes nothing.
    const auto repeat = store.update_child_relation("owner-a", "run-1", 1, std::nullopt, dispatched);
    EXPECT_EQ(repeat.status, ProgramChildRelationStatus::AlreadyPresent);
    EXPECT_EQ(repeat.head->id(), to_dispatched.head->id());

    // A stale version, a missing row, a stranger's fence and a changed identity are each refused.
    expect_refused(store.update_child_relation("owner-a", "run-1", 1, 1,
                                               relation_child_after(publishing, ProgramChildState::Cancelled,
                                                                    ProgramTerminalStatus::Cancelled)),
                   ProgramChildRelationRefusal::RowVersionMismatch);
    expect_refused(store.update_child_relation("owner-a", "run-1", 1, std::nullopt, relation_child("child-9")),
                   ProgramChildRelationRefusal::RowMissing);
    expect_refused(store.update_child_relation("owner-a", "run-1", 2, std::nullopt,
                                               relation_child_after(publishing, ProgramChildState::Cancelled,
                                                                    ProgramTerminalStatus::Cancelled)),
                   ProgramChildRelationRefusal::FenceMismatch);
    auto changed = dispatched;
    changed.invocation.trace_id = "other-trace";
    expect_refused(store.update_child_relation("owner-a", "run-1", 1, std::nullopt, changed),
                   ProgramChildRelationRefusal::RowConflict);
    EXPECT_EQ(store.load_child_relation_head("owner-a", "run-1")->id(), to_dispatched.head->id());

    const auto completed = relation_child_after(publishing, ProgramChildState::Completed);
    const auto done = store.update_child_relation("owner-a", "run-1", 1, 2, completed);
    ASSERT_EQ(done.status, ProgramChildRelationStatus::Applied);
    EXPECT_EQ(done.relation->row_version(), 3U);
    EXPECT_FALSE(done.relation->is_open());
    EXPECT_EQ(done.head->open_count(), 0U);
    EXPECT_EQ(done.head->count(), 1U);
    EXPECT_EQ(done.head->epoch(), 3U);
    // The budget a child was granted stays charged after it ends.
    EXPECT_EQ(done.head->committed_budget(), relation_child_reservation());
    EXPECT_TRUE(store.load_child_relations("owner-a", "run-1", true).empty());
    EXPECT_EQ(store.load_child_relations("owner-a", "run-1", false).size(), 1U);

    // A terminal state is final: no way back, no other end, no other result.
    expect_refused(store.update_child_relation("owner-a", "run-1", 1, std::nullopt, dispatched),
                   ProgramChildRelationRefusal::InvalidTransition);
    expect_refused(store.update_child_relation("owner-a", "run-1", 1, std::nullopt,
                                               relation_child_after(publishing, ProgramChildState::Cancelled,
                                                                    ProgramTerminalStatus::Cancelled)),
                   ProgramChildRelationRefusal::InvalidTransition);
    EXPECT_EQ(store.update_child_relation("owner-a", "run-1", 1, std::nullopt, completed).status,
              ProgramChildRelationStatus::AlreadyPresent);
    EXPECT_EQ(store.load_child_relation_head("owner-a", "run-1")->id(), done.head->id());
}

TEST_P(ProgramTransitionStoreConformance, ChildRelationEpochGuardsTheParentPublicationsThatReadTheSet) {
    auto& store = primary_store();
    const auto start = relation_parent_start();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-1")).status,
              ProgramChildRelationStatus::Applied);  // epoch 1

    // A publication that read the set at epoch 0 is refused; the parent's head stays.
    auto stale = relation_running_publication(start, 25);
    stale.child_relations = epoch_guard(0);
    EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, stale),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.latest("owner-a", "run-1")->id, start.journal_record.id);

    auto fresh = relation_running_publication(start, 25);
    fresh.child_relations = epoch_guard(1);
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, fresh),
              ProgramTransitionPublishResult::Published);
    // The guard does not move the epoch.
    EXPECT_EQ(store.load_child_relation_head("owner-a", "run-1")->epoch(), 1U);

    // A progress update moves the epoch, and conflicts with no parent publication that did not read the set.
    ASSERT_EQ(store.update_child_relation("owner-a", "run-1", 1, std::nullopt,
                                          relation_child_after(relation_child("child-1"),
                                                               ProgramChildState::Dispatched))
                  .status,
              ProgramChildRelationStatus::Applied);
    const auto ordinary = relation_running_publication(fresh, 30);
    ASSERT_EQ(store.compare_publish("owner-a", fresh.journal_record.id, 1, ordinary),
              ProgramTransitionPublishResult::Published);
    // ... while a publication guarded by the old epoch is refused.
    auto late = relation_running_publication(ordinary, 35);
    late.child_relations = epoch_guard(1);
    EXPECT_EQ(store.compare_publish("owner-a", ordinary.journal_record.id, 1, late),
              ProgramTransitionPublishResult::Conflict);
    late.child_relations = epoch_guard(2);
    EXPECT_EQ(store.compare_publish("owner-a", ordinary.journal_record.id, 1, late),
              ProgramTransitionPublishResult::Published);
    // A parent that has no rows reads epoch 0.
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1,
                                    start_publication_for("run-2", digest('1'), digest('2'),
                                                          relation_parent_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(store.load_child_relation_head("owner-a", "run-2").has_value());
}

TEST_P(ProgramTransitionStoreConformance, ChildRelationFinalPublicationClosesTheHeadAndKeepsTheRows) {
    auto& store = primary_store();
    const auto start = relation_parent_start();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-1")).status,
              ProgramChildRelationStatus::Applied);
    ASSERT_EQ(store.insert_child_relation("owner-a", "run-1", 1,
                                          relation_child("child-2", ProgramChildState::Dispatched))
                  .status,
              ProgramChildRelationStatus::Applied);
    const auto open = store.load_child_relation_head("owner-a", "run-1");
    ASSERT_TRUE(open.has_value());

    const auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                               ContinuationState::Completed);
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Published);
    const auto closed = store.load_child_relation_head("owner-a", "run-1");
    ASSERT_TRUE(closed.has_value());
    EXPECT_TRUE(closed->closed());
    EXPECT_EQ(closed->data().closed_by, terminal.journal_record.id);
    EXPECT_EQ(closed->epoch(), open->epoch() + 1);
    EXPECT_EQ(closed->count(), 2U);
    EXPECT_EQ(closed->open_count(), 2U);
    EXPECT_EQ(closed->committed_budget(), open->committed_budget());
    // Closing leaves the children as they were: no row is rewritten.
    EXPECT_EQ(store.load_child_relation("owner-a", "run-1", "child-1")->child().state,
              ProgramChildState::Publishing);
    EXPECT_EQ(store.load_child_relation("owner-a", "run-1", "child-2")->child().state,
              ProgramChildState::Dispatched);

    // No new child, no dispatch of a child that was never dispatched.
    expect_refused(store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-3")),
                   ProgramChildRelationRefusal::Closed);
    expect_refused(store.update_child_relation("owner-a", "run-1", 1, std::nullopt,
                                               relation_child_after(relation_child("child-1"),
                                                                    ProgramChildState::Dispatched)),
                   ProgramChildRelationRefusal::Closed);
    // The ends of children are still recorded: a result must not be lost.
    EXPECT_EQ(store.update_child_relation(
                       "owner-a", "run-1", 1, std::nullopt,
                       relation_child_after(relation_child("child-1"), ProgramChildState::Cancelled,
                                            ProgramTerminalStatus::Cancelled))
                  .status,
              ProgramChildRelationStatus::Applied);
    EXPECT_EQ(store.update_child_relation("owner-a", "run-1", 1, std::nullopt,
                                          relation_child_after(relation_child("child-2"),
                                                               ProgramChildState::Completed))
                  .status,
              ProgramChildRelationStatus::Applied);
    const auto settled = store.load_child_relation_head("owner-a", "run-1");
    EXPECT_EQ(settled->open_count(), 0U);
    EXPECT_TRUE(settled->closed());
    EXPECT_EQ(settled->data().closed_by, terminal.journal_record.id);

    // A parent that never had a child writes no head, not even when it ends.
    StoreDeployment dep = fresh_deployment();
    const auto      lone_store = dep.blocking_transition_store();
    const auto      lone = relation_parent_start();
    ASSERT_EQ(lone_store->compare_publish("owner-a", {}, 1, lone), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(lone_store->compare_publish("owner-a", lone.journal_record.id, 1,
                                          terminal_publication(lone, ProgramTerminalStatus::Completed,
                                                               ContinuationState::Completed)),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(lone_store->load_child_relation_head("owner-a", "run-1").has_value());
}

// A child that ends while the parent publishes its end: the parent's terminal publication does not compare the
// epoch, so it succeeds whichever way the two interleave, and no row is rewritten by the close.
TEST_P(ProgramTransitionStoreConformance, ChildRelationChildCompletesAroundTheParentsTerminalPublication) {
    auto& store = primary_store();
    const auto start = relation_parent_start();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    for (const char* id : {"child-1", "child-2"})
        ASSERT_EQ(store.insert_child_relation("owner-a", "run-1", 1,
                                              relation_child(id, ProgramChildState::Dispatched))
                      .status,
                  ProgramChildRelationStatus::Applied);

    // child-1 ends after the parent read the set and before the parent's terminal publication: the epoch moved.
    const auto epoch_read = store.load_child_relation_head("owner-a", "run-1")->epoch();
    ASSERT_EQ(store.update_child_relation("owner-a", "run-1", 1, std::nullopt,
                                          relation_child_after(relation_child("child-1"),
                                                               ProgramChildState::Completed))
                  .status,
              ProgramChildRelationStatus::Applied);
    ASSERT_NE(store.load_child_relation_head("owner-a", "run-1")->epoch(), epoch_read);

    const auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                               ContinuationState::Completed);
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Published);
    const auto closed = store.load_child_relation_head("owner-a", "run-1");
    EXPECT_TRUE(closed->closed());
    EXPECT_EQ(closed->open_count(), 1U);

    // child-2 ends after the close: its result is accepted and nothing was turned into Cancelled by the close.
    EXPECT_EQ(store.load_child_relation("owner-a", "run-1", "child-1")->child().state,
              ProgramChildState::Completed);
    EXPECT_EQ(store.load_child_relation("owner-a", "run-1", "child-2")->child().state,
              ProgramChildState::Dispatched);
    ASSERT_EQ(store.update_child_relation("owner-a", "run-1", 1, std::nullopt,
                                          relation_child_after(relation_child("child-2"),
                                                               ProgramChildState::Completed))
                  .status,
              ProgramChildRelationStatus::Applied);
    const auto settled = store.load_child_relation("owner-a", "run-1", "child-2");
    EXPECT_EQ(settled->child().state, ProgramChildState::Completed);
    ASSERT_TRUE(settled->child().terminal_result.has_value());
    EXPECT_EQ(settled->child().terminal_result->status(), ProgramTerminalStatus::Completed);
    EXPECT_EQ(store.load_child_relation_head("owner-a", "run-1")->open_count(), 0U);
    // The other order, a dispatch after the close, is refused.
    ASSERT_EQ(store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-3")).status,
              ProgramChildRelationStatus::Refused);
}

TEST_P(ProgramTransitionStoreConformance, ChildRelationPausedParentIsNotClosed) {
    auto& store = primary_store();
    const auto start = relation_parent_start();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.insert_child_relation("owner-a", "run-1", 1,
                                          relation_child("child-1", ProgramChildState::Dispatched))
                  .status,
              ProgramChildRelationStatus::Applied);
    const auto paused = interrupted_effect_publication(start, relation_parent_budget());
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, paused),
              ProgramTransitionPublishResult::Published);
    const auto head = store.load_child_relation_head("owner-a", "run-1");
    ASSERT_TRUE(head.has_value());
    EXPECT_FALSE(head->closed());
    // A paused parent attaches nothing, but its children still end.
    expect_refused(store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-2")),
                   ProgramChildRelationRefusal::ParentNotRunning);
    EXPECT_EQ(store.update_child_relation("owner-a", "run-1", 1, std::nullopt,
                                          relation_child_after(relation_child("child-1"),
                                                               ProgramChildState::Completed))
                  .status,
              ProgramChildRelationStatus::Applied);
}

TEST_P(ProgramTransitionStoreConformance, ChildRelationSpawnPublishesTheRowWithTheChildsFirstHead) {
    auto& store = primary_store();
    const auto parent = relation_parent_start();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, parent), ProgramTransitionPublishResult::Published);

    // A writer that does not hold the parent's fence creates neither the child nor its row.
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, relation_spawn_publication("child-1", 2)),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "child-1").has_value());
    EXPECT_FALSE(store.load_child_relation_head("owner-a", "run-1").has_value());
    // A grant the parent cannot afford creates neither.
    auto greedy = relation_child_grant();
    greedy.model_tokens = relation_parent_budget().model_tokens + 1;
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1,
                                    relation_spawn_publication("child-1", 1, ProgramChildState::Dispatched, greedy)),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "child-1").has_value());

    const auto spawn = relation_spawn_publication("child-1", 1);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, spawn), ProgramTransitionPublishResult::Published);
    ASSERT_TRUE(store.load("owner-a", "child-1").has_value());
    const auto row = store.load_child_relation("owner-a", "run-1", "child-1");
    ASSERT_TRUE(row.has_value());
    EXPECT_EQ(row->child().state, ProgramChildState::Dispatched);
    EXPECT_EQ(row->row_version(), 1U);
    const auto head = store.load_child_relation_head("owner-a", "run-1");
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->epoch(), 1U);
    EXPECT_EQ(head->count(), 1U);
    EXPECT_EQ(head->committed_budget(), relation_child_reservation());

    // The retry of the same publication does not count the child twice.
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, spawn), ProgramTransitionPublishResult::AlreadyPresent);
    EXPECT_EQ(store.load_child_relation_head("owner-a", "run-1")->id(), head->id());

    // A row left Publishing by an earlier attempt advances to Dispatched with the child's first head: one row, one
    // aggregate, and the epoch moves once.
    ASSERT_EQ(store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-2")).status,
              ProgramChildRelationStatus::Applied);
    const auto before = store.load_child_relation_head("owner-a", "run-1");
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, relation_spawn_publication("child-2", 1)),
              ProgramTransitionPublishResult::Published);
    const auto after = store.load_child_relation_head("owner-a", "run-1");
    EXPECT_EQ(after->count(), before->count());
    EXPECT_EQ(after->committed_budget(), before->committed_budget());
    EXPECT_EQ(after->epoch(), before->epoch() + 1);
    EXPECT_EQ(store.load_child_relation("owner-a", "run-1", "child-2")->child().state,
              ProgramChildState::Dispatched);
    EXPECT_EQ(store.load_child_relation("owner-a", "run-1", "child-2")->row_version(), 2U);
}

TEST_P(ProgramTransitionStoreConformance, ChildRelationSpawnIsRefusedAfterTheParentEnded) {
    auto& store = primary_store();
    const auto parent = relation_parent_start();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, parent), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-1")).status,
              ProgramChildRelationStatus::Applied);
    ASSERT_EQ(store.compare_publish("owner-a", parent.journal_record.id, 1,
                                    terminal_publication(parent, ProgramTerminalStatus::Completed,
                                                         ContinuationState::Completed)),
              ProgramTransitionPublishResult::Published);
    const auto head = store.load_child_relation_head("owner-a", "run-1");
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, relation_spawn_publication("child-2", 1)),
              ProgramTransitionPublishResult::Conflict);
    // The Publishing row cannot be dispatched by the child's first head either.
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, relation_spawn_publication("child-1", 1)),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "child-1").has_value());
    EXPECT_FALSE(store.load("owner-a", "child-2").has_value());
    EXPECT_EQ(store.load_child_relation_head("owner-a", "run-1")->id(), head->id());
}

TEST_P(ProgramTransitionStoreConformance, ChildRelationCompletionRidesInTheChildsTerminalPublication) {
    auto& store = primary_store();
    const auto parent = relation_parent_start();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, parent), ProgramTransitionPublishResult::Published);
    const auto spawn = relation_spawn_publication("child-1", 1);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, spawn), ProgramTransitionPublishResult::Published);
    const auto dispatched = store.load_child_relation("owner-a", "run-1", "child-1");
    ASSERT_TRUE(dispatched.has_value());

    const auto completed = relation_child_after(relation_child("child-1"), ProgramChildState::Completed);
    // A completion the row refuses (a stale version) does not refuse the child's own result.
    {
        auto terminal = relation_child_terminal(spawn, "child-1");
        ProgramChildRelationPart part;
        part.completion = ProgramChildRelationCompletion{"run-1", 1, dispatched->row_version() + 40, completed};
        terminal.child_relations = std::move(part);
        ASSERT_EQ(store.compare_publish("owner-a", spawn.journal_record.id, 1, terminal),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.load("owner-a", "child-1")->continuation().state, ContinuationState::Completed);
        const auto row = store.load_child_relation("owner-a", "run-1", "child-1");
        EXPECT_EQ(row->child().state, ProgramChildState::Dispatched);
        EXPECT_EQ(row->row_version(), dispatched->row_version());
        EXPECT_EQ(store.load_child_relation_head("owner-a", "run-1")->open_count(), 1U);
    }
}

// The relation head of a parent that a publication does not read is not parsed for it: a publication that spends nothing
// and claims no permanent budget decides without it, whatever the stored bytes of the head are.
TEST_P(ProgramTransitionStoreConformance, AnOrdinaryPublicationDoesNotParseARelationHeadItDoesNotRead) {
    if (!deployment().durable()) GTEST_SKIP() << NOT_DURABLE;
    auto& store  = primary_store();
    auto  parent = relation_parent_start();
    attach_initial_lineage(parent);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, parent), ProgramTransitionPublishResult::Published);
    auto spawn = relation_spawn_publication("child-1", 1);
    attach_child_lineage(spawn);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, spawn), ProgramTransitionPublishResult::Published);
    ASSERT_TRUE(store.load_child_relation_head("owner-a", "run-1").has_value());

    deployment().corrupt_relation_head("owner-a", "run-1");
    auto ordinary = relation_running_publication(parent, 20);
    attach_same_generation_lineage(ordinary, *parent.run_lineage);
    EXPECT_EQ(store.compare_publish("owner-a", parent.journal_record.id, 1, ordinary),
              ProgramTransitionPublishResult::Published);
    // A publication that does read it meets the corruption.
    auto leaves_one = relation_parent_budget();
    leaves_one.max_total_children = 1;
    auto spend = relation_running_publication(ordinary, 21, leaves_one);
    attach_same_generation_lineage(spend, *ordinary.run_lineage);
    EXPECT_THROW((void)store.compare_publish("owner-a", ordinary.journal_record.id, 1, spend), std::exception);
}

TEST_P(ProgramTransitionStoreConformance, ChildRelationCompletionUpdatesTheRowInTheSameTransaction) {
    auto& store = primary_store();
    const auto parent = relation_parent_start();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, parent), ProgramTransitionPublishResult::Published);
    const auto spawn = relation_spawn_publication("child-1", 1);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, spawn), ProgramTransitionPublishResult::Published);
    const auto before = store.load_child_relation_head("owner-a", "run-1");

    auto terminal = relation_child_terminal(spawn, "child-1");
    ProgramChildRelationPart part;
    part.completion = ProgramChildRelationCompletion{
        "run-1", 1, 1, relation_child_after(relation_child("child-1"), ProgramChildState::Completed)};
    terminal.child_relations = std::move(part);
    ASSERT_EQ(store.compare_publish("owner-a", spawn.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Published);
    const auto row = store.load_child_relation("owner-a", "run-1", "child-1");
    ASSERT_TRUE(row.has_value());
    EXPECT_EQ(row->child().state, ProgramChildState::Completed);
    EXPECT_EQ(row->row_version(), 2U);
    ASSERT_TRUE(row->child().terminal_result.has_value());
    EXPECT_EQ(row->child().terminal_result->id(), store.load("owner-a", "child-1")->terminal_result()->id());
    const auto head = store.load_child_relation_head("owner-a", "run-1");
    EXPECT_EQ(head->open_count(), 0U);
    EXPECT_EQ(head->epoch(), before->epoch() + 1);
    // The standalone update that follows finds the row already there.
    EXPECT_EQ(store.update_child_relation("owner-a", "run-1", 1, std::nullopt,
                                          relation_child_after(relation_child("child-1"),
                                                               ProgramChildState::Completed))
                  .status,
              ProgramChildRelationStatus::AlreadyPresent);
    // The retry of the child's publication is AlreadyPresent and changes no row.
    EXPECT_EQ(store.compare_publish("owner-a", spawn.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::AlreadyPresent);
    EXPECT_EQ(store.load_child_relation_head("owner-a", "run-1")->id(), head->id());
}

TEST(ProgramTransitionStoreTest, ChildRelationPartRoundTripsAndOnlyThePublicationsThatNeedItCarryIt) {
    const auto plain = relation_parent_start();
    EXPECT_EQ(detail::parse_json_strict(plain.serialize_canonical()).at("storage_schema_version"), 5);

    auto spawn = relation_spawn_publication("child-1", 1);
    auto bytes = spawn.serialize_canonical();
    EXPECT_EQ(detail::parse_json_strict(bytes).at("storage_schema_version"), 8);
    const auto parsed = ProgramTransitionPublication::parse(bytes);
    ASSERT_TRUE(parsed.child_relations.has_value());
    ASSERT_TRUE(parsed.child_relations->spawn.has_value());
    EXPECT_EQ(parsed.child_relations->spawn->parent_fence, 1U);
    EXPECT_EQ(parsed.child_relations->spawn->child, relation_child("child-1", ProgramChildState::Dispatched));
    EXPECT_EQ(parsed.serialize_canonical(), bytes);

    auto guarded = relation_running_publication(relation_parent_start(), 25);
    guarded.child_relations = epoch_guard(7);
    EXPECT_EQ(ProgramTransitionPublication::parse(guarded.serialize_canonical()).child_relations->expected_epoch, 7U);

    // A publication carries a spawn or a completion, each bound to the run it publishes.
    ProgramChildRelationPart both;
    both.spawn = spawn.child_relations->spawn;
    both.completion = ProgramChildRelationCompletion{
        "run-1", 1, std::nullopt, relation_child_after(relation_child("child-1"), ProgramChildState::Completed)};
    spawn.child_relations = both;
    EXPECT_THROW((void)spawn.serialize_canonical(), std::invalid_argument);
    auto wrong_child = relation_spawn_publication("child-1", 1);
    wrong_child.child_relations->spawn->child.child_run_id = "child-2";
    EXPECT_THROW((void)wrong_child.serialize_canonical(), std::invalid_argument);
    auto not_a_first_head = relation_parent_start();
    not_a_first_head = relation_running_publication(not_a_first_head, 25);
    not_a_first_head.child_relations = ProgramChildRelationPart{};
    not_a_first_head.child_relations->spawn = relation_spawn_publication("child-1", 1).child_relations->spawn;
    EXPECT_THROW((void)not_a_first_head.serialize_canonical(), std::invalid_argument);
    ProgramChildRelationPart empty;
    auto nothing = relation_parent_start();
    nothing.child_relations = empty;
    EXPECT_THROW((void)nothing.serialize_canonical(), std::invalid_argument);
}

TEST(ProgramTransitionStoreTest, ChildRelationPartAndEffectOutboxPreserveCanonicalByteParity) {
    const auto spawn       = relation_spawn_publication("child-1", 1);
    const auto spawn_bytes = spawn.serialize_canonical();
    EXPECT_EQ(spawn_bytes, detail::canonical_json_bytes(detail::parse_json_strict(spawn_bytes)));
    EXPECT_EQ(ProgramTransitionPublication::parse(spawn_bytes).serialize_canonical(), spawn_bytes);

    auto terminal        = relation_child_terminal(spawn, "child-1");
    const auto completed = relation_child_after(relation_child("child-1"), ProgramChildState::Completed);
    ProgramChildRelationPart completion_part;
    completion_part.completion =
        ProgramChildRelationCompletion{"run-1", 1, 7, completed};
    terminal.child_relations   = std::move(completion_part);
    const auto terminal_bytes  = terminal.serialize_canonical();
    EXPECT_EQ(terminal_bytes,
              detail::canonical_json_bytes(detail::parse_json_strict(terminal_bytes)));
    EXPECT_EQ(ProgramTransitionPublication::parse(terminal_bytes).serialize_canonical(),
              terminal_bytes);

    auto guarded            = relation_running_publication(relation_parent_start(), 25);
    guarded.child_relations = epoch_guard(7);
    const auto guarded_bytes = guarded.serialize_canonical();
    EXPECT_EQ(guarded_bytes, detail::canonical_json_bytes(detail::parse_json_strict(guarded_bytes)));

    ProgramEffectOutboxEntry entry(4, pending_effect("effect-canonical"));
    const std::string        entry_bytes = entry.serialize_canonical();
    EXPECT_EQ(entry_bytes, detail::canonical_json_bytes(detail::parse_json_strict(entry_bytes)));
    const auto parsed_entry = ProgramEffectOutboxEntry::parse(entry_bytes);
    EXPECT_EQ(parsed_entry.id(), entry.id());
    EXPECT_EQ(parsed_entry.serialize_canonical(), entry_bytes);
}

TEST(ProgramTransitionStoreTest, EffectOutboxRejectsOuterJsonDepthAndByteLimits) {
    auto make_nested = [](std::size_t total_depth) {
        json current = 1;
        for (std::size_t depth = 1; depth < total_depth; ++depth) {
            current = json{{"k", std::move(current)}};
        }
        return current;
    };

    auto make_effect_with_payload = [](json payload) {
        ProgramPendingEffectData data;
        data.operation_id         = "root";
        data.call_id              = "effect-call";
        data.effect_id            = "effect-limit";
        data.result_schema        = {{"type", "object"}, {"additionalProperties", true}};
        data.payload              = std::move(payload);
        data.expires_at_unix_ms   = 5000;
        data.effect_mode          = EffectMode::Brokered;
        data.idempotency          = ProgramEffectIdempotency::NonIdempotent;
        data.core_node            = "main";
        data.core_interrupt_value = {{"value", "effect"}};
        return ProgramPendingEffect(std::move(data));
    };

    // Depth 255 payload sits at depth 256 inside ProgramPendingEffect (valid),
    // and reaches depth 257 > MAX_JSON_DEPTH inside ProgramEffectOutboxEntry.
    const auto deep_254 = make_effect_with_payload(make_nested(254));
    EXPECT_NO_THROW((void)ProgramEffectOutboxEntry(1, deep_254));

    const auto deep_255 = make_effect_with_payload(make_nested(255));
    try {
        (void)ProgramEffectOutboxEntry(1, deep_255);
        FAIL() << "expected JsonLimitExceeded(Depth) for depth-257 ProgramEffectOutboxEntry";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Depth);
    }

    // Payload fitting right under MAX_JSON_BYTES inside ProgramPendingEffect
    // exceeds MAX_JSON_BYTES once wrapped in ProgramEffectOutboxEntry.
    const std::size_t base_bytes = make_effect_with_payload(json("")).serialize_canonical().size();
    const std::size_t fill_len   = neograph::detail::MAX_JSON_BYTES - base_bytes - 80u;
    const auto near_max_effect   = make_effect_with_payload(json(std::string(fill_len, 'p')));
    ASSERT_LE(near_max_effect.serialize_canonical().size(), neograph::detail::MAX_JSON_BYTES);
    try {
        (void)ProgramEffectOutboxEntry(1, near_max_effect);
        FAIL() << "expected JsonLimitExceeded(Bytes) for oversized ProgramEffectOutboxEntry";
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        EXPECT_EQ(error.limit(), neograph::detail::JsonLimit::Bytes);
    }
}

TEST(ProgramTransitionStoreTest, ChildRelationRowAndHeadRejectTamperAndInconsistentShapes) {
    const auto row = ProgramChildRelation::create({"owner-a", "run-1", 0, relation_child("child-1"), 1});
    auto row_bytes = row.serialize_canonical();
    EXPECT_EQ(ProgramChildRelation::parse(row_bytes).id(), row.id());
    row_bytes.replace(row_bytes.find("child-trace"), 11, "other-trace");
    EXPECT_THROW((void)ProgramChildRelation::parse(row_bytes), std::invalid_argument);
    // A row binds its parent: a child of another parent is not this parent's.
    auto stranger = relation_child("child-1");
    stranger.invocation.parent_run_id = "run-7";
    EXPECT_THROW((void)ProgramChildRelation::create({"owner-a", "run-1", 0, stranger, 1}), std::invalid_argument);
    EXPECT_THROW((void)ProgramChildRelation::create({"owner-a", "run-1", 0, relation_child("child-1"), 0}),
                 std::invalid_argument);

    auto head_data           = ProgramChildRelationHeadData{"owner-a", "run-1", 2, 2, 1, relation_child_reservation(),
                                                            false, ""};
    const auto head          = ProgramChildRelationHead::create(head_data);
    auto       head_bytes    = head.serialize_canonical();
    EXPECT_EQ(ProgramChildRelationHead::parse(head_bytes).id(), head.id());
    head_bytes.replace(head_bytes.find("\"epoch\":2"), 9, "\"epoch\":3");
    EXPECT_THROW((void)ProgramChildRelationHead::parse(head_bytes), std::invalid_argument);
    auto more_open_than_rows = head_data;
    more_open_than_rows.open_count = 3;
    EXPECT_THROW((void)ProgramChildRelationHead::create(more_open_than_rows), std::invalid_argument);
    auto epoch_below_count = head_data;
    epoch_below_count.epoch = 1;
    EXPECT_THROW((void)ProgramChildRelationHead::create(epoch_below_count), std::invalid_argument);
    auto closed_without_closer = head_data;
    closed_without_closer.closed = true;
    EXPECT_THROW((void)ProgramChildRelationHead::create(closed_without_closer), std::invalid_argument);
    auto leased = head_data;
    leased.committed_budget.max_concurrency = 1;
    EXPECT_THROW((void)ProgramChildRelationHead::create(leased), std::invalid_argument);
}

// The run record as an earlier version stored it: the same body with a `children` array, under the id of that body.
std::string legacy_run_record_bytes(const ProgramRunRecord& run, const std::vector<ProgramChildRecord>& children) {
    json legacy = json::object();
    for (const auto& [key, value] : json::parse(run.serialize_canonical()).items()) {
        if (key != "id") legacy[key] = value;
    }
    legacy["children"] = json::array();
    for (const auto& child : children) legacy["children"].push_back(json::parse(serialize_program_child_record(child)));
    legacy["id"] = detail::sha256_identity("program-run-record/v1", detail::canonical_json_bytes(legacy));
    return detail::canonical_json_bytes(legacy);
}

TEST(ProgramTransitionStoreTest, OwnHeadHintsSecondaryLineageIndexSurvivesEvictionOverwriteAndCopy) {
    const std::string owner = "owner-a";
    auto make_hint = [&](const std::string& run_id, const std::optional<ProgramRunLineage>& shared) {
        auto start = start_publication_for(run_id, digest('1'), digest('2'), budget(), 200);
        attach_initial_lineage(start);
        return ProgramOwnHeadHint{start.run_record, start.journal_record, std::nullopt, true,
                                  shared ? shared : start.run_lineage};
    };

    detail::OwnHeadHints hints(32);
    const auto           shared_root_a = make_hint("shared-root-a", std::nullopt);
    const auto           shared_root_b = make_hint("shared-root-b", std::nullopt);

    // Populate beyond capacity to trigger LRU evictions across unshared lineages.
    for (int i = 0; i < 80; ++i) {
        const auto run_id = "evict-run-" + std::to_string(i);
        const auto& lineage_template = (i == 0) ? shared_root_a.lineage : std::optional<ProgramRunLineage>{};
        hints.record(owner, run_id, make_hint(run_id, lineage_template));
    }
    EXPECT_FALSE(hints.get(owner, "evict-run-0").has_value()) << "old entry should be evicted";
    EXPECT_TRUE(hints.get(owner, "evict-run-79").has_value());

    // Recording another run of shared_root_b drops prior siblings of that lineage via secondary index.
    hints.record(owner, "shared-b-1", shared_root_b);
    EXPECT_TRUE(hints.get(owner, "shared-b-1").has_value());
    hints.record(owner, "shared-b-2", make_hint("shared-b-2", shared_root_b.lineage));
    EXPECT_FALSE(hints.get(owner, "shared-b-1").has_value());
    EXPECT_TRUE(hints.get(owner, "shared-b-2").has_value());

    // Overwrite an existing (owner, run_id) entry with a different lineage, then forget both lineages.
    const auto l1 = make_hint("rebound-run", std::nullopt);
    const auto l2 = make_hint("other-lineage-origin", std::nullopt);
    const auto l2_rebound = make_hint("rebound-run", l2.lineage);
    hints.record(owner, "rebound-run", l1);
    hints.record(owner, "rebound-run", l2_rebound);
    ASSERT_TRUE(hints.get(owner, "rebound-run").has_value());
    hints.forget_lineage(owner, l1.lineage->lineage_id());
    EXPECT_TRUE(hints.get(owner, "rebound-run").has_value())
        << "forgetting old lineage after overwrite must not drop the rebound hint";
    hints.forget_lineage(owner, l2.lineage->lineage_id(), "rebound-run");
    EXPECT_TRUE(hints.get(owner, "rebound-run").has_value())
        << "except_run_id must stay indexed under its lineage";

    // CopyOf produces an independent index that keeps its own entries.
    detail::OwnHeadHints copy(detail::OwnHeadHints::CopyOf{hints});
    hints.forget_lineage(owner, l2.lineage->lineage_id());
    EXPECT_FALSE(hints.get(owner, "rebound-run").has_value());
    ASSERT_TRUE(copy.get(owner, "rebound-run").has_value());
    copy.forget_lineage(owner, l2.lineage->lineage_id());
    EXPECT_FALSE(copy.get(owner, "rebound-run").has_value());
}

TEST(ProgramTransitionStoreTest, ChildrenPausedOnMatchesJavaScriptAndTypedOrchestrationAtScale) {
    constexpr std::size_t kFanOut = 256;
    const std::string     owner   = "owner-a";
    const std::string     parent_id = "parent-paused-run";
    const std::string     corr      = "trace-parent-pause";

    auto make_parent = [&](std::optional<json> settled_branches) {
        ProgramPendingInputData pending_data;
        pending_data.operation_id         = "root.javascript.1";
        pending_data.call_id              = "call-1";
        pending_data.kind                 = ProgramPendingInputKind::Input;
        pending_data.result_schema        = json::object();
        pending_data.payload              = json::object();
        pending_data.core_node            = "main";
        pending_data.core_interrupt_value = json::object();
        auto pending_input                = ProgramPendingInput(std::move(pending_data));

        auto cp = checkpoint();
        cp.core_thread_id = "sibling-command-thread";

        ProgramResultData result_data;
        result_data.status             = ProgramTerminalStatus::Interrupted;
        result_data.run_id             = parent_id;
        result_data.program_version_id = digest('1');
        result_data.bundle_id          = digest('2');
        result_data.attempt            = 1;
        result_data.output             = json::object();
        result_data.remaining_budget   = budget();
        result_data.checkpoint         = cp;
        result_data.interrupt = ProgramInterrupt{"main", json::object(), pending_input, std::nullopt};
        auto result           = ProgramResult::create(std::move(result_data));

        ProgramRunRecordData data;
        data.owner_scope         = owner;
        data.run_id              = parent_id;
        data.program_version_id  = digest('1');
        data.bundle_id           = digest('2');
        data.binding_fingerprint = digest('3');
        RunInvocation invocation;
        invocation.owner_scope        = owner;
        invocation.agent_id           = "agent-a";
        invocation.program_version_id = data.program_version_id;
        invocation.run_id             = parent_id;
        invocation.budget             = budget();
        invocation.input              = json::object();
        invocation.message_sequence   = 1;
        invocation.idempotency_key    = "idem-p";
        invocation.correlation_id     = corr;
        data.invocation               = std::move(invocation);
        data.continuation        = ProgramContinuation{"root", ContinuationState::Interrupted, 1};
        data.remaining_budget    = budget();
        data.exact_checkpoint    = cp;
        data.pending_input       = std::move(pending_input);
        data.terminal_result     = std::move(result);
        data.settled_branches    = std::move(settled_branches);
        data.journal_head        = digest('4');
        data.event_sequence      = 1;
        data.created_at_ms       = 10;
        data.updated_at_ms       = 10;
        return ProgramRunRecord::create(std::move(data));
    };

    const auto parent_js = make_parent(std::nullopt);
    std::vector<JavaScriptCommand> members;
    members.reserve(kFanOut);
    for (std::size_t i = 0; i < kFanOut; ++i) {
        members.push_back(JavaScriptCommand::await(
            "await:" + std::to_string(i),
            JavaScriptCommand::spawn("spawn:" + std::to_string(i),
                                     "link-" + std::to_string(i % 4), json{{"idx", i}}),
            0));
    }
    const auto join_cmd = JavaScriptCommand::join("join:all", "all", std::move(members), 0, kFanOut);
    // Mark member 0 settled so it must NOT be treated as paused.
    const json settled_members{{"root.javascript.1/member/0", json{{"ok", true}}}};
    const std::vector<ProgramJavaScriptCommandJournalEntry> commands{
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            1, parent_js.bundle_id(), 1, join_cmd, std::nullopt, std::nullopt, settled_members})};

    auto expected_id_for = [&](std::string_view link_id, std::string_view op_id) {
        return neograph::program::detail::sha256_identity(
            "program-dsl-child/v1",
            neograph::program::detail::canonical_json_bytes(json{
                {"owner_scope", owner},
                {"parent_run_id", parent_id},
                {"parent_program_version_id", parent_js.program_version_id()},
                {"link_id", std::string(link_id)},
                {"operation_id", std::string(op_id)},
                {"execution_key", std::string(op_id)}}));
    };

    std::vector<ProgramChildRelation> rows;
    std::vector<std::string>          expected_order;
    std::uint64_t                     ordinal = 0;
    auto push_row = [&](std::string child_id, std::string link_id, std::string trace_id, bool expect_match) {
        ProgramChildRecord child{child_id, std::move(link_id), digest('7'),
                                 ProgramPersistedInvocation{json::object(), relation_child_grant(),
                                                            std::move(trace_id), parent_id, 1},
                                 ProgramChildState::Dispatched};
        rows.push_back(ProgramChildRelation::create(
            ProgramChildRelationData{owner, parent_id, ordinal++, std::move(child), 1}));
        if (expect_match) expected_order.push_back(child_id);
    };

    // Member 0 was settled -> must not match even if id/trace look right.
    const std::string op0   = "root.javascript.1/member/0/await";
    const std::string link0 = digest('a');
    push_row(expected_id_for(link0, op0), link0, corr + ":" + op0 + ":" + op0, false);
    // Unrelated row.
    push_row("unrelated-child", link0, "unrelated-trace", false);

    // Members 1..kFanOut-1 exercise all three match paths.
    for (std::size_t i = 1; i < kFanOut; ++i) {
        const std::string op   = "root.javascript.1/member/" + std::to_string(i) + "/await";
        const std::string link = digest(static_cast<char>('a' + (i % 4)));
        if (i % 4 == 0) {
            // Mode 1: child_run_id digest match with non-matching trace.
            push_row(expected_id_for(link, op), link, "custom-trace-" + std::to_string(i), true);
        } else if (i % 4 == 1) {
            // Mode 2: exact trace_id match (`corr:op:op`) with custom child_run_id.
            push_row("trace-exact-" + std::to_string(i), link, corr + ":" + op + ":" + op, true);
        } else if (i % 4 == 2) {
            // Mode 3a: prefix + suffix match (`corr:op:mid:op:0`).
            push_row("trace-wrap-" + std::to_string(i), link,
                     corr + ":" + op + ":mid:" + op + ":0", true);
        } else {
            // Mode 3b: overlapping prefix + suffix match (`corr:op:0`).
            push_row("trace-overlap-" + std::to_string(i), link, corr + ":" + op + ":0", true);
        }
    }

    const auto paused_js = neograph::program::detail::children_paused_on(parent_js, rows);
    EXPECT_TRUE(paused_js.empty()) << "empty commands and null settled_branches must return empty";

    const auto matched_js = neograph::program::detail::children_paused_on(parent_js, rows, commands);
    ASSERT_EQ(matched_js.size(), expected_order.size());
    for (std::size_t i = 0; i < expected_order.size(); ++i) {
        EXPECT_EQ(matched_js[i].child_run_id, expected_order[i]) << "at index " << i;
    }

    // Typed orchestration branch: settled_branches order, first matching duplicate row wins.
    json settled = json::object();
    std::vector<ProgramChildRelation> typed_rows;
    for (std::size_t i = 0; i < kFanOut; ++i) {
        const std::string cid = "typed-child-" + std::to_string(i);
        settled["op-" + std::to_string(i)] = json{{"kind", "entered"}, {"child_run_id", cid}};
        ProgramChildRecord first{cid, digest('7'), "link-typed",
                                 ProgramPersistedInvocation{json::object(), relation_child_grant(),
                                                            "first-" + std::to_string(i), parent_id, 1},
                                 ProgramChildState::Dispatched};
        typed_rows.push_back(ProgramChildRelation::create(
            ProgramChildRelationData{owner, parent_id, static_cast<std::uint64_t>(i), first, 1}));
        if (i == 7) {
            ProgramChildRecord duplicate = first;
            duplicate.invocation.trace_id = "duplicate-should-lose";
            typed_rows.push_back(ProgramChildRelation::create(
                ProgramChildRelationData{owner, parent_id, kFanOut + 99, duplicate, 1}));
        }
    }
    settled["op-ignored"] = json{{"kind", "completed"}, {"child_run_id", "typed-child-0"}};
    const auto parent_typed = make_parent(settled);
    const auto matched_typed = neograph::program::detail::children_paused_on(parent_typed, typed_rows);
    ASSERT_EQ(matched_typed.size(), kFanOut);
    std::vector<std::string> actual_traces;
    actual_traces.reserve(matched_typed.size());
    for (const auto& rec : matched_typed) actual_traces.push_back(rec.invocation.trace_id);
    std::vector<std::string> expected_from_items;
    for (const auto& [op, entry] : parent_typed.settled_branches()->items()) {
        (void)op;
        if (entry.value("kind", std::string{}) == "entered") {
            const auto& cid = entry.at("child_run_id").get<std::string>();
            for (const auto& r : typed_rows) {
                if (r.child_run_id() == cid) {
                    expected_from_items.push_back(r.child().invocation.trace_id);
                    break;
                }
            }
        }
    }
    EXPECT_EQ(actual_traces, expected_from_items);
}

#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE

TEST(ProgramTransitionStoreTest, SQLiteRejectsReceiptlessSuccessorAcrossReopen) {
    static std::atomic<unsigned> sequence{0};
    const auto path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-lineage-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);

    auto source = start_publication();
    attach_initial_lineage(source);
    auto target = start_publication_for("run-2", digest('7'), digest('8'), budget(), 20);
    attach_successor_lineage(target, *source.run_lineage);
    const auto lineage_id = source.run_lineage->lineage_id();
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.compare_publish("owner-a", {}, 1, target),
                  ProgramTransitionPublishResult::Conflict);
    }
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path);
        OwnedTransitionStore<SQLiteProgramTransitionStore> same_backend(path);
        EXPECT_FALSE(store.process_coordination_key().empty());
        EXPECT_EQ(store.process_coordination_key(), same_backend.process_coordination_key());
        const auto lineage = store.load_lineage("owner-a", lineage_id);
        ASSERT_TRUE(lineage.has_value());
        EXPECT_EQ(lineage->id(), source.run_lineage->id());
        EXPECT_EQ(lineage->active_generation(), 1U);
        ASSERT_TRUE(store.load_generation("owner-a", lineage_id, 1).has_value());
        EXPECT_FALSE(store.load_generation("owner-a", lineage_id, 2).has_value());
        EXPECT_EQ(store.load_generation("owner-a", lineage_id, 1)->id(),
                  source.run_generation->id());
        EXPECT_EQ(store.load_lineage_head("owner-a", lineage_id, source.run_lineage->id())->id(),
                  source.run_lineage->id());
        EXPECT_EQ(store.load_run_lineage("owner-a", source.run_record.run_id())->id(),
                  source.run_lineage->id());
        EXPECT_FALSE(store.load_run_lineage("owner-a", target.run_record.run_id()));
        EXPECT_FALSE(store.load("owner-a", target.run_record.run_id()));
        EXPECT_FALSE(store.load_lineage("owner-b", lineage_id).has_value());
    }
    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, SQLiteReplacementReceiptSurvivesReopen) {
    static std::atomic<unsigned> sequence{0};
    const auto path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-replacement-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);

    std::string lineage_id;
    std::string generation_id;
    std::string receipt_id;
    RunBudget   successor_budget;
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, sqlite_v2_options());
        const auto boundary = publish_replacement_boundary(store);
        const auto lineage = store.load_run_lineage("owner-a", "run-1");
        ASSERT_TRUE(lineage);
        const auto predecessor = store.load_generation("owner-a", lineage->lineage_id(), 1);
        ASSERT_TRUE(predecessor);
        successor_budget = program_replacement_remaining_budget(
            boundary.publication.run_record, *lineage, 40);
        auto target = start_publication_for(
            "run-2", digest('7'), digest('8'), successor_budget, 40,
            json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}},
                 {"previous_run_id", "run-1"}});
        attach_replacement_successor(target, *lineage, *predecessor,
                                     boundary.publication.run_record,
                                     boundary.completed_checkpoint);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, target),
                  ProgramTransitionPublishResult::Published);
        lineage_id   = lineage->lineage_id();
        generation_id = target.run_generation->id();
        receipt_id    = target.run_generation->replacement_receipt()->id();
    }
    {
        TestSqliteDatabase database(path);
        EXPECT_EQ(database.scalar("SELECT COUNT(*) FROM program_run_generation_publications_v1 WHERE generation = 2"),
                  1);
        database.execute(
            "DELETE FROM program_run_generation_publications_v1 WHERE generation = 2");
    }
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, sqlite_v2_options());
        const auto lineage = store.load_lineage("owner-a", lineage_id);
        ASSERT_TRUE(lineage);
        EXPECT_EQ(lineage->active_generation(), 2U);
        EXPECT_EQ(lineage->active_generation_id(), generation_id);
        const auto generation = store.load_generation("owner-a", lineage_id, 2);
        ASSERT_TRUE(generation);
        ASSERT_TRUE(generation->replacement_receipt());
        EXPECT_EQ(generation->replacement_receipt()->id(), receipt_id);
        EXPECT_EQ(store.load_run_lineage("owner-a", "run-1")->id(), lineage->id());
        EXPECT_EQ(store.load_run_lineage("owner-a", "run-2")->id(), lineage->id());
        EXPECT_EQ(store.load("owner-a", "run-2")->remaining_budget(), successor_budget);
        ASSERT_TRUE(store.load_generation_initial_publication("owner-a", lineage_id, 1));
        ASSERT_TRUE(store.load_generation_initial_publication("owner-a", lineage_id, 2));
        const auto chain = inspect_program_replacement_chain(store, "owner-a", "run-2");
        ASSERT_EQ(chain.replacements().size(), 1U);
        EXPECT_EQ(chain.replacements().front().target_generation().id(), generation_id);
    }
    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, SQLiteConnectionsPublishExactlyOneReplacementSuccessor) {
    static std::atomic<unsigned> sequence{0};
    const auto path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-replacement-cas-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);

    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> first_store(path);
        OwnedTransitionStore<SQLiteProgramTransitionStore> second_store(path);
        const auto boundary = publish_replacement_boundary(first_store);
        const auto lineage = first_store.load_run_lineage("owner-a", "run-1");
        ASSERT_TRUE(lineage);
        const auto predecessor =
            first_store.load_generation("owner-a", lineage->lineage_id(), 1);
        ASSERT_TRUE(predecessor);
        const auto successor_budget = program_replacement_remaining_budget(
            boundary.publication.run_record, *lineage, 40);
        const auto input = json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}},
                                {"previous_run_id", "run-1"}};
        auto first =
            start_publication_for("run-2", digest('7'), digest('8'), successor_budget, 40, input);
        auto second =
            start_publication_for("run-3", digest('9'), digest('a'), successor_budget, 40, input);
        attach_replacement_successor(first, *lineage, *predecessor,
                                     boundary.publication.run_record,
                                     boundary.completed_checkpoint);
        attach_replacement_successor(second, *lineage, *predecessor,
                                     boundary.publication.run_record,
                                     boundary.completed_checkpoint);

#if NEOGRAPH_BUILD_THREADS
        std::barrier ready(3);
        auto first_result = std::async(std::launch::async, [&] {
            ready.arrive_and_wait();
            return first_store.compare_publish("owner-a", {}, 1, first);
        });
        auto second_result = std::async(std::launch::async, [&] {
            ready.arrive_and_wait();
            return second_store.compare_publish("owner-a", {}, 1, second);
        });
        ready.arrive_and_wait();
        const auto a = first_result.get();
        const auto b = second_result.get();
#else
        const auto a = first_store.compare_publish("owner-a", {}, 1, first);
        const auto b = second_store.compare_publish("owner-a", {}, 1, second);
#endif
        ASSERT_TRUE((a == ProgramTransitionPublishResult::Published &&
                     b == ProgramTransitionPublishResult::Conflict) ||
                    (b == ProgramTransitionPublishResult::Published &&
                     a == ProgramTransitionPublishResult::Conflict));

        const auto& winner = a == ProgramTransitionPublishResult::Published ? first : second;
        const auto& loser  = a == ProgramTransitionPublishResult::Published ? second : first;
        const auto head = first_store.load_lineage("owner-a", lineage->lineage_id());
        ASSERT_TRUE(head);
        EXPECT_EQ(head->active_generation_id(), winner.run_generation->id());
        EXPECT_TRUE(first_store.load("owner-a", winner.run_record.run_id()));
        EXPECT_FALSE(first_store.load("owner-a", loser.run_record.run_id()));
    }
    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, SQLiteConnectionsRejectReceiptlessSuccessors) {
    static std::atomic<unsigned> sequence{0};
    const auto path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-lineage-cas-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);

    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> first_store(path);
        OwnedTransitionStore<SQLiteProgramTransitionStore> second_store(path);
        auto source = start_publication();
        attach_initial_lineage(source);
        ASSERT_EQ(first_store.compare_publish("owner-a", {}, 1, source),
                  ProgramTransitionPublishResult::Published);

        auto first = start_publication_for("run-2", digest('7'), digest('8'), budget(), 20);
        auto second = start_publication_for("run-3", digest('9'), digest('a'), budget(), 20);
        attach_successor_lineage(first, *source.run_lineage);
        attach_successor_lineage(second, *source.run_lineage);
        EXPECT_EQ(first_store.compare_publish("owner-a", {}, 1, first),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_EQ(second_store.compare_publish("owner-a", {}, 1, second),
                  ProgramTransitionPublishResult::Conflict);

        const auto lineage = first_store.load_lineage("owner-a", source.run_lineage->lineage_id());
        ASSERT_TRUE(lineage.has_value());
        EXPECT_EQ(lineage->id(), source.run_lineage->id());
        EXPECT_EQ(lineage->active_generation(), 1U);
        EXPECT_FALSE(first_store.load_generation("owner-a", lineage->lineage_id(), 2));
        EXPECT_FALSE(first_store.load("owner-a", first.run_record.run_id()));
        EXPECT_FALSE(second_store.load("owner-a", second.run_record.run_id()));
    }
    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, SQLiteReopensAtomicPublicationAndOwnerIsolation) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-transition-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);

    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path);
        const auto                   start = start_publication();
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
                  ProgramTransitionPublishResult::Published);

        const auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                                   ContinuationState::Completed);
        ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
                  ProgramTransitionPublishResult::AlreadyPresent);
        EXPECT_EQ(store.load_events("owner-a", "run-1").size(), 2U);
        EXPECT_TRUE(store.load("owner-b", "run-1") == std::nullopt);
    }

    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path);
        const auto                   run = store.load("owner-a", "run-1");
        ASSERT_TRUE(run.has_value());
        ASSERT_TRUE(run->terminal_result().has_value());
        EXPECT_EQ(run->terminal_result()->status(), ProgramTerminalStatus::Completed);
        ASSERT_TRUE(store.latest("owner-a", "run-1").has_value());
        EXPECT_EQ(store.load_events("owner-a", "run-1", 1).size(), 1U);
    }

    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, SQLiteJavaScriptCommandHistorySurvivesReopen) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-javascript-command-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path);
        exercise_javascript_command_history(store);
    }
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path);
        const auto commands = store.load_javascript_commands("owner-a", "run-1", 0);
        ASSERT_EQ(commands.size(), 4U);
        EXPECT_TRUE(commands[0].pending());
        EXPECT_TRUE(commands[1].completed());
        EXPECT_TRUE(commands[2].pending());
        EXPECT_TRUE(commands[3].completed());
        EXPECT_EQ(commands[0].coordinate_id(), commands[1].coordinate_id());
        EXPECT_EQ(commands[2].coordinate_id(), commands[3].coordinate_id());
    }
    std::filesystem::remove(path);
}
TEST(ProgramTransitionStoreTest, SQLiteCommandPublicationHeadReadsOnlyTailAndRejectsTailCorruption) {
    const auto path = (std::filesystem::temp_directory_path() / "neograph-command-head-corruption.db").string();
    std::filesystem::remove(path);
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, sqlite_v2_options());
        exercise_javascript_command_history(store);
        TestSqliteDatabase db(path);
        db.execute("UPDATE program_transition_javascript_command_log_v2 SET canonical_bytes = 'broken' WHERE sequence = 1");
        const auto head = store.load_command_publication_head("owner-a", "run-1");
        ASSERT_TRUE(head && head->latest_command);
        EXPECT_EQ(head->latest_command->sequence(), 4U);
        EXPECT_THROW((void)store.load_javascript_commands("owner-a", "run-1"), std::exception);
        db.execute("UPDATE program_transition_javascript_command_log_v2 SET sequence = 5 WHERE sequence = 4");
        EXPECT_THROW((void)store.load_command_publication_head("owner-a", "run-1"), std::invalid_argument);
        const ProgramTransitionPublication current{head->run_record, head->journal_record, {}, {}};
        EXPECT_THROW((void)store.compare_publish(
                         "owner-a", head->journal_record.id, 1,
                         javascript_command_publication(current, javascript_command_entry(5, false, 3), 70)),
                     std::invalid_argument);
        db.execute("UPDATE program_transition_javascript_command_log_v2 SET sequence = 4, coordinate_id = 'broken' WHERE sequence = 5");
        EXPECT_THROW((void)store.load_command_publication_head("owner-a", "run-1"), std::invalid_argument);
    }
    std::filesystem::remove(path);
}
TEST(ProgramTransitionStoreTest, SQLiteContextPublicationIsAtomicAcrossReopenAndCorruption) {
    static std::atomic<unsigned> sequence{0};
    const auto path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-context-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);

    auto initial = start_publication();
    initial.context_publication = context_publication(1);
    auto next = javascript_command_publication(initial, javascript_command_entry(1, false), 20);
    next.context_publication = context_publication(2, initial.context_publication->epoch.id());
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, sqlite_v2_options());
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, initial),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.compare_publish("owner-a", {}, 1, initial),
                  ProgramTransitionPublishResult::AlreadyPresent);
        ASSERT_EQ(store.compare_publish("owner-a", initial.journal_record.id, 1, next),
                  ProgramTransitionPublishResult::Published);
        const auto history = store.load_context_publications("owner-a", "run-1");
        ASSERT_EQ(history.size(), 2U);
        EXPECT_EQ(history[1].epoch.predecessor_id(), initial.context_publication->epoch.id());
        EXPECT_EQ(store.load_context_publications("owner-a", "run-1", 1).size(), 1U);
        EXPECT_TRUE(store.load_context_publications("owner-b", "run-1").empty());

        auto invalid = javascript_command_publication(next, javascript_command_entry(2, true), 30);
        invalid.context_publication = context_publication(4, next.context_publication->epoch.id());
        EXPECT_EQ(store.compare_publish("owner-a", next.journal_record.id, 1, invalid),
                  ProgramTransitionPublishResult::Conflict);
    }
    {
        TestSqliteDatabase database(path);
        EXPECT_EQ(database.scalar("SELECT COUNT(*) FROM program_transition_context_log_v1"), 2);
        database.execute("UPDATE program_transition_context_log_v1 SET canonical_bytes = x'7B7D' "
                         "WHERE owner_scope = 'owner-a' AND run_id = 'run-1' AND sequence = 2");
    }
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, sqlite_v2_options());
        EXPECT_THROW((void)store.load_context_publications("owner-a", "run-1"),
                     std::invalid_argument);
        auto retry = javascript_command_publication(next, javascript_command_entry(2, true), 30);
        retry.context_publication = context_publication(3, next.context_publication->epoch.id());
        EXPECT_THROW((void)store.compare_publish("owner-a", next.journal_record.id, 1, retry),
                     std::invalid_argument);
    }
    {
        TestSqliteDatabase database(path);
        EXPECT_EQ(database.scalar("SELECT COUNT(*) FROM program_transition_context_log_v1"), 2);
        EXPECT_EQ(database.scalar("SELECT COUNT(*) FROM program_transition_javascript_command_log_v2"),
                  1);
    }
    std::filesystem::remove(path);
}


TEST(ProgramTransitionStoreTest, SQLiteReopensDurableMigrationProof) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-migration-proof-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);

    auto source_start = start_publication();
    attach_initial_lineage(source_start);
    auto source = interrupted_effect_publication(source_start);
    attach_same_generation_lineage(source, *source_start.run_lineage);
    auto publication =
        start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(publication);
    publication.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(publication, *source.run_lineage);
    auto dropped = start_publication_for("run-3", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(dropped, std::nullopt, json(), false);
    dropped.migration_plan = publication.migration_plan;
    attach_fork_split(dropped, *source.run_lineage);
    auto downgraded = start_publication_for("run-4", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(downgraded, std::string("effect-call"), json{{"result", "recorded"}}, true,
                        true);
    downgraded.migration_plan = publication.migration_plan;
    attach_fork_split(downgraded, *source.run_lineage);
    const auto expected_id     = publication.migration_plan->id();
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, source_start),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish("owner-a", source_start.journal_record.id, 1, source),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.compare_publish("owner-a", {}, 1, dropped),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_EQ(store.compare_publish("owner-a", {}, 1, downgraded),
                  ProgramTransitionPublishResult::Conflict);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, publication),
                  ProgramTransitionPublishResult::Published);
        ASSERT_TRUE(store.load_migration_plan("owner-a", "run-2").has_value());
        EXPECT_EQ(store.load_migration_plan("owner-a", "run-2")->id(), expected_id);
    }
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path);
        const auto                   run = store.load("owner-a", "run-2");
        ASSERT_TRUE(run.has_value());
        ASSERT_TRUE(run->fork_receipt().has_value());
        const auto proof = store.load_migration_plan("owner-a", "run-2");
        ASSERT_TRUE(proof.has_value());
        EXPECT_EQ(proof->id(), expected_id);
    }
    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, SQLiteEffectOutboxSurvivesResumePublication) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-effect-history-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);

    const auto start       = start_publication();
    const auto interrupted = interrupted_effect_publication(start);
    const auto resumed     = resumed_effect_publication(interrupted);
    EXPECT_NO_THROW((void)resumed.serialize_canonical());
    EXPECT_TRUE(
        is_valid_program_journal_transition(interrupted.journal_record, resumed.journal_record));
    auto aggregate_events = interrupted.events;
    aggregate_events.insert(aggregate_events.end(), resumed.events.begin(), resumed.events.end());
    auto aggregate_effects = interrupted.effects;
    aggregate_effects.insert(aggregate_effects.end(), resumed.effects.begin(),
                             resumed.effects.end());
    const ProgramTransitionPublication aggregate{resumed.run_record, resumed.journal_record,
                                                 std::move(aggregate_events),
                                                 std::move(aggregate_effects), std::nullopt};
    EXPECT_NO_THROW((void)aggregate.serialize_canonical());
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, interrupted),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish("owner-a", interrupted.journal_record.id, 1, resumed),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.load_effects("owner-a", "run-1").size(), 1U);
    }
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path);
        EXPECT_EQ(store.load_effects("owner-a", "run-1").size(), 1U);
        ASSERT_TRUE(store.load("owner-a", "run-1").has_value());
        EXPECT_EQ(store.load("owner-a", "run-1")->continuation().state, ContinuationState::Running);
    }
    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, SQLiteChildRelationSurvivesReopen) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-child-transition-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);

    const auto start = relation_parent_start();
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-run-1")).status,
                  ProgramChildRelationStatus::Applied);
        EXPECT_EQ(store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-run-1")).status,
                  ProgramChildRelationStatus::AlreadyPresent);
    }
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path);
        const auto                   run = store.load("owner-a", "run-1");
        ASSERT_TRUE(run.has_value());
        ASSERT_EQ(children_of(store, "owner-a", *run).size(), 1U);
        EXPECT_EQ(children_of(store, "owner-a", *run).front().child_run_id, "child-run-1");
        EXPECT_EQ(store.latest("owner-a", "run-1")->id, start.journal_record.id);
        const auto head = store.load_child_relation_head("owner-a", "run-1");
        ASSERT_TRUE(head.has_value());
        EXPECT_EQ(head->count(), 1U);
    }
    std::filesystem::remove(path);
}

// A database written before the children left the run record: the children inside the stored record become relation
// rows when the store opens, once, and the record itself is not rewritten.
TEST(ProgramTransitionStoreTest, SQLiteOpenMaterializesTheChildrenOfAStoredRecord) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-legacy-children-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);

    const auto start = relation_parent_start();
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, sqlite_v2_options());
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    }
    const auto dispatched   = relation_child("child-a", ProgramChildState::Dispatched);
    const auto publishing   = relation_child("child-b", ProgramChildState::Publishing);
    const auto legacy_bytes = legacy_run_record_bytes(start.run_record, {dispatched, publishing});
    ASSERT_EQ(ProgramRunRecord::parse(legacy_bytes).legacy_children_for_migration().size(), 2U);
    std::string hex;
    for (const unsigned char byte : legacy_bytes) {
        static const char digits[] = "0123456789abcdef";
        hex += digits[byte >> 4];
        hex += digits[byte & 15];
    }
    {
        TestSqliteDatabase database(path);
        database.execute("UPDATE program_transition_run_heads_v2 SET run_record_bytes = X'" + hex +
                         "' WHERE run_id = 'run-1'");
        database.execute("DROP TABLE IF EXISTS program_child_relation_migration_v1");
    }
    for (int open = 0; open < 2; ++open) {  // the second open finds the marker and writes nothing
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, sqlite_v2_options());
        const auto head = store.load_child_relation_head("owner-a", "run-1");
        ASSERT_TRUE(head.has_value());
        EXPECT_EQ(head->count(), 2U);
        EXPECT_EQ(head->open_count(), 2U);
        EXPECT_FALSE(head->closed());
        EXPECT_EQ(head->epoch(), 2U);
        RunBudget both = relation_child_reservation();
        both.wall_time_ms *= 2; both.model_tokens *= 2; both.monetary_microunits *= 2;
        both.max_program_operations *= 2; both.max_core_steps *= 2; both.max_total_children *= 2;
        EXPECT_EQ(head->committed_budget(), both);
        const auto rows = store.load_child_relations("owner-a", "run-1");
        ASSERT_EQ(rows.size(), 2U);
        EXPECT_EQ(rows[0].child().child_run_id, "child-a");
        EXPECT_EQ(rows[0].child().state, ProgramChildState::Dispatched);
        EXPECT_EQ(rows[1].child().child_run_id, "child-b");
        EXPECT_EQ(rows[1].ordinal(), 1U);
        // The relation rows are live: a stored child ends like any other.
        if (open == 0) {
            const auto run = store.load("owner-a", "run-1");
            ASSERT_TRUE(run.has_value());
            EXPECT_EQ(run->serialize_canonical(), legacy_bytes);
        }
    }
    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, SQLiteStoresTransitionDeltasAndReopens) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-transition-delta-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);

    const auto start = start_publication();
    const auto child = next_parent_publication(start);
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, sqlite_v2_options());
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, child),
                  ProgramTransitionPublishResult::Published);
    }
    {
        TestSqliteDatabase database(path);
        EXPECT_EQ(database.scalar("SELECT COUNT(*) FROM program_transition_run_heads_v2"), 1);
        EXPECT_EQ(database.scalar("SELECT COUNT(*) FROM program_transition_event_log_v2"), 1);
        EXPECT_EQ(database.scalar("SELECT COUNT(*) FROM program_transition_effect_log_v2"), 0);
        EXPECT_EQ(database.scalar("SELECT COUNT(*) FROM sqlite_master "
                                  "WHERE type = 'table' AND name = 'program_transition_runs'"),
                  0);
    }
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, sqlite_v2_options());
        const auto                   run = store.load("owner-a", "run-1");
        ASSERT_TRUE(run.has_value());
        EXPECT_FALSE(run->terminal_result().has_value());
        EXPECT_EQ(store.latest("owner-a", "run-1")->id, child.journal_record.id);
        EXPECT_EQ(store.load_events("owner-a", "run-1").size(), 1U);
        EXPECT_TRUE(store.load_events("owner-a", "run-1", 1).empty());
        EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, child),
                  ProgramTransitionPublishResult::AlreadyPresent);
    }
    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, SQLiteMigratesLegacySnapshotToDeltaLog) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-transition-legacy-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);

    const auto start         = start_publication();
    const auto interrupted   = interrupted_effect_publication(start);
    const auto resumed       = resumed_effect_publication(interrupted);
    auto       legacy_events = start.events;
    legacy_events.insert(legacy_events.end(), interrupted.events.begin(), interrupted.events.end());
    const ProgramTransitionPublication legacy{interrupted.run_record, interrupted.journal_record,
                                              std::move(legacy_events), interrupted.effects,
                                              std::nullopt};
    json                               legacy_retry_body = json::object();
    for (const auto& [key, value] : publication_reference_body(interrupted).items()) {
        if (key != "commands") legacy_retry_body[key] = value;
    }
    const auto legacy_retry_bytes = detail::canonical_json_bytes(legacy_retry_body);
    {
        TestSqliteDatabase database(path);
        database.execute(
            "CREATE TABLE program_transition_runs ("
            "owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, "
            "canonical_bytes BLOB NOT NULL, last_publication_bytes BLOB NOT NULL, "
            "PRIMARY KEY(owner_scope, run_id))");
        database.insert_legacy("owner-a", "run-1", legacy.serialize_canonical(),
                               legacy_retry_bytes);
    }
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, sqlite_v2_options());
        const auto                   run = store.load("owner-a", "run-1");
        ASSERT_TRUE(run.has_value());
        EXPECT_EQ(run->continuation().state, ContinuationState::Interrupted);
        EXPECT_EQ(store.latest("owner-a", "run-1")->id, interrupted.journal_record.id);
        EXPECT_EQ(store.load_events("owner-a", "run-1").size(), 2U);
        EXPECT_EQ(store.load_effects("owner-a", "run-1").size(), 1U);
        EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, interrupted),
                  ProgramTransitionPublishResult::AlreadyPresent);
        EXPECT_EQ(store.compare_publish("owner-a", interrupted.journal_record.id, 1, resumed),
                  ProgramTransitionPublishResult::Published);
    }
    {
        TestSqliteDatabase database(path);
        EXPECT_EQ(database.scalar("SELECT COUNT(*) FROM program_transition_run_heads_v2"), 1);
        EXPECT_EQ(database.scalar("SELECT COUNT(*) FROM program_transition_event_log_v2"), 3);
        EXPECT_EQ(database.scalar("SELECT COUNT(*) FROM program_transition_effect_log_v2"), 1);
    }
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, sqlite_v2_options());
        const auto                   run = store.load("owner-a", "run-1");
        ASSERT_TRUE(run.has_value());
        EXPECT_EQ(run->continuation().state, ContinuationState::Running);
        EXPECT_EQ(store.latest("owner-a", "run-1")->id, resumed.journal_record.id);
        EXPECT_EQ(store.load_events("owner-a", "run-1", 2).size(), 1U);
        EXPECT_EQ(store.load_effects("owner-a", "run-1").size(), 1U);
    }
    std::filesystem::remove(path);
    {
        ProgramTransitionPublication bad_legacy = legacy;
        bad_legacy.commands = {javascript_command_entry(1, false, 1),
                               javascript_command_entry(2, true, 2)};
        TestSqliteDatabase database(path);
        database.execute(
            "CREATE TABLE program_transition_runs ("
            "owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, "
            "canonical_bytes BLOB NOT NULL, last_publication_bytes BLOB NOT NULL, "
            "PRIMARY KEY(owner_scope, run_id))");
        database.insert_legacy("owner-a", "run-1", bad_legacy.serialize_canonical(),
                               legacy_retry_bytes);
    }
    EXPECT_THROW((void)SQLiteProgramTransitionStore(path), std::invalid_argument);
    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, SQLiteMigratesALegacyRowWhoseEnvelopesHaveNoCommandJournal) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-transition-legacy-journal-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);

    const auto start         = start_publication();
    const auto interrupted   = interrupted_effect_publication(start);
    auto       legacy_events = start.events;
    legacy_events.insert(legacy_events.end(), interrupted.events.begin(), interrupted.events.end());
    const ProgramTransitionPublication legacy{interrupted.run_record, interrupted.journal_record,
                                              std::move(legacy_events), interrupted.effects,
                                              std::nullopt};
    // Both texts of the legacy row are stored the way that layout stored them: with no command journal member.
    const auto without_commands = [](const std::string& bytes) {
        json body = json::object();
        for (const auto& [key, value] : detail::parse_json_strict(bytes).items()) {
            if (key != "commands") body[key] = value;
        }
        return detail::canonical_json_bytes(body);
    };
    {
        TestSqliteDatabase database(path);
        database.execute(
            "CREATE TABLE program_transition_runs ("
            "owner_scope TEXT NOT NULL, run_id TEXT NOT NULL, "
            "canonical_bytes BLOB NOT NULL, last_publication_bytes BLOB NOT NULL, "
            "PRIMARY KEY(owner_scope, run_id))");
        database.insert_legacy("owner-a", "run-1", without_commands(legacy.serialize_canonical()),
                               without_commands(interrupted.serialize_canonical()));
    }
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path);
        const auto                   run = store.load("owner-a", "run-1");
        ASSERT_TRUE(run.has_value());
        EXPECT_EQ(run->continuation().state, ContinuationState::Interrupted);
        EXPECT_EQ(store.latest("owner-a", "run-1")->id, interrupted.journal_record.id);
        EXPECT_EQ(store.load_events("owner-a", "run-1").size(), 2U);
        EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, interrupted),
                  ProgramTransitionPublishResult::AlreadyPresent);
    }
    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, SQLiteConcurrentCasAcrossConnectionsHasOneWinner) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-transition-cas-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> first(path);
        OwnedTransitionStore<SQLiteProgramTransitionStore> second(path);
        const auto                   start = start_publication();
        ASSERT_EQ(first.compare_publish("owner-a", {}, 1, start),
                  ProgramTransitionPublishResult::Published);
        const auto   completed = terminal_publication(start, ProgramTerminalStatus::Completed,
                                                      ContinuationState::Completed, 20);
        const auto   failed    = terminal_publication(start, ProgramTerminalStatus::Failed,
                                                      ContinuationState::Failed, 21);
#if NEOGRAPH_BUILD_THREADS
        std::barrier ready(3);
        auto         publish = [&](BlockingProgramTransitionStore& store,
                           ProgramTransitionPublication  publication) {
            ready.arrive_and_wait();
            return store.compare_publish("owner-a", start.journal_record.id,
                                                 1, std::move(publication));
        };
        auto a = std::async(std::launch::async, [&] { return publish(first, completed); });
        auto b = std::async(std::launch::async, [&] { return publish(second, failed); });
        ready.arrive_and_wait();
        const auto a_result = a.get();
        const auto b_result = b.get();
#else
        const auto a_result = first.compare_publish("owner-a", start.journal_record.id, 1, completed);
        const auto b_result = second.compare_publish("owner-a", start.journal_record.id, 1, failed);
#endif
        EXPECT_TRUE((a_result == ProgramTransitionPublishResult::Published &&
                     b_result == ProgramTransitionPublishResult::Conflict) ||
                    (b_result == ProgramTransitionPublishResult::Published &&
                     a_result == ProgramTransitionPublishResult::Conflict));

        const auto run = first.load("owner-a", "run-1");
        ASSERT_TRUE(run.has_value());
        ASSERT_TRUE(run->terminal_result().has_value());
        EXPECT_TRUE(run->terminal_result()->status() == ProgramTerminalStatus::Completed ||
                    run->terminal_result()->status() == ProgramTerminalStatus::Failed);
    }
    std::filesystem::remove(path);
}

std::string serialize_stored_context_publication_bytes_for_test(
    const ProgramContextPublication& context) {
    auto artifacts = json::array();
    for (const auto& artifact : context.artifacts) {
        artifacts.push_back(detail::parse_json_strict(artifact.serialize_canonical()));
    }
    return detail::canonical_json_bytes(json{
        {"artifacts", std::move(artifacts)},
        {"assembly_receipt",
         detail::parse_json_strict(context.assembly_receipt.serialize_canonical())},
        {"epoch", detail::parse_json_strict(context.epoch.serialize_canonical())},
    });
}

neograph::HookOutboxEntry pending_hook_outbox_entry_for_run(std::string run_id) {
    const auto runtime = neograph::RuntimeEvent::create(
        {{}, 1, neograph::HookPhase::BeforeTerminalPublication, "program_terminal",
         "owner-a", std::move(run_id), json::object()});
    const auto invocation = neograph::HookInvocation::create(
        {{}, digest('f'), runtime.id(), "audit",
         neograph::HookPhase::BeforeTerminalPublication,
         neograph::HookDelivery::BlockingMandatory, neograph::HookFailureMode::FailClosed,
         neograph::HookIdempotency::NonIdempotent, neograph::ToolEffectClass::ExternalWrite,
         {}, {}, json::object()});
    return neograph::HookOutboxEntry::create(
        {invocation, runtime, neograph::HookExecutionState::Pending, 0, 2,
         std::chrono::system_clock::time_point(std::chrono::milliseconds(1000000))});
}

std::string hex_encode_bytes_for_test(std::string_view bytes) {
    static const char digits[] = "0123456789abcdef";
    std::string       hex;
    hex.reserve(bytes.size() * 2);
    for (const unsigned char byte : bytes) {
        hex.push_back(digits[byte >> 4]);
        hex.push_back(digits[byte & 15]);
    }
    return hex;
}

template <class FirstStore, class SecondStore, class CorruptContextRow, class CorruptHookRow>
void check_stored_history_checks_follow_appends_and_unvouched_heads(
    FirstStore& first, SecondStore& second, CorruptContextRow&& corrupt_context_row,
    CorruptHookRow&& corrupt_hook_row, const std::string& prefix) {
    const std::string owner       = "owner-a";
    const std::string intact_run  = prefix + "-intact";
    const std::string context_run = prefix + "-context";
    const std::string writer_run  = prefix + "-writer";
    const std::string hook_run    = prefix + "-hook";

    // Missing run and intact run pass verify_stored_history.
    EXPECT_NO_THROW(first.verify_stored_history(owner, prefix + "-missing"));
    auto intact_start                = start_publication_for(intact_run, digest('1'), digest('2'), budget(), 100);
    intact_start.context_publication = context_publication(1, std::nullopt, {}, intact_run);
    intact_start.hook_outbox_entries = {pending_hook_outbox_entry_for_run(intact_run)};
    attach_initial_lineage(intact_start);
    ASSERT_EQ(first.compare_publish(owner, {}, 1, intact_start),
              ProgramTransitionPublishResult::Published);
    EXPECT_NO_THROW(first.verify_stored_history(owner, intact_run));
    EXPECT_NO_THROW(second.verify_stored_history(owner, intact_run));

    // Publish two context epochs on `first`, then corrupt the second epoch's stored row so its
    // predecessor_id no longer matches the first epoch.
    auto ctx_start                = start_publication_for(context_run, digest('1'), digest('2'), budget(), 200);
    ctx_start.context_publication = context_publication(1, std::nullopt, {}, context_run);
    attach_initial_lineage(ctx_start);
    ASSERT_EQ(first.compare_publish(owner, {}, 1, ctx_start),
              ProgramTransitionPublishResult::Published);

    auto ctx_second =
        javascript_command_publication(ctx_start, javascript_command_entry(1, false), 210);
    ctx_second.context_publication =
        context_publication(2, ctx_start.context_publication->epoch.id(), {}, context_run);
    attach_same_generation_lineage(ctx_second, *ctx_start.run_lineage);
    ASSERT_EQ(first.compare_publish(owner, ctx_start.journal_record.id, 1, ctx_second),
              ProgramTransitionPublishResult::Published);

    const auto corrupt_epoch_two = context_publication(2, digest('e'), {}, context_run);
    corrupt_context_row(context_run, 2,
                        serialize_stored_context_publication_bytes_for_test(corrupt_epoch_two));

    // (5) verify_stored_history on the corrupted context run throws std::invalid_argument naming "context".
    try {
        first.verify_stored_history(owner, context_run);
        ADD_FAILURE() << "expected verify_stored_history to reject corrupted context history";
    } catch (const std::invalid_argument& error) {
        EXPECT_NE(std::string_view(error.what()).find("context"), std::string_view::npos)
            << error.what();
    }

    // (2) A non-appending publication on the vouching instance `first` returns Published.
    auto ctx_non_appending =
        javascript_command_publication(ctx_second, javascript_command_entry(2, true), 220);
    attach_same_generation_lineage(ctx_non_appending, *ctx_second.run_lineage);
    ASSERT_EQ(first.compare_publish(owner, ctx_second.journal_record.id, 1, ctx_non_appending),
              ProgramTransitionPublishResult::Published);
    ASSERT_TRUE(first.store().own_head_hint(owner, context_run).has_value());

    // (3) A non-appending publication on a second store instance (no hint) returns Conflict.
    auto ctx_from_second = javascript_command_publication(
        ctx_non_appending, javascript_command_entry(3, false, 2), 230);
    attach_same_generation_lineage(ctx_from_second, *ctx_non_appending.run_lineage);
    EXPECT_EQ(second.compare_publish(owner, ctx_non_appending.journal_record.id, 1, ctx_from_second),
              ProgramTransitionPublishResult::Conflict);

    // (1) A third context-appending publication on the vouching instance `first` returns Conflict.
    ASSERT_TRUE(first.store().own_head_hint(owner, context_run).has_value());
    auto ctx_third_append = javascript_command_publication(
        ctx_non_appending, javascript_command_entry(3, false, 2), 235);
    ctx_third_append.context_publication =
        context_publication(3, ctx_second.context_publication->epoch.id(), {}, context_run);
    attach_same_generation_lineage(ctx_third_append, *ctx_non_appending.run_lineage);
    EXPECT_EQ(first.compare_publish(owner, ctx_non_appending.journal_record.id, 1, ctx_third_append),
              ProgramTransitionPublishResult::Conflict);

    // (4) After `first`'s hint is dropped (by a second writer's publication or by a takeover), a
    // non-appending publication on `first` returns Conflict.
    auto writer_start                = start_publication_for(writer_run, digest('1'), digest('2'), budget(), 300);
    writer_start.context_publication = context_publication(1, std::nullopt, {}, writer_run);
    attach_initial_lineage(writer_start);
    ASSERT_EQ(first.compare_publish(owner, {}, 1, writer_start),
              ProgramTransitionPublishResult::Published);
    auto writer_second =
        javascript_command_publication(writer_start, javascript_command_entry(1, false), 310);
    writer_second.context_publication =
        context_publication(2, writer_start.context_publication->epoch.id(), {}, writer_run);
    attach_same_generation_lineage(writer_second, *writer_start.run_lineage);
    ASSERT_EQ(first.compare_publish(owner, writer_start.journal_record.id, 1, writer_second),
              ProgramTransitionPublishResult::Published);
    // Second writer advances the head before corruption so `first`'s hint lags behind the stored head.
    auto writer_third =
        javascript_command_publication(writer_second, javascript_command_entry(2, true), 320);
    attach_same_generation_lineage(writer_third, *writer_second.run_lineage);
    ASSERT_EQ(second.compare_publish(owner, writer_second.journal_record.id, 1, writer_third),
              ProgramTransitionPublishResult::Published);
    corrupt_context_row(
        writer_run, 2,
        serialize_stored_context_publication_bytes_for_test(
            context_publication(2, digest('e'), {}, writer_run)));
    auto writer_from_first =
        javascript_command_publication(writer_third, javascript_command_entry(3, false, 2), 330);
    attach_same_generation_lineage(writer_from_first, *writer_third.run_lineage);
    EXPECT_EQ(first.compare_publish(owner, writer_third.journal_record.id, 1, writer_from_first),
              ProgramTransitionPublishResult::Conflict);

    // Also verify takeover drops `first`'s hint and causes a non-appending publication on `first` to return Conflict.
    ASSERT_EQ(first.compare_publish_takeover(owner, context_run, ctx_non_appending.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(first.store().own_head_hint(owner, context_run).has_value());
    const auto taken_over_head = first.load_run_publication_head(owner, context_run);
    ASSERT_TRUE(taken_over_head.has_value());
    ProgramTransitionPublication taken_over_pub{taken_over_head->run_record,
                                                taken_over_head->journal_record};
    taken_over_pub.run_lineage = ctx_non_appending.run_lineage;
    auto after_takeover =
        javascript_command_publication(taken_over_pub, javascript_command_entry(3, false, 2), 240);
    attach_same_generation_lineage(after_takeover, *taken_over_pub.run_lineage);
    EXPECT_EQ(first.compare_publish(owner, taken_over_head->journal_record.id, 2, after_takeover),
              ProgramTransitionPublishResult::Conflict);

    // (6) Hook-history test of the same shape as 1/2/4.
    const auto hook_pending = pending_hook_outbox_entry_for_run(hook_run);
    // A dispatched entry holds a lease bounded by the deadline.
    auto dispatched_data             = hook_pending.data();
    dispatched_data.state            = neograph::HookExecutionState::Dispatched;
    dispatched_data.attempt_count    = 1;
    dispatched_data.fencing_token    = 1;
    dispatched_data.lease_expires_at = dispatched_data.deadline;
    const auto hook_dispatched       = neograph::HookOutboxEntry::create(std::move(dispatched_data));
    const auto hook_succeeded =
        hook_outbox_entry_with_state(hook_pending, neograph::HookExecutionState::Succeeded);

    auto hook_start                = start_publication_for(hook_run, digest('1'), digest('2'), budget(), 400);
    hook_start.hook_outbox_entries = {hook_pending};
    attach_initial_lineage(hook_start);
    ASSERT_EQ(first.compare_publish(owner, {}, 1, hook_start),
              ProgramTransitionPublishResult::Published);

    auto hook_second =
        javascript_command_publication(hook_start, javascript_command_entry(1, false), 410);
    hook_second.hook_outbox_entries = {hook_dispatched};
    attach_same_generation_lineage(hook_second, *hook_start.run_lineage);
    ASSERT_EQ(first.compare_publish(owner, hook_start.journal_record.id, 1, hook_second),
              ProgramTransitionPublishResult::Published);

    // Corrupt stored hook row 2 so stored history attempts Pending -> Succeeded without Dispatched.
    corrupt_hook_row(hook_run, 2, hook_succeeded.serialize_canonical());

    try {
        first.verify_stored_history(owner, hook_run);
        ADD_FAILURE() << "expected verify_stored_history to reject corrupted hook history";
    } catch (const std::invalid_argument& error) {
        EXPECT_NE(std::string_view(error.what()).find("hook"), std::string_view::npos)
            << error.what();
    }

    const auto hook_publication_refused = [&](auto& store, std::string_view expected_head,
                                              std::uint64_t fence,
                                              const ProgramTransitionPublication& pub) {
        try {
            return store.compare_publish(owner, expected_head, fence, pub) ==
                   ProgramTransitionPublishResult::Conflict;
        } catch (const std::invalid_argument& error) {
            return std::string_view(error.what()).find("hook") != std::string_view::npos;
        }
    };

    // Non-appending publication on vouching `first` publishes without reading stored hook rows.
    auto hook_non_appending =
        javascript_command_publication(hook_second, javascript_command_entry(2, true), 420);
    attach_same_generation_lineage(hook_non_appending, *hook_second.run_lineage);
    ASSERT_EQ(first.compare_publish(owner, hook_second.journal_record.id, 1, hook_non_appending),
              ProgramTransitionPublishResult::Published);
    ASSERT_TRUE(first.store().own_head_hint(owner, hook_run).has_value());

    // Fresh instance `second` (no hint) is refused on a non-appending publication.
    auto hook_from_second = javascript_command_publication(
        hook_non_appending, javascript_command_entry(3, false, 2), 430);
    attach_same_generation_lineage(hook_from_second, *hook_non_appending.run_lineage);
    EXPECT_TRUE(hook_publication_refused(
        second, hook_non_appending.journal_record.id, 1, hook_from_second));

    // Appending hook publication on vouching `first` is refused.
    ASSERT_TRUE(first.store().own_head_hint(owner, hook_run).has_value());
    auto hook_appending = javascript_command_publication(
        hook_non_appending, javascript_command_entry(3, false, 2), 435);
    hook_appending.hook_outbox_entries = {hook_succeeded};
    attach_same_generation_lineage(hook_appending, *hook_non_appending.run_lineage);
    EXPECT_TRUE(hook_publication_refused(
        first, hook_non_appending.journal_record.id, 1, hook_appending));

    // After takeover drops `first`'s hint, a non-appending publication on `first` is also refused.
    ASSERT_EQ(first.compare_publish_takeover(owner, hook_run, hook_non_appending.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    const auto hook_taken_over = first.load_run_publication_head(owner, hook_run);
    ASSERT_TRUE(hook_taken_over.has_value());
    ProgramTransitionPublication hook_taken_over_pub{hook_taken_over->run_record,
                                                     hook_taken_over->journal_record};
    hook_taken_over_pub.run_lineage = hook_non_appending.run_lineage;
    auto hook_after_takeover = javascript_command_publication(
        hook_taken_over_pub, javascript_command_entry(3, false, 2), 440);
    attach_same_generation_lineage(hook_after_takeover, *hook_taken_over_pub.run_lineage);
    EXPECT_TRUE(hook_publication_refused(
        first, hook_taken_over->journal_record.id, 2, hook_after_takeover));
}

// A run whose stored context chain lost its first epoch: reading the stored history is refused, and a context
// publication that would extend the chain is refused as a Conflict.
template <class Store, class DeleteContextRow>
void check_stored_context_chain_without_its_first_epoch(Store& store, DeleteContextRow&& delete_context_row,
                                                        const std::string& run_id) {
    const std::string owner = "owner-a";
    auto start = start_publication_for(run_id, digest('1'), digest('2'), budget(), 500);
    start.context_publication = context_publication(1, std::nullopt, {}, run_id);
    attach_initial_lineage(start);
    ASSERT_EQ(store.compare_publish(owner, {}, 1, start), ProgramTransitionPublishResult::Published);
    auto second = javascript_command_publication(start, javascript_command_entry(1, false), 510);
    second.context_publication = context_publication(2, start.context_publication->epoch.id(), {}, run_id);
    attach_same_generation_lineage(second, *start.run_lineage);
    ASSERT_EQ(store.compare_publish(owner, start.journal_record.id, 1, second),
              ProgramTransitionPublishResult::Published);
    EXPECT_NO_THROW(store.verify_stored_history(owner, run_id));
    EXPECT_EQ(store.load_context_publications(owner, run_id).size(), 2U);

    delete_context_row(run_id, 1);

    EXPECT_THROW(store.verify_stored_history(owner, run_id), std::invalid_argument);
    EXPECT_THROW((void)store.load_context_publications(owner, run_id), std::invalid_argument);
    auto third = javascript_command_publication(second, javascript_command_entry(2, true), 520);
    third.context_publication = context_publication(3, second.context_publication->epoch.id(), {}, run_id);
    attach_same_generation_lineage(third, *second.run_lineage);
    EXPECT_EQ(store.compare_publish(owner, second.journal_record.id, 1, third),
              ProgramTransitionPublishResult::Conflict);
}

TEST(ProgramTransitionStoreTest, SQLiteStoredContextChainWithoutItsFirstEpochIsRefused) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-transition-chain-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, sqlite_v2_options());
        check_stored_context_chain_without_its_first_epoch(
            store,
            [&](const std::string& run_id, std::uint64_t seq) {
                TestSqliteDatabase db(path);
                db.execute("DELETE FROM program_transition_context_log_v1 WHERE owner_scope = 'owner-a' "
                           "AND run_id = '" + run_id + "' AND sequence = " + std::to_string(seq));
            },
            "sqlite-chain");
    }
    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, SQLiteStoredHistoryChecksFollowAppendsAndUnvouchedHeads) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-transition-vouch-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> first(path, sqlite_v2_options());
        OwnedTransitionStore<SQLiteProgramTransitionStore> second(path, sqlite_v2_options());
        const auto corrupt_context = [&](const std::string& run_id, std::uint64_t seq,
                                         const std::string& bytes) {
            TestSqliteDatabase db(path);
            db.execute("UPDATE program_transition_context_log_v1 SET canonical_bytes = X'" +
                       hex_encode_bytes_for_test(bytes) +
                       "' WHERE owner_scope = 'owner-a' AND run_id = '" + run_id +
                       "' AND sequence = " + std::to_string(seq));
        };
        const auto corrupt_hook = [&](const std::string& run_id, std::uint64_t seq,
                                      const std::string& bytes) {
            TestSqliteDatabase db(path);
            db.execute("UPDATE program_transition_hook_outbox_log_v1 SET canonical_bytes = X'" +
                       hex_encode_bytes_for_test(bytes) +
                       "' WHERE owner_scope = 'owner-a' AND run_id = '" + run_id +
                       "' AND sequence = " + std::to_string(seq));
        };
        check_stored_history_checks_follow_appends_and_unvouched_heads(
            first, second, corrupt_context, corrupt_hook, "sqlite-vouch");
    }
    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, InMemoryMultiPublicationContextAppendChecksPredecessor) {
    OwnedTransitionStore<InMemoryProgramTransitionStore> store;
    const std::string                                    owner  = "owner-a";
    const std::string                                    run_id = "inmem-context-chain";

    auto first                = start_publication_for(run_id, digest('1'), digest('2'), budget(), 100);
    first.context_publication = context_publication(1, std::nullopt, {}, run_id);
    attach_initial_lineage(first);
    ASSERT_EQ(store.compare_publish(owner, {}, 1, first),
              ProgramTransitionPublishResult::Published);

    auto second = javascript_command_publication(first, javascript_command_entry(1, false), 110);
    second.context_publication =
        context_publication(2, first.context_publication->epoch.id(), {}, run_id);
    attach_same_generation_lineage(second, *first.run_lineage);
    ASSERT_EQ(store.compare_publish(owner, first.journal_record.id, 1, second),
              ProgramTransitionPublishResult::Published);

    // Third epoch pointing to the first epoch instead of the second is rejected with Conflict.
    auto wrong_predecessor =
        javascript_command_publication(second, javascript_command_entry(2, true), 120);
    wrong_predecessor.context_publication =
        context_publication(3, first.context_publication->epoch.id(), {}, run_id);
    attach_same_generation_lineage(wrong_predecessor, *second.run_lineage);
    EXPECT_EQ(store.compare_publish(owner, second.journal_record.id, 1, wrong_predecessor),
              ProgramTransitionPublishResult::Conflict);

    // Third epoch pointing to the second epoch's id publishes.
    auto valid_third =
        javascript_command_publication(second, javascript_command_entry(2, true), 125);
    valid_third.context_publication =
        context_publication(3, second.context_publication->epoch.id(), {}, run_id);
    attach_same_generation_lineage(valid_third, *second.run_lineage);
    EXPECT_EQ(store.compare_publish(owner, second.journal_record.id, 1, valid_third),
              ProgramTransitionPublishResult::Published);
    EXPECT_NO_THROW(store.verify_stored_history(owner, run_id));
}

TEST(ProgramTransitionStoreTest, SQLiteV2RoundTripsExplicitShallowRunRecordsAndChildRelations) {
    static std::atomic<unsigned> sequence{0};
    const auto path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-shallow-sqlite-v2-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);

    auto parent        = relation_parent_start();
    parent.run_record  = ProgramRunRecord::create(
        copy_run_record_data(parent.run_record), IdentityRule::Shallow);
    attach_initial_lineage(parent);

    auto spawn         = relation_spawn_publication("child-1", 1);
    spawn.run_record   = ProgramRunRecord::create(
        copy_run_record_data(spawn.run_record), IdentityRule::Shallow);
    attach_child_lineage(spawn);

    auto terminal       = relation_child_terminal(spawn, "child-1");
    terminal.run_record = ProgramRunRecord::create(
        copy_run_record_data(terminal.run_record), IdentityRule::Shallow);
    attach_same_generation_lineage(terminal, *spawn.run_lineage);
    ProgramChildRelationPart completion_part;
    completion_part.completion = ProgramChildRelationCompletion{
        "run-1", 1, 1, relation_child_after(relation_child("child-1"), ProgramChildState::Completed)};
    terminal.child_relations = std::move(completion_part);

    auto f2_start       = start_publication_for("run-f2", digest('1'), digest('2'), budget(), 10);
    f2_start.run_record = ProgramRunRecord::create(
        copy_run_record_data(f2_start.run_record), IdentityRule::Shallow);
    std::optional<ProgramTransitionPublication> f2_taken;

    std::vector<ProgramChildRelation> expected_v2_rows;
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, sqlite_v2_options());
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, parent),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, parent),
                  ProgramTransitionPublishResult::AlreadyPresent);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, spawn),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.insert_child_relation(
                           "owner-a", "run-1", 1,
                           relation_child("child-2", ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(store.compare_publish("owner-a", spawn.journal_record.id, 1, terminal),
                  ProgramTransitionPublishResult::Published);

        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, f2_start),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_takeover("owner-a", "run-f2", f2_start.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
        const auto taken_head = store.load_run_publication_head("owner-a", "run-f2");
        ASSERT_TRUE(taken_head.has_value());
        auto f2_j = ProgramJournalRecord::create(
            {taken_head->journal_record.id, "run-f2", digest('1'), digest('2'),
             taken_head->journal_record.sequence + 1, {"root", ContinuationState::Running, 1, 2},
             budget(), {}, std::nullopt, 20});
        auto f2_data         = copy_run_record_data(taken_head->run_record);
        f2_data.continuation = f2_j.continuation;
        f2_data.journal_head = f2_j.id;
        f2_data.updated_at_ms = 20;
        f2_taken              = ProgramTransitionPublication{
            ProgramRunRecord::create(std::move(f2_data), IdentityRule::Shallow),
            std::move(f2_j), {}, {}};
        ASSERT_EQ(store.compare_publish("owner-a", taken_head->journal_record.id, 2, *f2_taken),
                  ProgramTransitionPublishResult::Published);

        const auto stored_rows = store.load_child_relations("owner-a", "run-1");
        ASSERT_EQ(stored_rows.size(), 2U);
        expected_v2_rows.push_back(
            ProgramChildRelation::create(stored_rows[0].data(), IdentityRule::Shallow));
        expected_v2_rows.push_back(
            ProgramChildRelation::create(stored_rows[1].data(), IdentityRule::Shallow));
    }

    {
        sqlite3* db = nullptr;
        ASSERT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK);
        detail::SqliteStoreShadowAccess::register_writer_generation(db);
        sqlite3_stmt* stmt = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(
                      db,
                      "UPDATE program_child_relations_v1 SET row_bytes = ?1 "
                      "WHERE owner_scope = 'owner-a' AND parent_run_id = 'run-1' AND child_run_id = ?2",
                      -1, &stmt, nullptr),
                  SQLITE_OK);
        for (const auto& v2_row : expected_v2_rows) {
            const auto bytes = v2_row.serialize_canonical();
            ASSERT_EQ(sqlite3_reset(stmt), SQLITE_OK);
            ASSERT_EQ(sqlite3_clear_bindings(stmt), SQLITE_OK);
            ASSERT_EQ(sqlite3_bind_blob(stmt, 1, bytes.data(), static_cast<int>(bytes.size()),
                                        SQLITE_TRANSIENT),
                      SQLITE_OK);
            ASSERT_EQ(sqlite3_bind_text(stmt, 2, v2_row.child_run_id().c_str(),
                                        static_cast<int>(v2_row.child_run_id().size()),
                                        SQLITE_TRANSIENT),
                      SQLITE_OK);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
            EXPECT_EQ(sqlite3_changes(db), 1);
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
    }

    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> reopened(path, sqlite_v2_options());
        const auto loaded_parent = reopened.load("owner-a", "run-1");
        ASSERT_TRUE(loaded_parent.has_value());
        EXPECT_EQ(loaded_parent->id(), parent.run_record.id());
        EXPECT_EQ(loaded_parent->serialize_canonical(), parent.run_record.serialize_canonical());

        const auto loaded_child = reopened.load("owner-a", "child-1");
        ASSERT_TRUE(loaded_child.has_value());
        EXPECT_EQ(loaded_child->id(), terminal.run_record.id());
        EXPECT_EQ(loaded_child->serialize_canonical(), terminal.run_record.serialize_canonical());

        const auto loaded_f2 = reopened.load("owner-a", "run-f2");
        ASSERT_TRUE(loaded_f2.has_value());
        EXPECT_EQ(loaded_f2->id(), f2_taken->run_record.id());
        EXPECT_EQ(loaded_f2->serialize_canonical(), f2_taken->run_record.serialize_canonical());

        const auto rows = reopened.load_child_relations("owner-a", "run-1");
        ASSERT_EQ(rows.size(), 2U);
        for (std::size_t i = 0; i < 2U; ++i) {
            EXPECT_EQ(rows[i].id(), expected_v2_rows[i].id());
            EXPECT_EQ(rows[i].serialize_canonical(), expected_v2_rows[i].serialize_canonical());
            EXPECT_EQ(json::parse(rows[i].serialize_canonical()).at("storage_schema_version").get<int>(),
                      2);
        }
        const auto open_rows = reopened.load_child_relations("owner-a", "run-1", true);
        ASSERT_EQ(open_rows.size(), 1U);
        EXPECT_EQ(open_rows.front().id(), expected_v2_rows[1].id());
    }

    std::filesystem::remove(path);
}
#endif

#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
TEST(ProgramTransitionStoreTest, PostgreSQLReopensAtomicLineageAndOwnerIsolation) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) {
        GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set; skipping PostgreSQL transition test.";
    }
    reset_postgres_transition_schema(url);
    static std::atomic<unsigned> sequence{0};
    const auto suffix = std::to_string(sequence.fetch_add(1));
    const auto run_id = "pg-transition-run-" + suffix;
    auto publication = start_publication_for(run_id, digest('d'), digest('e'), budget(), 100);
    attach_initial_lineage(publication);
    const auto lineage_id = publication.run_lineage->lineage_id();
    const auto generation_id = publication.run_generation->id();

    {
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, publication),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.compare_publish("owner-a", {}, 1, publication),
                  ProgramTransitionPublishResult::AlreadyPresent);
    }
    {
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url);
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> same_backend(url);
        EXPECT_FALSE(store.process_coordination_key().empty());
        EXPECT_EQ(store.process_coordination_key(), same_backend.process_coordination_key());
        const auto run = store.load("owner-a", run_id);
        ASSERT_TRUE(run);
        EXPECT_EQ(run->id(), publication.run_record.id());
        EXPECT_FALSE(store.load("owner-b", run_id));
        ASSERT_EQ(store.load_events("owner-a", run_id).size(), 1U);
        const auto lineage = store.load_lineage("owner-a", lineage_id);
        ASSERT_TRUE(lineage);
        EXPECT_EQ(lineage->id(), publication.run_lineage->id());
        EXPECT_EQ(store.load_run_lineage("owner-a", run_id)->id(), lineage->id());
        const auto generation = store.load_generation("owner-a", lineage_id, 1);
        ASSERT_TRUE(generation);
        EXPECT_EQ(generation->id(), generation_id);
        const auto initial = store.load_generation_initial_publication(
            "owner-a", lineage_id, 1);
        ASSERT_TRUE(initial);
        EXPECT_EQ(initial->run_record.id(), publication.run_record.id());
    }
}
TEST(ProgramTransitionStoreTest, PostgreSQLCommandPublicationHeadReadsOnlyTailAndRejectsTailCorruption) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    reset_postgres_transition_schema(url);
    OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url, postgres_v2_options());
    exercise_javascript_command_history(store);
    std::unique_ptr<PGconn, decltype(&PQfinish)> connection(PQconnectdb(url), PQfinish);
    ASSERT_EQ(PQstatus(connection.get()), CONNECTION_OK);
    set_pg_test_writer_generation(connection.get());
    const auto execute = [&](const char* sql) {
        std::unique_ptr<PGresult, decltype(&PQclear)> result(PQexec(connection.get(), sql), PQclear);
        ASSERT_EQ(PQresultStatus(result.get()), PGRES_COMMAND_OK);
    };
    execute("UPDATE neograph_program_transition_javascript_command_log_v2 SET canonical_bytes = 'broken' WHERE sequence = 1");
    const auto head = store.load_command_publication_head("owner-a", "run-1");
    ASSERT_TRUE(head && head->latest_command);
    EXPECT_EQ(head->latest_command->sequence(), 4U);
    EXPECT_THROW((void)store.load_javascript_commands("owner-a", "run-1"), std::exception);
    execute("UPDATE neograph_program_transition_javascript_command_log_v2 SET coordinate_id = 'broken' WHERE sequence = 4");
    EXPECT_THROW((void)store.load_command_publication_head("owner-a", "run-1"), std::invalid_argument);
}

TEST(ProgramTransitionStoreTest, PostgreSQLConcurrentInitialCasHasOneWinner) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) {
        GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set; skipping PostgreSQL transition test.";
    }
    reset_postgres_transition_schema(url);
    static std::atomic<unsigned> sequence{1000};
    const auto run_id = "pg-transition-cas-" + std::to_string(sequence.fetch_add(1));
    auto first = start_publication_for(run_id, digest('f'), digest('1'), budget(), 200);
    auto second = start_publication_for(run_id, digest('2'), digest('3'), budget(), 201);
    attach_initial_lineage(first);
    attach_initial_lineage(second);
    OwnedTransitionStore<PostgreSQLProgramTransitionStore> first_store(url);
    OwnedTransitionStore<PostgreSQLProgramTransitionStore> second_store(url);
    std::barrier ready(3);
    auto publish = [&](BlockingProgramTransitionStore& store,
                       ProgramTransitionPublication value) {
        ready.arrive_and_wait();
        return store.compare_publish("owner-a", {}, 1, std::move(value));
    };
    auto a = std::async(std::launch::async, [&] { return publish(first_store, first); });
    auto b = std::async(std::launch::async, [&] { return publish(second_store, second); });
    ready.arrive_and_wait();
    const auto a_result = a.get();
    const auto b_result = b.get();
    EXPECT_TRUE((a_result == ProgramTransitionPublishResult::Published &&
                 b_result == ProgramTransitionPublishResult::Conflict) ||
                (b_result == ProgramTransitionPublishResult::Published &&
                 a_result == ProgramTransitionPublishResult::Conflict));
    const auto winner = first_store.load("owner-a", run_id);
    ASSERT_TRUE(winner);
    EXPECT_TRUE(winner->id() == first.run_record.id() || winner->id() == second.run_record.id());
}


// The head a store instance last published for a run (own_head_hint): it follows the instance's own publications, goes
// stale when another instance publishes, and is gone after a publication that did not publish, after a takeover and
// when the run ended. `first` and `second` are two instances over one database.
template <class FirstStore, class SecondStore>
void check_own_head_hint(FirstStore& first, SecondStore& second, const std::string& run_id) {
    const std::string owner = "owner-a";
    auto              start = start_publication_for(run_id, digest('1'), digest('2'), budget(), 200);
    attach_initial_lineage(start);

    EXPECT_FALSE(first.store().own_head_hint(owner, run_id).has_value());
    ASSERT_EQ(first.compare_publish(owner, {}, 1, start), ProgramTransitionPublishResult::Published);
    const auto after_start = first.store().own_head_hint(owner, run_id);
    ASSERT_TRUE(after_start.has_value());
    EXPECT_EQ(after_start->journal_record.id, start.journal_record.id);
    EXPECT_EQ(after_start->run_record.id(), start.run_record.id());
    EXPECT_TRUE(after_start->latest_command_known);
    EXPECT_FALSE(after_start->latest_command.has_value());
    ASSERT_TRUE(after_start->lineage.has_value());
    EXPECT_EQ(after_start->lineage->id(), start.run_lineage->id());
    EXPECT_FALSE(second.store().own_head_hint(owner, run_id).has_value()) << "an instance remembers only its own";

    auto pending = javascript_command_publication(start, javascript_command_entry(1, false), 210);
    attach_same_generation_lineage(pending, *start.run_lineage);
    ASSERT_EQ(first.compare_publish(owner, start.journal_record.id, 1, pending),
              ProgramTransitionPublishResult::Published);
    const auto after_pending = first.store().own_head_hint(owner, run_id);
    ASSERT_TRUE(after_pending.has_value());
    EXPECT_EQ(after_pending->journal_record.id, pending.journal_record.id);
    ASSERT_TRUE(after_pending->latest_command.has_value());
    EXPECT_EQ(after_pending->latest_command->sequence(), 1U);

    // Another instance moves the head: the first still remembers the head it published, which is out of date.
    auto completed = javascript_command_publication(pending, javascript_command_entry(2, true), 220);
    attach_same_generation_lineage(completed, *pending.run_lineage);
    ASSERT_EQ(second.compare_publish(owner, pending.journal_record.id, 1, completed),
              ProgramTransitionPublishResult::Published);
    const auto stale = first.store().own_head_hint(owner, run_id);
    ASSERT_TRUE(stale.has_value());
    EXPECT_EQ(stale->journal_record.id, pending.journal_record.id);

    // A publication built on the out-of-date head is refused, and the refusal drops the hint; the head that is
    // read after it is the other instance's, and a publication built on that one publishes.
    auto from_stale = javascript_command_publication(pending, javascript_command_entry(2, true), 221);
    attach_same_generation_lineage(from_stale, *pending.run_lineage);
    EXPECT_EQ(first.compare_publish(owner, stale->journal_record.id, 1, from_stale),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(first.store().own_head_hint(owner, run_id).has_value());
    const auto reloaded = first.load_run_publication_head(owner, run_id);
    ASSERT_TRUE(reloaded.has_value());
    EXPECT_EQ(reloaded->journal_record.id, completed.journal_record.id);
    auto next = javascript_command_publication(completed, javascript_command_entry(3, false, 2), 230);
    attach_same_generation_lineage(next, *completed.run_lineage);
    ASSERT_EQ(first.compare_publish(owner, reloaded->journal_record.id, 1, next),
              ProgramTransitionPublishResult::Published);
    const auto after_next = first.store().own_head_hint(owner, run_id);
    ASSERT_TRUE(after_next.has_value());
    EXPECT_EQ(after_next->journal_record.id, next.journal_record.id);

    // A hint dropped on request is dropped.
    first.store().forget_own_head(owner, run_id);
    EXPECT_FALSE(first.store().own_head_hint(owner, run_id).has_value());
    // A repeated publication is AlreadyPresent: the instance does not claim to know the head after it.
    ASSERT_EQ(first.compare_publish(owner, completed.journal_record.id, 1, next),
              ProgramTransitionPublishResult::AlreadyPresent);
    EXPECT_FALSE(first.store().own_head_hint(owner, run_id).has_value());
}

template <class FirstStore, class SecondStore>
void check_own_head_hint_is_dropped_by_takeover_and_by_the_end_of_the_run(FirstStore& first, SecondStore&,
                                                                          const std::string& run_id) {
    const std::string owner = "owner-a";
    auto              start = start_publication_for(run_id, digest('1'), digest('2'), budget(), 300);
    attach_initial_lineage(start);
    ASSERT_EQ(first.compare_publish(owner, {}, 1, start), ProgramTransitionPublishResult::Published);
    ASSERT_TRUE(first.store().own_head_hint(owner, run_id).has_value());
    ASSERT_EQ(first.compare_publish_takeover(owner, run_id, start.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(first.store().own_head_hint(owner, run_id).has_value()) << "a takeover drops the hint";

    // A run without a lineage association ends: no hint of it remains.
    const auto begun = start_publication();
    ASSERT_EQ(first.compare_publish(owner, {}, 1, begun), ProgramTransitionPublishResult::Published);
    ASSERT_TRUE(first.store().own_head_hint(owner, "run-1").has_value());
    const auto terminal =
        terminal_publication(begun, ProgramTerminalStatus::Completed, ContinuationState::Completed);
    ASSERT_EQ(first.compare_publish(owner, begun.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(first.store().own_head_hint(owner, "run-1").has_value()) << "an ended run keeps no hint";
}

// A published record is kept for the next read only when it is exactly what its bytes parse to: a terminal result may
// carry a live cause that its bytes do not, so what a later read returns is a parse of the stored bytes.
template <class Store>
void check_published_terminal_record_is_not_what_a_later_read_returns(Store& store) {
    const auto start = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    const auto terminal =
        terminal_publication(start, ProgramTerminalStatus::Completed, ContinuationState::Completed);
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Published);
    const auto loaded = store.load("owner-a", "run-1");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->serialize_canonical(), terminal.run_record.serialize_canonical());
    EXPECT_NE(&loaded->id(), &terminal.run_record.id());
    const auto head = store.load_run_publication_head("owner-a", "run-1");
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->run_record.serialize_canonical(), terminal.run_record.serialize_canonical());
    EXPECT_NE(&head->run_record.id(), &terminal.run_record.id());
}

TEST(ProgramTransitionStoreTest, SQLitePublishedTerminalRecordIsNotWhatALaterReadReturns) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-transition-terminal-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path);
        check_published_terminal_record_is_not_what_a_later_read_returns(store);
    }
    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, PostgreSQLPublishedTerminalRecordIsNotWhatALaterReadReturns) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) {
        GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set; skipping PostgreSQL transition test.";
    }
    reset_postgres_transition_schema(url);
    OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url);
    check_published_terminal_record_is_not_what_a_later_read_returns(store);
}

// A publication writes its lineage head: the hints of the other runs of that lineage held the old head and are dropped, and
// the hints of runs of other lineages stay.
TEST(ProgramTransitionStoreTest, OwnHeadHintsOfOtherRunsOfALineageAreDroppedWhenItsHeadMoves) {
    const std::string owner = "owner-a";
    auto make = [&](const std::string& run_id, const std::optional<ProgramRunLineage>& shared) {
        auto start = start_publication_for(run_id, digest('1'), digest('2'), budget(), 200);
        attach_initial_lineage(start);
        ProgramOwnHeadHint hint{start.run_record, start.journal_record, std::nullopt, true,
                                shared ? shared : start.run_lineage};
        return hint;
    };
    detail::OwnHeadHints hints(8);
    const auto           first  = make("lineage-run-a", std::nullopt);
    const auto           second = make("lineage-run-b", first.lineage);
    const auto           other  = make("lineage-run-c", std::nullopt);
    hints.record(owner, "lineage-run-b", second);
    hints.record(owner, "lineage-run-c", other);
    ASSERT_TRUE(hints.get(owner, "lineage-run-b").has_value());
    hints.record(owner, "lineage-run-a", first);
    EXPECT_TRUE(hints.get(owner, "lineage-run-a").has_value());
    EXPECT_FALSE(hints.get(owner, "lineage-run-b").has_value());
    EXPECT_TRUE(hints.get(owner, "lineage-run-c").has_value());
    hints.forget_lineage(owner, other.lineage->lineage_id());
    EXPECT_FALSE(hints.get(owner, "lineage-run-c").has_value());
    EXPECT_TRUE(hints.get(owner, "lineage-run-a").has_value());
    hints.erase(owner, "lineage-run-a");
    EXPECT_FALSE(hints.get(owner, "lineage-run-a").has_value());

    detail::OwnHeadHints disabled(0);
    disabled.record(owner, "lineage-run-a", first);
    EXPECT_FALSE(disabled.get(owner, "lineage-run-a").has_value()) << "capacity 0 keeps nothing";
}

// The synthesis log a control read before a publication of a record that it then stores is out of date: the cache refuses
// it and holds only a log read after the last forget.
TEST(ProgramTransitionStoreTest, SynthesisHeadsReadBeforeAForgetAreNotKept) {
    detail::SynthesisHeadsCache cache;
    EXPECT_FALSE(cache.get().has_value());
    const auto before = cache.epoch();
    cache.put({}, before);
    EXPECT_TRUE(cache.get().has_value());
    cache.forget();
    EXPECT_FALSE(cache.get().has_value());
    cache.put({}, before);
    EXPECT_FALSE(cache.get().has_value()) << "a log read before the forget must not come back";
    cache.put({}, cache.epoch());
    EXPECT_TRUE(cache.get().has_value());
}

TEST(ProgramTransitionStoreTest, SQLiteOwnHeadHintFollowsItsPublicationsAndGoesStaleBehindAnotherWriter) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-transition-hint-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    std::filesystem::remove(path);
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> first(path);
        OwnedTransitionStore<SQLiteProgramTransitionStore> second(path);
        check_own_head_hint(first, second, "hint-run-a");
        check_own_head_hint_is_dropped_by_takeover_and_by_the_end_of_the_run(first, second, "hint-run-b");
    }
    std::filesystem::remove(path);
}

TEST(ProgramTransitionStoreTest, PostgreSQLOwnHeadHintFollowsItsPublicationsAndGoesStaleBehindAnotherWriter) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) {
        GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set; skipping PostgreSQL transition test.";
    }
    reset_postgres_transition_schema(url);
    OwnedTransitionStore<PostgreSQLProgramTransitionStore> first(url);
    OwnedTransitionStore<PostgreSQLProgramTransitionStore> second(url);
    check_own_head_hint(first, second, "hint-run-a");
    check_own_head_hint_is_dropped_by_takeover_and_by_the_end_of_the_run(first, second, "hint-run-b");
}

TEST(ProgramTransitionStoreTest, PostgreSQLStoredHistoryChecksFollowAppendsAndUnvouchedHeads) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) {
        GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set; skipping PostgreSQL transition test.";
    }
    reset_postgres_transition_schema(url);
    OwnedTransitionStore<PostgreSQLProgramTransitionStore> first(url, postgres_v2_options());
    OwnedTransitionStore<PostgreSQLProgramTransitionStore> second(url, postgres_v2_options());
    std::unique_ptr<PGconn, decltype(&PQfinish)> connection(PQconnectdb(url), PQfinish);
    ASSERT_EQ(PQstatus(connection.get()), CONNECTION_OK);
    set_pg_test_writer_generation(connection.get());
    const auto corrupt_context = [&](const std::string& run_id, std::uint64_t seq,
                                     const std::string& bytes) {
        const auto        seq_str   = std::to_string(seq);
        const char*       values[3] = {bytes.c_str(), run_id.c_str(), seq_str.c_str()};
        std::unique_ptr<PGresult, decltype(&PQclear)> res(
            PQexecParams(connection.get(),
                         "UPDATE neograph_program_transition_context_log_v1 "
                         "SET canonical_bytes = $1 "
                         "WHERE owner_scope = 'owner-a' AND run_id = $2 AND sequence = $3::bigint",
                         3, nullptr, values, nullptr, nullptr, 0),
            PQclear);
        ASSERT_EQ(PQresultStatus(res.get()), PGRES_COMMAND_OK);
    };
    const auto corrupt_hook = [&](const std::string& run_id, std::uint64_t seq,
                                  const std::string& bytes) {
        const auto        seq_str   = std::to_string(seq);
        const char*       values[3] = {bytes.c_str(), run_id.c_str(), seq_str.c_str()};
        std::unique_ptr<PGresult, decltype(&PQclear)> res(
            PQexecParams(connection.get(),
                         "UPDATE neograph_program_transition_hook_outbox_log_v1 "
                         "SET canonical_bytes = $1 "
                         "WHERE owner_scope = 'owner-a' AND run_id = $2 AND sequence = $3::bigint",
                         3, nullptr, values, nullptr, nullptr, 0),
            PQclear);
        ASSERT_EQ(PQresultStatus(res.get()), PGRES_COMMAND_OK);
    };
    check_stored_history_checks_follow_appends_and_unvouched_heads(
        first, second, corrupt_context, corrupt_hook, "pg-vouch");
}

TEST(ProgramTransitionStoreTest, PostgreSQLStoredContextChainWithoutItsFirstEpochIsRefused) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) {
        GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set; skipping PostgreSQL transition test.";
    }
    reset_postgres_transition_schema(url);
    OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url, postgres_v2_options());
    std::unique_ptr<PGconn, decltype(&PQfinish)> connection(PQconnectdb(url), PQfinish);
    ASSERT_EQ(PQstatus(connection.get()), CONNECTION_OK);
    set_pg_test_writer_generation(connection.get());
    check_stored_context_chain_without_its_first_epoch(
        store,
        [&](const std::string& run_id, std::uint64_t seq) {
            const auto        seq_str   = std::to_string(seq);
            const char*       values[2] = {run_id.c_str(), seq_str.c_str()};
            std::unique_ptr<PGresult, decltype(&PQclear)> res(
                PQexecParams(connection.get(),
                             "DELETE FROM neograph_program_transition_context_log_v1 "
                             "WHERE owner_scope = 'owner-a' AND run_id = $1 AND sequence = $2::bigint",
                             2, nullptr, values, nullptr, nullptr, 0),
                PQclear);
            ASSERT_EQ(PQresultStatus(res.get()), PGRES_COMMAND_OK);
        },
        "pg-chain");
}

TEST(ProgramTransitionStoreTest, PostgreSQLReplacementEffectsHooksAndChildrenSurviveReopen) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) {
        GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set; skipping PostgreSQL transition test.";
    }

    reset_postgres_transition_schema(url);
    std::string lineage_id;
    std::string successor_generation_id;
    {
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url);
        const auto boundary = publish_replacement_boundary(store);
        const auto lineage = store.load_run_lineage("owner-a", "run-1");
        ASSERT_TRUE(lineage);
        const auto predecessor = store.load_generation("owner-a", lineage->lineage_id(), 1);
        ASSERT_TRUE(predecessor);
        const auto successor_budget = program_replacement_remaining_budget(
            boundary.publication.run_record, *lineage, 40);
        auto target = start_publication_for(
            "run-2", digest('7'), digest('8'), successor_budget, 40,
            json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}},
                 {"previous_run_id", "run-1"}});
        attach_replacement_successor(target, *lineage, *predecessor,
                                     boundary.publication.run_record,
                                     boundary.completed_checkpoint);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, target),
                  ProgramTransitionPublishResult::Published);
        lineage_id = lineage->lineage_id();
        successor_generation_id = target.run_generation->id();
    }
    {
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url);
        const auto lineage = store.load_lineage("owner-a", lineage_id);
        ASSERT_TRUE(lineage);
        EXPECT_EQ(lineage->active_generation(), 2U);
        EXPECT_EQ(lineage->active_generation_id(), successor_generation_id);
        ASSERT_TRUE(store.load_generation_initial_publication("owner-a", lineage_id, 1));
        ASSERT_TRUE(store.load_generation_initial_publication("owner-a", lineage_id, 2));
        const auto chain = inspect_program_replacement_chain(store, "owner-a", "run-2");
        ASSERT_EQ(chain.replacements().size(), 1U);
        EXPECT_EQ(chain.replacements().front().target_generation().id(),
                  successor_generation_id);
    }

    reset_postgres_transition_schema(url);
    {
        const auto start = start_publication();
        const auto interrupted = interrupted_effect_publication(start);
        const auto resumed = resumed_effect_publication(interrupted);
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, interrupted),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish("owner-a", interrupted.journal_record.id, 1, resumed),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.load_effects("owner-a", "run-1").size(), 1U);
    }
    {
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url);
        ASSERT_EQ(store.load_effects("owner-a", "run-1").size(), 1U);
        ASSERT_TRUE(store.load("owner-a", "run-1"));
        EXPECT_EQ(store.load("owner-a", "run-1")->continuation().state,
                  ContinuationState::Running);
    }

    reset_postgres_transition_schema(url);
    {
        auto initial = start_publication();
        initial.context_publication = context_publication(1);
        initial.hook_outbox_entries = {pending_hook_outbox_entry()};
        attach_initial_lineage(initial);
        auto next = javascript_command_publication(
            initial, javascript_command_entry(1, false), 20);
        next.context_publication =
            context_publication(2, initial.context_publication->epoch.id());
        attach_same_generation_lineage(next, *initial.run_lineage);
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, initial),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish("owner-a", initial.journal_record.id, 1, next),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.load_context_publications("owner-a", "run-1").size(), 2U);
        ASSERT_EQ(store.load_context_publications("owner-a", "run-1", 1).size(), 1U);
        ASSERT_EQ(store.load_hook_outbox_entries("owner-a", "run-1").size(), 1U);
    }
    {
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url);
        ASSERT_EQ(store.load_context_publications("owner-a", "run-1").size(), 2U);
        ASSERT_EQ(store.load_context_publications("owner-a", "run-1", 1).size(), 1U);
        ASSERT_EQ(store.load_hook_outbox_entries("owner-a", "run-1").size(), 1U);
    }

    reset_postgres_transition_schema(url);
    {
        const auto initial = relation_parent_start();
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, initial),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.insert_child_relation("owner-a", "run-1", 1, relation_child("child-run-1")).status,
                  ProgramChildRelationStatus::Applied);
    }
    {
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url);
        const auto run = store.load("owner-a", "run-1");
        ASSERT_TRUE(run);
        ASSERT_EQ(children_of(store, "owner-a", *run).size(), 1U);
        EXPECT_EQ(children_of(store, "owner-a", *run).front().child_run_id, "child-run-1");
    }
}

// A database written before the children left the run record: the children inside the stored record become relation
// rows when the store opens, once, and the record itself is not rewritten.
TEST(ProgramTransitionStoreTest, PostgreSQLOpenMaterializesTheChildrenOfAStoredRecord) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    reset_postgres_transition_schema(url);  // drops the relation tables and the migration marker with them
    const auto start = relation_parent_start();
    {
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url, postgres_v2_options());
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    }
    const auto dispatched   = relation_child("child-a", ProgramChildState::Dispatched);
    const auto publishing   = relation_child("child-b", ProgramChildState::Publishing);
    const auto legacy_bytes = legacy_run_record_bytes(start.run_record, {dispatched, publishing});
    ASSERT_EQ(ProgramRunRecord::parse(legacy_bytes).legacy_children_for_migration().size(), 2U);
    {
        std::unique_ptr<PGconn, decltype(&PQfinish)> connection(PQconnectdb(url), PQfinish);
        ASSERT_EQ(PQstatus(connection.get()), CONNECTION_OK);
        set_pg_test_writer_generation(connection.get());
        const char* values[1] = {legacy_bytes.c_str()};
        std::unique_ptr<PGresult, decltype(&PQclear)> update(
            PQexecParams(connection.get(),
                         "UPDATE neograph_program_transition_run_heads_v2 SET run_record_bytes = $1 WHERE run_id = 'run-1'",
                         1, nullptr, values, nullptr, nullptr, 0),
            PQclear);
        ASSERT_EQ(PQresultStatus(update.get()), PGRES_COMMAND_OK);
        std::unique_ptr<PGresult, decltype(&PQclear)> drop(
            PQexec(connection.get(), "DROP TABLE IF EXISTS neograph_program_child_relation_migration_v1"), PQclear);
        ASSERT_EQ(PQresultStatus(drop.get()), PGRES_COMMAND_OK);
    }
    for (int open = 0; open < 2; ++open) {  // the second open finds the marker and writes nothing
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url, postgres_v2_options());
        const auto head = store.load_child_relation_head("owner-a", "run-1");
        ASSERT_TRUE(head.has_value());
        EXPECT_EQ(head->count(), 2U);
        EXPECT_EQ(head->open_count(), 2U);
        EXPECT_FALSE(head->closed());
        EXPECT_EQ(head->epoch(), 2U);
        RunBudget both = relation_child_reservation();
        both.wall_time_ms *= 2; both.model_tokens *= 2; both.monetary_microunits *= 2;
        both.max_program_operations *= 2; both.max_core_steps *= 2; both.max_total_children *= 2;
        EXPECT_EQ(head->committed_budget(), both);
        const auto rows = store.load_child_relations("owner-a", "run-1");
        ASSERT_EQ(rows.size(), 2U);
        EXPECT_EQ(rows[0].child().child_run_id, "child-a");
        EXPECT_EQ(rows[0].child().state, ProgramChildState::Dispatched);
        EXPECT_EQ(rows[1].child().child_run_id, "child-b");
        EXPECT_EQ(rows[1].ordinal(), 1U);
        const auto run = store.load("owner-a", "run-1");
        ASSERT_TRUE(run.has_value());
        EXPECT_EQ(run->serialize_canonical(), legacy_bytes);
    }
}

TEST(ProgramTransitionStoreTest, PostgreSQLRoundTripsExplicitShallowRunRecordsAndChildRelations) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) {
        GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set; skipping PostgreSQL transition test.";
    }
    reset_postgres_transition_schema(url);

    auto parent       = relation_parent_start();
    parent.run_record = ProgramRunRecord::create(
        copy_run_record_data(parent.run_record), IdentityRule::Shallow);
    attach_initial_lineage(parent);

    auto spawn       = relation_spawn_publication("child-1", 1);
    spawn.run_record = ProgramRunRecord::create(
        copy_run_record_data(spawn.run_record), IdentityRule::Shallow);
    attach_child_lineage(spawn);

    auto terminal       = relation_child_terminal(spawn, "child-1");
    terminal.run_record = ProgramRunRecord::create(
        copy_run_record_data(terminal.run_record), IdentityRule::Shallow);
    attach_same_generation_lineage(terminal, *spawn.run_lineage);
    ProgramChildRelationPart completion_part;
    completion_part.completion = ProgramChildRelationCompletion{
        "run-1", 1, 1, relation_child_after(relation_child("child-1"), ProgramChildState::Completed)};
    terminal.child_relations = std::move(completion_part);

    auto f2_start       = start_publication_for("run-f2", digest('1'), digest('2'), budget(), 10);
    f2_start.run_record = ProgramRunRecord::create(
        copy_run_record_data(f2_start.run_record), IdentityRule::Shallow);
    std::optional<ProgramTransitionPublication> f2_taken;

    std::vector<ProgramChildRelation> expected_v2_rows;
    {
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> store(url, postgres_v2_options());
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, parent),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, parent),
                  ProgramTransitionPublishResult::AlreadyPresent);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, spawn),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.insert_child_relation(
                           "owner-a", "run-1", 1,
                           relation_child("child-2", ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(store.compare_publish("owner-a", spawn.journal_record.id, 1, terminal),
                  ProgramTransitionPublishResult::Published);

        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, f2_start),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_takeover("owner-a", "run-f2", f2_start.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
        const auto taken_head = store.load_run_publication_head("owner-a", "run-f2");
        ASSERT_TRUE(taken_head.has_value());
        auto f2_j = ProgramJournalRecord::create(
            {taken_head->journal_record.id, "run-f2", digest('1'), digest('2'),
             taken_head->journal_record.sequence + 1, {"root", ContinuationState::Running, 1, 2},
             budget(), {}, std::nullopt, 20});
        auto f2_data          = copy_run_record_data(taken_head->run_record);
        f2_data.continuation  = f2_j.continuation;
        f2_data.journal_head  = f2_j.id;
        f2_data.updated_at_ms = 20;
        f2_taken              = ProgramTransitionPublication{
            ProgramRunRecord::create(std::move(f2_data), IdentityRule::Shallow),
            std::move(f2_j), {}, {}};
        ASSERT_EQ(store.compare_publish("owner-a", taken_head->journal_record.id, 2, *f2_taken),
                  ProgramTransitionPublishResult::Published);

        const auto stored_rows = store.load_child_relations("owner-a", "run-1");
        ASSERT_EQ(stored_rows.size(), 2U);
        expected_v2_rows.push_back(
            ProgramChildRelation::create(stored_rows[0].data(), IdentityRule::Shallow));
        expected_v2_rows.push_back(
            ProgramChildRelation::create(stored_rows[1].data(), IdentityRule::Shallow));
    }

    {
        std::unique_ptr<PGconn, decltype(&PQfinish)> connection(PQconnectdb(url), PQfinish);
        ASSERT_EQ(PQstatus(connection.get()), CONNECTION_OK);
        set_pg_test_writer_generation(connection.get());
        for (const auto& v2_row : expected_v2_rows) {
            const auto  bytes     = v2_row.serialize_canonical();
            const char* values[2] = {bytes.c_str(), v2_row.child_run_id().c_str()};
            std::unique_ptr<PGresult, decltype(&PQclear)> update(
                PQexecParams(
                    connection.get(),
                    "UPDATE neograph_program_child_relations_v1 SET row_bytes = $1 "
                    "WHERE owner_scope = 'owner-a' AND parent_run_id = 'run-1' AND child_run_id = $2",
                    2, nullptr, values, nullptr, nullptr, 0),
                PQclear);
            ASSERT_EQ(PQresultStatus(update.get()), PGRES_COMMAND_OK);
            EXPECT_STREQ(PQcmdTuples(update.get()), "1");
        }
    }

    {
        OwnedTransitionStore<PostgreSQLProgramTransitionStore> reopened(url, postgres_v2_options());
        const auto loaded_parent = reopened.load("owner-a", "run-1");
        ASSERT_TRUE(loaded_parent.has_value());
        EXPECT_EQ(loaded_parent->id(), parent.run_record.id());
        EXPECT_EQ(loaded_parent->serialize_canonical(), parent.run_record.serialize_canonical());

        const auto loaded_child = reopened.load("owner-a", "child-1");
        ASSERT_TRUE(loaded_child.has_value());
        EXPECT_EQ(loaded_child->id(), terminal.run_record.id());
        EXPECT_EQ(loaded_child->serialize_canonical(), terminal.run_record.serialize_canonical());

        const auto loaded_f2 = reopened.load("owner-a", "run-f2");
        ASSERT_TRUE(loaded_f2.has_value());
        EXPECT_EQ(loaded_f2->id(), f2_taken->run_record.id());
        EXPECT_EQ(loaded_f2->serialize_canonical(), f2_taken->run_record.serialize_canonical());

        const auto rows = reopened.load_child_relations("owner-a", "run-1");
        ASSERT_EQ(rows.size(), 2U);
        for (std::size_t i = 0; i < 2U; ++i) {
            EXPECT_EQ(rows[i].id(), expected_v2_rows[i].id());
            EXPECT_EQ(rows[i].serialize_canonical(), expected_v2_rows[i].serialize_canonical());
            EXPECT_EQ(json::parse(rows[i].serialize_canonical()).at("storage_schema_version").get<int>(),
                      2);
        }
        const auto open_rows = reopened.load_child_relations("owner-a", "run-1", true);
        ASSERT_EQ(open_rows.size(), 1U);
        EXPECT_EQ(open_rows.front().id(), expected_v2_rows[1].id());
    }
}

namespace {
using PostgresTestStore = OwnedTransitionStore<PostgreSQLProgramTransitionStore>;

PostgreSQLProgramTransitionStore::Options postgres_test_options(bool batched) {
    PostgreSQLProgramTransitionStore::Options options;
    options.write_format        = 2;
    options.batched_publication = batched;
    return options;
}

// The first publication of a run that has a lineage, and one command publication after it.
struct LeafRun {
    ProgramTransitionPublication start;
    ProgramTransitionPublication command;
};
LeafRun leaf_run(const std::string& run_id) {
    auto start = start_publication_for(run_id, digest('1'), digest('2'), budget(), 10);
    attach_initial_lineage(start);
    auto command = javascript_command_publication(start, javascript_command_entry(1, false), 20);
    attach_same_generation_lineage(command, *start.run_lineage);
    return LeafRun{std::move(start), std::move(command)};
}

// A command entry of a run whose bundle is `bundle_id`.
ProgramJavaScriptCommandJournalEntry command_entry_for_bundle(std::uint64_t sequence, bool completed,
                                                              const std::string& bundle_id) {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence, bundle_id, 1, JavaScriptCommand::call_core("journal:store", "main", json{{"input", 1}}),
        digest('8'), completed ? std::optional<json>{json{{"status", "completed"}}} : std::nullopt});
}
}  // namespace

TEST(ProgramTransitionStoreTest, PostgreSQLArrayParameterEscapesIdentifiers) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    reset_postgres_transition_schema(url);
    // A comma, a quote, a backslash, braces and a space, in the id of the run, of its lineage and of a child.
    const std::string run_id = "r,\"q\\{b} s";
    const std::string child  = "c,\"q\\{c} t";
    PostgresTestStore store(url, postgres_test_options(true));
    const auto        leaf = leaf_run(run_id);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, leaf.start), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish("owner-a", leaf.start.journal_record.id, 1, leaf.command),
              ProgramTransitionPublishResult::Published);
    const auto stored = store.load("owner-a", run_id);
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(stored->journal_head(), leaf.command.journal_record.id);
    ASSERT_TRUE(store.load_run_lineage("owner-a", run_id).has_value());
    EXPECT_EQ(store.load_run_lineage("owner-a", run_id)->id(), leaf.command.run_lineage->id());
    EXPECT_EQ(store.load_javascript_commands("owner-a", run_id).size(), 1U);

    // A child of such an id, spawned under a parent, goes through the relation row group.
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, relation_parent_start()),
              ProgramTransitionPublishResult::Published);
    const auto spawn = relation_spawn_publication(child, 1);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, spawn), ProgramTransitionPublishResult::Published);
    ASSERT_TRUE(store.load_child_relation("owner-a", "run-1", child).has_value());
    auto terminal = relation_child_terminal(spawn, child);
    ProgramChildRelationPart part;
    part.completion = ProgramChildRelationCompletion{
        "run-1", 1, 1, relation_child_after(relation_child(child), ProgramChildState::Completed)};
    terminal.child_relations = std::move(part);
    ASSERT_EQ(store.compare_publish("owner-a", spawn.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.load_child_relation("owner-a", "run-1", child)->child().state, ProgramChildState::Completed);
    EXPECT_EQ(store.store().late_lock_count(), 0U);
}

TEST(ProgramTransitionStoreTest, PostgreSQLChildPathTakesNoLateLock) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    reset_postgres_transition_schema(url);
    PostgresTestStore store(url, postgres_test_options(true));
    auto              parent = relation_parent_start();
    attach_initial_lineage(parent);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, parent), ProgramTransitionPublishResult::Published);

    // A child that is spawned, publishes two commands and ends with its row completed; another that ends at once.
    auto spawn = relation_spawn_publication("child-1", 1);
    attach_child_lineage(spawn);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, spawn), ProgramTransitionPublishResult::Published);
    auto pending = javascript_command_publication(spawn, command_entry_for_bundle(1, false, digest('6')), 21);
    attach_same_generation_lineage(pending, *spawn.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", spawn.journal_record.id, 1, pending),
              ProgramTransitionPublishResult::Published);
    auto done = javascript_command_publication(pending, command_entry_for_bundle(2, true, digest('6')), 22);
    attach_same_generation_lineage(done, *pending.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", pending.journal_record.id, 1, done),
              ProgramTransitionPublishResult::Published);

    auto second_spawn = relation_spawn_publication("child-2", 1);
    attach_child_lineage(second_spawn);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, second_spawn), ProgramTransitionPublishResult::Published);
    auto terminal = relation_child_terminal(second_spawn, "child-2");
    attach_same_generation_lineage(terminal, *second_spawn.run_lineage);
    ProgramChildRelationPart part;
    part.completion = ProgramChildRelationCompletion{
        "run-1", 1, 1, relation_child_after(relation_child("child-2"), ProgramChildState::Completed)};
    terminal.child_relations = std::move(part);
    ASSERT_EQ(store.compare_publish("owner-a", second_spawn.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.load_child_relation("owner-a", "run-1", "child-2")->child().state, ProgramChildState::Completed);
    EXPECT_EQ(store.store().late_lock_count(), 0U);
}

TEST(ProgramTransitionStoreTest, PostgreSQLPublicationWithAnInconsistentFenceSendsNoStatement) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    reset_postgres_transition_schema(url);
    for (const bool batched : {true, false}) {
        PostgresTestStore store(url, postgres_test_options(batched));
        const auto        before = store.store().statements_sent();
        EXPECT_EQ(store.compare_publish("owner-a", {}, 2, start_publication_for("run-x", digest('1'), digest('2'),
                                                                                budget(), 10)),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_EQ(store.store().statements_sent(), before);
        // A publication that is consistent in itself but stale against the stored head is read, then refused.
        const auto start = start_publication();
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
        const auto sent = store.store().statements_sent();
        EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 2,
                                        next_publication_with_fences(start, 2, 2)),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_GT(store.store().statements_sent(), sent);
        reset_postgres_transition_schema(url);
    }
}
#endif

TEST(ProgramTransitionStoreTest, HookOutboxHeadsAreAtomicAndReconnectable) {
    OwnedTransitionStore<InMemoryProgramTransitionStore> store;
    auto publication = start_publication();
    publication.hook_outbox_entries.push_back(pending_hook_outbox_entry());
    store.store().fail_next_publication_for_testing(ProgramTransitionFaultPoint::AfterHookSnapshot);
    EXPECT_THROW(store.compare_publish("owner-a", {}, 1, publication), std::runtime_error);
    EXPECT_TRUE(store.load_hook_outbox_entries("owner-a", "run-1").empty());
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, publication),
              ProgramTransitionPublishResult::Published);
    const auto hooks = store.load_hook_outbox_entries("owner-a", "run-1");
    ASSERT_EQ(hooks.size(), 1U);
    EXPECT_EQ(hooks.front().data().state, neograph::HookExecutionState::Pending);
}

TEST(ProgramTransitionStoreTest, RejectsSkippedAndContradictoryHookTransitions) {
    const auto pending = pending_hook_outbox_entry();
    const auto succeeded = hook_outbox_entry_with_state(pending, neograph::HookExecutionState::Succeeded);
    const auto run = start_publication().run_record;
    EXPECT_FALSE(is_valid_program_hook_history_append({pending}, {succeeded}, run));
}

TEST_P(ProgramTransitionStoreConformance, StoreRefusesASkippedHookTransition) {
    auto& store = primary_store();
    const auto pending = pending_hook_outbox_entry();
    const auto succeeded = hook_outbox_entry_with_state(pending, neograph::HookExecutionState::Succeeded);
    auto initial = start_publication();
    initial.hook_outbox_entries = {pending};
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, initial), ProgramTransitionPublishResult::Published);
    auto skipped = javascript_command_publication(initial, javascript_command_entry(1, false), 20);
    skipped.hook_outbox_entries = {succeeded};
    EXPECT_EQ(store.compare_publish("owner-a", initial.journal_record.id, 1, skipped),
              ProgramTransitionPublishResult::Conflict);
}

// A run's hook heads come back in invocation-id order, one per invocation, whatever order the publications listed
// them in.
TEST_P(ProgramTransitionStoreConformance, HookHeadsAreReturnedInInvocationIdOrder) {
    auto& store = primary_store();
    std::vector<neograph::HookOutboxEntry> hooks{pending_hook_outbox_entry('d'),
                                                 pending_hook_outbox_entry('e'),
                                                 pending_hook_outbox_entry('f')};
    std::sort(hooks.begin(), hooks.end(), [](const auto& left, const auto& right) {
        return left.data().invocation.id() < right.data().invocation.id();
    });
    const auto& low    = hooks[0];
    const auto& middle = hooks[1];
    const auto& high   = hooks[2];
    ASSERT_LT(low.data().invocation.id(), middle.data().invocation.id());
    ASSERT_LT(middle.data().invocation.id(), high.data().invocation.id());
    const auto stored_head_ids = [&] {
        std::vector<std::string> ids;
        for (const auto& head : store.load_hook_outbox_entries("owner-a", "run-1"))
            ids.push_back(head.id());
        return ids;
    };

    // The first publication lists its two invocations in descending id order.
    auto initial = start_publication();
    initial.hook_outbox_entries = {high, middle};
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, initial),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(stored_head_ids(), (std::vector<std::string>{middle.id(), high.id()}));

    // The next one advances the invocation listed first before, and adds one whose id sorts before both.
    auto dispatched_data             = high.data();
    dispatched_data.state            = neograph::HookExecutionState::Dispatched;
    dispatched_data.attempt_count    = high.data().attempt_count + 1;
    dispatched_data.fencing_token    = high.data().fencing_token + 1;
    dispatched_data.lease_expires_at = dispatched_data.deadline;
    const auto high_dispatched = neograph::HookOutboxEntry::create(std::move(dispatched_data));
    auto next = javascript_command_publication(initial, javascript_command_entry(1, false), 20);
    next.hook_outbox_entries = {high_dispatched, low};
    ASSERT_EQ(store.compare_publish("owner-a", initial.journal_record.id, 1, next),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(stored_head_ids(),
              (std::vector<std::string>{low.id(), middle.id(), high_dispatched.id()}));
}

// A run's hook head moves through its states over several publications: the store keeps the latest head of each
// invocation, an invocation that a publication does not name keeps its head, and a run that never published a hook
// has none.
TEST_P(ProgramTransitionStoreConformance, HookHeadsKeepTheLatestHeadOfEachInvocationAcrossPublications) {
    auto& store = primary_store();
    EXPECT_TRUE(store.load_hook_outbox_entries("owner-a", "run-1").empty());
    std::vector<neograph::HookOutboxEntry> hooks{pending_hook_outbox_entry('d'), pending_hook_outbox_entry('e')};
    std::sort(hooks.begin(), hooks.end(), [](const auto& left, const auto& right) {
        return left.data().invocation.id() < right.data().invocation.id();
    });
    const auto& low  = hooks[0];
    const auto& high = hooks[1];
    ASSERT_LT(low.data().invocation.id(), high.data().invocation.id());
    const auto stored_head_ids = [&] {
        std::vector<std::string> ids;
        for (const auto& head : store.load_hook_outbox_entries("owner-a", "run-1")) ids.push_back(head.id());
        return ids;
    };

    const auto initial = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, initial), ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(stored_head_ids().empty());

    auto first = javascript_command_publication(initial, javascript_command_entry(1, false), 20);
    first.hook_outbox_entries = {high, low};
    ASSERT_EQ(store.compare_publish("owner-a", initial.journal_record.id, 1, first),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(stored_head_ids(), (std::vector<std::string>{low.id(), high.id()}));

    auto dispatched_data             = low.data();
    dispatched_data.state            = neograph::HookExecutionState::Dispatched;
    dispatched_data.attempt_count    = low.data().attempt_count + 1;
    dispatched_data.fencing_token    = low.data().fencing_token + 1;
    dispatched_data.lease_expires_at = dispatched_data.deadline;
    const auto low_dispatched        = neograph::HookOutboxEntry::create(std::move(dispatched_data));
    auto second = javascript_command_publication(first, javascript_command_entry(2, true), 30);
    second.hook_outbox_entries = {low_dispatched};
    ASSERT_EQ(store.compare_publish("owner-a", first.journal_record.id, 1, second),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(stored_head_ids(), (std::vector<std::string>{low_dispatched.id(), high.id()}));

    const auto low_succeeded =
        hook_outbox_entry_with_state(low_dispatched, neograph::HookExecutionState::Succeeded);
    auto third = javascript_command_publication(second, javascript_command_entry(3, false, 2), 40);
    third.hook_outbox_entries = {low_succeeded};
    ASSERT_EQ(store.compare_publish("owner-a", second.journal_record.id, 1, third),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(stored_head_ids(), (std::vector<std::string>{low_succeeded.id(), high.id()}));

    // A publication that names no hook leaves every head as it is.
    auto fourth = javascript_command_publication(third, javascript_command_entry(4, true, 2), 50);
    ASSERT_EQ(store.compare_publish("owner-a", third.journal_record.id, 1, fourth),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(stored_head_ids(), (std::vector<std::string>{low_succeeded.id(), high.id()}));
}

TEST_P(ProgramTransitionStoreConformance, TimedOutMandatoryHookBlocksReplacement) {
    auto& store = primary_store();
    const auto boundary = publish_replacement_boundary(store);
    const auto lineage = store.load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(lineage);
    const auto predecessor = store.load_generation("owner-a", lineage->lineage_id(), 1);
    ASSERT_TRUE(predecessor);

    auto timed_source = javascript_command_publication(
        boundary.publication, javascript_command_entry(3, false, 2), 35);
    timed_source.commands.clear();
    attach_same_generation_lineage(timed_source, *lineage);
    const auto pending = pending_hook_outbox_entry();
    timed_source.hook_outbox_entries = {
        hook_outbox_entry_with_state(pending, neograph::HookExecutionState::TimedOut)};
    ASSERT_EQ(store.compare_publish("owner-a", boundary.publication.journal_record.id, 1, timed_source),
              ProgramTransitionPublishResult::Published);

    const auto current = store.load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(current);
    const auto input = json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}},
                            {"previous_run_id", "run-1"}};
    auto successor = start_publication_for(
        "run-2", digest('7'), digest('8'),
        program_replacement_remaining_budget(timed_source.run_record, *current, 40), 40, input);
    attach_replacement_successor(successor, *current, *predecessor, timed_source.run_record,
                                 boundary.completed_checkpoint);
    EXPECT_EQ(store.compare_publish("owner-a", {}, 1, successor),
              ProgramTransitionPublishResult::Conflict);
}

namespace {
// A second interruption of a resumed run, publishing one pending effect.
ProgramTransitionPublication second_interruption_publication(
    const ProgramTransitionPublication& resumed, std::string effect_id) {
    const auto old_run = resumed.run_record;
    const auto pending = pending_effect(std::move(effect_id));
    const auto cp      = checkpoint();
    auto       journal = ProgramJournalRecord::create({resumed.journal_record.id,
                                                       "run-1",
                                                       digest('1'),
                                                       digest('2'),
                                                       resumed.journal_record.sequence + 1,
                                                       {"root", ContinuationState::Interrupted, 2},
                                                       budget(),
                                                       {},
                                                       cp,
                                                       40});
    ProgramResultData result_data;
    result_data.status             = ProgramTerminalStatus::Interrupted;
    result_data.run_id             = "run-1";
    result_data.program_version_id = digest('1');
    result_data.bundle_id          = digest('2');
    result_data.attempt            = 2;
    result_data.output             = json::object();
    result_data.remaining_budget   = budget();
    result_data.checkpoint         = cp;
    result_data.interrupt = ProgramInterrupt{"main", pending.core_interrupt_value(), std::nullopt, pending};

    ProgramRunRecordData data;
    data.owner_scope         = old_run.owner_scope();
    data.run_id              = old_run.run_id();
    data.program_version_id  = old_run.program_version_id();
    data.bundle_id           = old_run.bundle_id();
    data.binding_fingerprint = old_run.binding_fingerprint();
    data.invocation          = old_run.invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.exact_checkpoint    = cp;
    data.pending_effect      = pending;
    data.terminal_result     = ProgramResult::create(std::move(result_data));
    data.journal_head        = journal.id;
    data.event_sequence      = old_run.event_sequence() + 1;
    data.effect_sequence     = old_run.effect_sequence() + 1;
    data.created_at_ms       = old_run.created_at_ms();
    data.updated_at_ms       = 40;
    return {ProgramRunRecord::create(std::move(data)),
            journal,
            {event(old_run.event_sequence() + 1, ProgramEventKind::Terminal,
                   ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 40, 2)},
            {{old_run.effect_sequence() + 1, pending}}};
}
}  // namespace

// ---------------------------------------------------------------------------
// Contract clauses that need the backend's help: fault injection, a second
// connection, a restart or a corrupted record.
// ---------------------------------------------------------------------------

namespace {
// Fails the `stage` write of `publication`, checks that the committed state did not move, and
// publishes the same publication once the fault is gone.
template <typename Unchanged>
void expect_fault_leaves_state_then_retries(StoreDeployment&                    deployment,
                                            BlockingProgramTransitionStore&             store,
                                            WriteStage                          stage,
                                            std::string_view                    expected_head,
                                            const ProgramTransitionPublication& publication,
                                            Unchanged&&                         unchanged) {
    SCOPED_TRACE(neograph::program::test_support::write_stage_name(stage));
    deployment.arm_fault(stage);
    EXPECT_THROW((void)store.compare_publish("owner-a", expected_head, 1, publication),
                 std::runtime_error);
    deployment.disarm_faults();
    unchanged();
    EXPECT_EQ(store.compare_publish("owner-a", expected_head, 1, publication),
              ProgramTransitionPublishResult::Published);
}
}  // namespace

// Unit atomicity: the writes of one publication commit together. Whichever of them fails, the
// committed state stays exactly as it was, and the same publication then publishes.
TEST_P(ProgramTransitionStoreConformance, FailedWriteLeavesNoPartialPublication) {
    for (const auto stage : {WriteStage::Run, WriteStage::Events}) {
        StoreDeployment dep = fresh_deployment();
        const auto      store = dep.blocking_transition_store();
        const auto      start = start_publication();
        ASSERT_EQ(store->compare_publish("owner-a", {}, 1, start),
                  ProgramTransitionPublishResult::Published);
        const auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                                   ContinuationState::Completed);
        expect_fault_leaves_state_then_retries(
            dep, *store, stage, start.journal_record.id, terminal, [&] {
                EXPECT_EQ(store->latest("owner-a", "run-1")->id, start.journal_record.id);
                EXPECT_FALSE(store->load("owner-a", "run-1")->terminal_result());
                EXPECT_EQ(store->load_events("owner-a", "run-1").size(), 1U);
            });
        EXPECT_EQ(store->load_events("owner-a", "run-1").size(), 2U);
    }
    {
        StoreDeployment dep = fresh_deployment();
        const auto      store = dep.blocking_transition_store();
        const auto      start = start_publication();
        ASSERT_EQ(store->compare_publish("owner-a", {}, 1, start),
                  ProgramTransitionPublishResult::Published);
        const auto interrupted = interrupted_effect_publication(start);
        expect_fault_leaves_state_then_retries(
            dep, *store, WriteStage::Effects, start.journal_record.id, interrupted, [&] {
                EXPECT_EQ(store->latest("owner-a", "run-1")->id, start.journal_record.id);
                EXPECT_EQ(store->load_events("owner-a", "run-1").size(), 1U);
                EXPECT_TRUE(store->load_effects("owner-a", "run-1").empty());
            });
        EXPECT_EQ(store->load_effects("owner-a", "run-1").size(), 1U);
    }
    {
        StoreDeployment dep = fresh_deployment();
        const auto      store   = dep.blocking_transition_store();
        auto            initial = start_publication();
        initial.context_publication = context_publication(1);
        expect_fault_leaves_state_then_retries(
            dep, *store, WriteStage::Context, {}, initial, [&] {
                EXPECT_FALSE(store->load("owner-a", "run-1"));
                EXPECT_TRUE(store->load_events("owner-a", "run-1").empty());
                EXPECT_TRUE(store->load_context_publications("owner-a", "run-1").empty());
            });
        EXPECT_EQ(store->load_context_publications("owner-a", "run-1").size(), 1U);
    }
    {
        StoreDeployment dep = fresh_deployment();
        const auto      store   = dep.blocking_transition_store();
        auto            initial = start_publication();
        initial.hook_outbox_entries = {pending_hook_outbox_entry()};
        expect_fault_leaves_state_then_retries(
            dep, *store, WriteStage::Hooks, {}, initial, [&] {
                EXPECT_FALSE(store->load("owner-a", "run-1"));
                EXPECT_TRUE(store->load_events("owner-a", "run-1").empty());
                EXPECT_TRUE(store->load_hook_outbox_entries("owner-a", "run-1").empty());
            });
        EXPECT_EQ(store->load_hook_outbox_entries("owner-a", "run-1").size(), 1U);
    }
    {
        StoreDeployment dep = fresh_deployment();
        const auto      store   = dep.blocking_transition_store();
        auto            initial = start_publication();
        attach_initial_lineage(initial);
        expect_fault_leaves_state_then_retries(
            dep, *store, WriteStage::Lineage, {}, initial, [&] {
                EXPECT_FALSE(store->load("owner-a", "run-1"));
                EXPECT_TRUE(store->load_events("owner-a", "run-1").empty());
                EXPECT_FALSE(store->load_lineage("owner-a", initial.run_lineage->lineage_id()));
                EXPECT_FALSE(store->load_run_lineage("owner-a", "run-1"));
                EXPECT_FALSE(store->load_generation("owner-a", initial.run_lineage->lineage_id(), 1));
            });
        EXPECT_TRUE(store->load_generation("owner-a", initial.run_lineage->lineage_id(), 1));
    }
}

// The steps of the v3 write that the in-memory store stages beside its own layout (and that the JavaScript backend reaches
// through it): a fault at any of them leaves the committed state exactly as it was, and the same publication then
// publishes. The point that fired is the armed one.
TEST_P(ProgramTransitionStoreConformance, FaultAtAV3StepLeavesNoPartialPublication) {
    if (!neograph::program::test_support::backend_has_v3_write_steps(GetParam().backend))
        GTEST_SKIP() << "the backend has no v3 write steps";
    for (const auto point : neograph::program::test_support::v3_publication_fault_points()) {
        SCOPED_TRACE(static_cast<int>(point));
        StoreDeployment dep(GetParam().backend, GetParam().form, GetParam().path,
                            neograph::program::test_support::MemoryStoreKind::WithLayout);
        const auto      store = dep.blocking_transition_store();
        const auto      start = start_publication();
        ASSERT_EQ(store->compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
        const auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed, ContinuationState::Completed);
        dep.arm_v3_fault(point);
        EXPECT_THROW((void)store->compare_publish("owner-a", start.journal_record.id, 1, terminal), std::runtime_error);
        EXPECT_EQ(store->latest("owner-a", "run-1")->id, start.journal_record.id);
        EXPECT_FALSE(store->load("owner-a", "run-1")->terminal_result());
        EXPECT_EQ(store->load_events("owner-a", "run-1").size(), 1U);
        EXPECT_EQ(store->compare_publish("owner-a", start.journal_record.id, 1, terminal),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store->load_events("owner-a", "run-1").size(), 2U);
    }
}

// A spawn stages a relation segment and a relation ref move besides the run's: a fault at either leaves the parent's
// relation set and the child as they were.
TEST_P(ProgramTransitionStoreConformance, FaultAtTheRelationStepsOfASpawnLeavesNoPartialPublication) {
    if (!neograph::program::test_support::backend_has_v3_write_steps(GetParam().backend))
        GTEST_SKIP() << "the backend has no v3 write steps";
    for (const auto point : {ProgramTransitionFaultPoint::AfterRelationSegment, ProgramTransitionFaultPoint::AfterRelationRefMove}) {
        SCOPED_TRACE(static_cast<int>(point));
        StoreDeployment dep(GetParam().backend, GetParam().form, GetParam().path,
                            neograph::program::test_support::MemoryStoreKind::WithLayout);
        const auto      store = dep.blocking_transition_store();
        ASSERT_EQ(store->compare_publish("owner-a", {}, 1, relation_parent_start()), ProgramTransitionPublishResult::Published);
        const auto spawn = relation_spawn_publication("child-1", 1);
        dep.arm_v3_fault(point);
        EXPECT_THROW((void)store->compare_publish("owner-a", {}, 1, spawn), std::runtime_error);
        EXPECT_FALSE(store->load("owner-a", "child-1").has_value());
        EXPECT_FALSE(store->load_child_relation_head("owner-a", "run-1").has_value());
        EXPECT_FALSE(store->load_child_relation("owner-a", "run-1", "child-1").has_value());
        EXPECT_EQ(store->compare_publish("owner-a", {}, 1, spawn), ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store->load_child_relation_head("owner-a", "run-1")->count(), 1U);
    }
}

// A replacement moves the source's context and hook ownership in the same unit as the new
// generation: a failed write leaves the source as the only owner.
TEST_P(ProgramTransitionStoreConformance, ChildRelationWritesCommitWithTheirPublicationOrNotAtAll) {
    StoreDeployment dep = fresh_deployment();
    const auto      store = dep.blocking_transition_store();
    ASSERT_EQ(store->compare_publish("owner-a", {}, 1, relation_parent_start()),
              ProgramTransitionPublishResult::Published);
    const auto spawn = relation_spawn_publication("child-1", 1);
    expect_fault_leaves_state_then_retries(dep, *store, WriteStage::Relation, {}, spawn, [&] {
        EXPECT_FALSE(store->load("owner-a", "child-1").has_value());
        EXPECT_FALSE(store->load_child_relation_head("owner-a", "run-1").has_value());
        EXPECT_FALSE(store->load_child_relation("owner-a", "run-1", "child-1").has_value());
    });
    EXPECT_TRUE(store->load_child_relation("owner-a", "run-1", "child-1").has_value());
    EXPECT_EQ(store->load_child_relation_head("owner-a", "run-1")->count(), 1U);
}

TEST_P(ProgramTransitionStoreConformance, FailedWriteLeavesTheSourceAsTheOnlyOwnerAcrossAReplacement) {
    for (const auto stage : {WriteStage::Run, WriteStage::Context, WriteStage::Lineage}) {
        SCOPED_TRACE(neograph::program::test_support::write_stage_name(stage));
        StoreDeployment dep = fresh_deployment();
        const auto      store_owner = dep.blocking_transition_store();
        auto&           store       = *store_owner;
        const auto source_context = context_publication(1);
        const auto source_hook    = pending_hook_outbox_entry();
        const auto boundary = publish_replacement_boundary(store, false, source_context, {source_hook});
        const auto lineage  = store.load_run_lineage("owner-a", "run-1");
        ASSERT_TRUE(lineage);
        const auto predecessor =
            store.load_generation("owner-a", lineage->lineage_id(), lineage->active_generation());
        ASSERT_TRUE(predecessor);
        auto successor = start_publication_for(
            "run-2", digest('7'), digest('8'),
            program_replacement_remaining_budget(boundary.publication.run_record, *lineage, 40), 40,
            json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}}, {"previous_run_id", "run-1"}});
        successor.context_publication = transferred_context_publication(source_context, "run-2");
        attach_replacement_successor(successor, *lineage, *predecessor,
                                     boundary.publication.run_record, boundary.completed_checkpoint,
                                     {source_context}, {source_hook});

        dep.arm_fault(stage);
        EXPECT_THROW((void)store.compare_publish("owner-a", {}, 1, successor), std::runtime_error);
        dep.disarm_faults();
        EXPECT_FALSE(store.load("owner-a", "run-2"));
        EXPECT_EQ(store.load_lineage("owner-a", lineage->lineage_id())->id(), lineage->id());
        EXPECT_FALSE(store.load_generation("owner-a", lineage->lineage_id(), 2));
        EXPECT_EQ(store.load_context_publications("owner-a", "run-1").front().epoch.id(),
                  source_context.epoch.id());
        EXPECT_EQ(store.load_hook_outbox_entries("owner-a", "run-1").front().id(), source_hook.id());
        EXPECT_EQ(store.compare_publish("owner-a", {}, 1, successor),
                  ProgramTransitionPublishResult::Published);
    }
}

// Own writes: a publication that returned Published is visible to every later read, including
// reads from another connection to the same data.
TEST_P(ProgramTransitionStoreConformance, CommittedPublicationIsVisibleToAnotherConnection) {
    auto&      writer = primary_store();
    const auto reader = second_store();
    const auto start  = start_publication();
    ASSERT_EQ(writer.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    {
        const auto head = reader->load_run_publication_head("owner-a", "run-1");
        ASSERT_TRUE(head);
        EXPECT_EQ(head->run_record.id(), start.run_record.id());
        EXPECT_EQ(head->journal_record.id, start.journal_record.id);
    }
    const auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                               ContinuationState::Completed);
    ASSERT_EQ(writer.compare_publish("owner-a", start.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Published);
    const auto head = reader->load_run_publication_head("owner-a", "run-1");
    ASSERT_TRUE(head);
    EXPECT_EQ(head->run_record.id(), terminal.run_record.id());
    EXPECT_EQ(head->journal_record.id, terminal.journal_record.id);
    EXPECT_EQ(reader->latest("owner-a", "run-1")->id, terminal.journal_record.id);
    EXPECT_EQ(reader->load_events("owner-a", "run-1").size(), 2U);
    EXPECT_EQ(reader->load_events("owner-a", "run-1", 1).size(), 1U);
    // The reader's own retry of the writer's publication is an exact retry, not a conflict.
    EXPECT_EQ(reader->compare_publish("owner-a", start.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::AlreadyPresent);
}

// Owner isolation on the write path: a publication cannot be published under, or read from,
// another owner.
TEST_P(ProgramTransitionStoreConformance, PublicationForAnotherOwnerIsRefused) {
    auto&      store = primary_store();
    const auto start = start_publication();
    EXPECT_EQ(store.compare_publish("owner-b", {}, 1, start), ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.compare_publish("", {}, 1, start), ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-a", "run-1"));
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.compare_publish("owner-b", {}, 1, start), ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(store.load("owner-b", "run-1"));
    EXPECT_FALSE(store.latest("owner-b", "run-1"));
    EXPECT_FALSE(store.load_run_publication_head("owner-b", "run-1"));
    EXPECT_TRUE(store.load_events("owner-b", "run-1").empty());
    EXPECT_TRUE(store.load_javascript_commands("owner-b", "run-1").empty());
    EXPECT_FALSE(store.load("", "run-1"));
    EXPECT_FALSE(store.load("owner-a", ""));
}

// Duplicate refusal: an effect id is published once per run.
TEST_P(ProgramTransitionStoreConformance, ReusedEffectIdIsRefused) {
    auto&      store       = primary_store();
    const auto start       = start_publication();
    const auto interrupted = interrupted_effect_publication(start);
    const auto resumed     = resumed_effect_publication(interrupted);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, interrupted),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish("owner-a", interrupted.journal_record.id, 1, resumed),
              ProgramTransitionPublishResult::Published);

    const auto reused = second_interruption_publication(resumed, "effect-one");
    EXPECT_EQ(store.compare_publish("owner-a", resumed.journal_record.id, 1, reused),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.latest("owner-a", "run-1")->id, resumed.journal_record.id);
    EXPECT_EQ(store.load_effects("owner-a", "run-1").size(), 1U);

    const auto fresh = second_interruption_publication(resumed, "effect-two");
    ASSERT_EQ(store.compare_publish("owner-a", resumed.journal_record.id, 1, fresh),
              ProgramTransitionPublishResult::Published);
    const auto effects = store.load_effects("owner-a", "run-1");
    ASSERT_EQ(effects.size(), 2U);
    EXPECT_EQ(effects[0].sequence(), 1U);
    EXPECT_EQ(effects[1].sequence(), 2U);
    EXPECT_EQ(effects[1].effect().effect_id(), "effect-two");
}

// Durability and restart: after the store is closed and opened again, every committed
// publication is still there and a retry whose acknowledgement was lost is still recognized.
TEST_P(ProgramTransitionStoreConformance, PublishedStateSurvivesRestart) {
    if (!deployment().durable()) GTEST_SKIP() << NOT_DURABLE;
    auto initial = start_publication();
    initial.context_publication = context_publication(1);
    initial.hook_outbox_entries = {pending_hook_outbox_entry()};
    attach_initial_lineage(initial);
    auto interrupted = interrupted_effect_publication(initial);
    attach_same_generation_lineage(interrupted, *initial.run_lineage);
    ASSERT_EQ(primary_store().compare_publish("owner-a", {}, 1, initial),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(primary_store().compare_publish("owner-a", initial.journal_record.id, 1, interrupted),
              ProgramTransitionPublishResult::Published);

    restart_store();
    auto& store = primary_store();
    ASSERT_TRUE(store.load("owner-a", "run-1"));
    EXPECT_EQ(store.load("owner-a", "run-1")->id(), interrupted.run_record.id());
    EXPECT_EQ(store.latest("owner-a", "run-1")->id, interrupted.journal_record.id);
    EXPECT_EQ(store.load_events("owner-a", "run-1").size(), 2U);
    EXPECT_EQ(store.load_effects("owner-a", "run-1").size(), 1U);
    EXPECT_EQ(store.load_context_publications("owner-a", "run-1").size(), 1U);
    EXPECT_EQ(store.load_hook_outbox_entries("owner-a", "run-1").size(), 1U);
    const auto lineage = store.load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(lineage);
    EXPECT_EQ(lineage->id(), interrupted.run_lineage->id());
    EXPECT_EQ(store.load_generation("owner-a", lineage->lineage_id(), 1)->id(),
              initial.run_generation->id());
    EXPECT_FALSE(store.load("owner-b", "run-1"));

    EXPECT_EQ(store.compare_publish("owner-a", initial.journal_record.id, 1, interrupted),
              ProgramTransitionPublishResult::AlreadyPresent);
    const auto resumed = resumed_effect_publication(interrupted);
    auto       next    = resumed;
    attach_same_generation_lineage(next, *interrupted.run_lineage);
    EXPECT_EQ(store.compare_publish("owner-a", interrupted.journal_record.id, 1, next),
              ProgramTransitionPublishResult::Published);
}

// An execution lease is part of the durable state: it still fences ordinary publication after
// a restart, and the holder can still release it.
TEST_P(ProgramTransitionStoreConformance, ExecutionLeaseSurvivesRestart) {
    if (!deployment().durable()) GTEST_SKIP() << NOT_DURABLE;
    auto start = start_publication();
    attach_initial_lineage(start);
    const auto lease = execution_lease(start);
    ASSERT_EQ(primary_store().compare_publish_execution("owner-a", "", 1, start, std::nullopt, lease),
              ProgramTransitionPublishResult::Published);
    restart_store();
    auto& store = primary_store();
    ASSERT_TRUE(store.load_execution_lease("owner-a", "run-1"));
    EXPECT_EQ(store.load_execution_lease("owner-a", "run-1")->id(), lease.id());
    EXPECT_FALSE(store.load_execution_lease("owner-b", "run-1"));

    auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                         ContinuationState::Completed);
    attach_same_generation_lineage(terminal, *start.run_lineage);
    EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.compare_publish_execution("owner-a", start.journal_record.id, 1, terminal, lease,
                                              std::nullopt),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(store.load_execution_lease("owner-a", "run-1"));
}

// Fail closed and tamper detection: a stored record whose bytes are not canonical is never
// read as a valid state, and never extended.
TEST_P(ProgramTransitionStoreConformance, TamperedStoredRunRecordFailsClosed) {
    if (!deployment().durable()) GTEST_SKIP() << NOT_DURABLE;
    const auto start = start_publication();
    ASSERT_EQ(primary_store().compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);
    const auto loaded_before_tamper = primary_store().load("owner-a", "run-1");
    ASSERT_TRUE(loaded_before_tamper.has_value());
    EXPECT_EQ(loaded_before_tamper->id(), start.run_record.id());
    EXPECT_EQ(loaded_before_tamper->serialize_canonical(),
              start.run_record.serialize_canonical());
    ASSERT_TRUE(primary_store().load_run_publication_head("owner-a", "run-1"));
    ASSERT_TRUE(primary_store().load_command_publication_head("owner-a", "run-1"));
    deployment().corrupt_run_record("owner-a", "run-1");
    const auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                               ContinuationState::Completed);
    for (const bool after_restart : {false, true}) {
        if (after_restart) restart_store();
        auto& store = primary_store();
        EXPECT_THROW((void)store.load("owner-a", "run-1"), std::exception);
        EXPECT_THROW((void)store.load_run_publication_head("owner-a", "run-1"), std::exception);
        EXPECT_THROW((void)store.load_command_publication_head("owner-a", "run-1"),
                     std::exception);
        EXPECT_THROW((void)store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
                     std::exception);
        EXPECT_FALSE(store.load("owner-b", "run-1"));
    }
}

// Fail closed and tamper detection, key binding: a stored row whose identity column disagrees
// with the record in its bytes is never returned as that record.
TEST_P(ProgramTransitionStoreConformance, StoredGenerationRowMustAgreeWithItsRecord) {
    if (!deployment().durable()) GTEST_SKIP() << NOT_DURABLE;
    auto start = start_publication();
    attach_initial_lineage(start);
    ASSERT_EQ(primary_store().compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);
    const auto lineage_id = start.run_lineage->lineage_id();
    ASSERT_TRUE(primary_store().load_generation("owner-a", lineage_id, 1));
    deployment().corrupt_generation_identity("owner-a", lineage_id);
    restart_store();
    EXPECT_THROW((void)primary_store().load_generation("owner-a", lineage_id, 1),
                 std::invalid_argument);
}

// Key binding for the execution lease: a stored lease whose id column disagrees with the lease
// in its bytes is never returned.
TEST_P(ProgramTransitionStoreConformance, StoredLeaseRowMustAgreeWithItsRecord) {
    if (!deployment().durable()) GTEST_SKIP() << NOT_DURABLE;
    auto start = start_publication();
    attach_initial_lineage(start);
    const auto lease = execution_lease(start);
    ASSERT_EQ(primary_store().compare_publish_execution("owner-a", "", 1, start, std::nullopt, lease),
              ProgramTransitionPublishResult::Published);
    ASSERT_TRUE(primary_store().load_execution_lease("owner-a", "run-1"));
    deployment().corrupt_lease_identity("owner-a", "run-1");
    restart_store();
    EXPECT_THROW((void)primary_store().load_execution_lease("owner-a", "run-1"),
                 std::invalid_argument);
}

// Key binding for the lineage: a stored head or history record that is not the lineage it is
// stored under is never returned.
TEST_P(ProgramTransitionStoreConformance, StoredLineageRecordsMustAgreeWithTheirKey) {
    if (!deployment().durable()) GTEST_SKIP() << NOT_DURABLE;
    auto first = start_publication();
    attach_initial_lineage(first);
    auto second = start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_initial_lineage(second);
    ASSERT_EQ(primary_store().compare_publish("owner-a", {}, 1, first),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(primary_store().compare_publish("owner-a", {}, 1, second),
              ProgramTransitionPublishResult::Published);
    const auto first_lineage  = first.run_lineage->lineage_id();
    const auto second_lineage = second.run_lineage->lineage_id();
    ASSERT_TRUE(primary_store().load_lineage("owner-a", first_lineage));
    ASSERT_TRUE(primary_store().load_lineage_head("owner-a", first_lineage, first.run_lineage->id()));
    deployment().replace_lineage_records("owner-a", second_lineage, first_lineage);
    restart_store();
    EXPECT_THROW((void)primary_store().load_lineage("owner-a", first_lineage),
                 std::invalid_argument);
    EXPECT_THROW((void)primary_store().load_lineage_head("owner-a", first_lineage,
                                                         first.run_lineage->id()),
                 std::invalid_argument);
    EXPECT_TRUE(primary_store().load_lineage("owner-a", second_lineage));
}

// Fail closed: a stored command row whose coordinate column disagrees with the entry in its
// bytes is corruption, in a read and in the check that decides a publication. Every store
// raises the same typed error; none reads it as a refusal.
TEST_P(ProgramTransitionStoreConformance, StoredCommandRowMustAgreeWithItsCoordinate) {
    if (!deployment().durable()) GTEST_SKIP() << NOT_DURABLE;
    const auto start = start_publication();
    ASSERT_EQ(primary_store().compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);
    const auto pending =
        javascript_command_publication(start, javascript_command_entry(1, false), 20);
    ASSERT_EQ(primary_store().compare_publish("owner-a", start.journal_record.id, 1, pending),
              ProgramTransitionPublishResult::Published);
    deployment().corrupt_command_coordinate("owner-a", "run-1");
    restart_store();
    auto& store = primary_store();
    EXPECT_THROW((void)store.load_javascript_commands("owner-a", "run-1"), std::invalid_argument);
    const auto completed =
        javascript_command_publication(pending, javascript_command_entry(2, true), 30);
    EXPECT_THROW((void)store.compare_publish("owner-a", pending.journal_record.id, 1, completed),
                 std::invalid_argument);
    EXPECT_EQ(store.latest("owner-a", "run-1")->id, pending.journal_record.id);
}

// An expected head that cannot be a journal head matches no stored head, so the publication is
// refused without reading the state it would be compared with. A stored record that cannot be
// read does not turn that refusal into an error.
TEST_P(ProgramTransitionStoreConformance, MalformedExpectedHeadIsRefusedBeforeStateIsRead) {
    const auto start = start_publication();
    EXPECT_EQ(primary_store().compare_publish("owner-a", "not-a-journal-head", 1, start),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(primary_store().load("owner-a", "run-1"));
    ASSERT_EQ(primary_store().compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);
    const auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                               ContinuationState::Completed);
    EXPECT_EQ(primary_store().compare_publish("owner-a", "not-a-journal-head", 1, terminal),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(primary_store().latest("owner-a", "run-1")->id, start.journal_record.id);
    if (!deployment().durable()) return;
    deployment().corrupt_run_record("owner-a", "run-1");
    restart_store();
    EXPECT_EQ(primary_store().compare_publish("owner-a", "not-a-journal-head", 1, terminal),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_THROW((void)primary_store().compare_publish("owner-a", start.journal_record.id, 1, terminal),
                 std::exception);
}

// A transition store that implements no JavaScript command journal read refuses to answer
// instead of reporting an empty journal.
TEST(ProgramTransitionStoreTest, UnimplementedDurableReadsFailClosed) {
    CommandReadUnsupportedStore    unsupported;
    BlockingProgramTransitionStore store(unsupported);
    EXPECT_THROW((void)store.load_javascript_commands("owner-a", "run-1"), std::runtime_error);
    EXPECT_THROW((void)store.load_context_publications("owner-a", "run-1"), std::runtime_error);
    EXPECT_THROW((void)store.load_child_syntheses("owner-a", "run-1"), std::runtime_error);
    EXPECT_THROW((void)store.load_hook_outbox_entries("owner-a", "run-1"), std::runtime_error);
}

namespace {
// A run that finished with its provider-budget custody, the exact record a recorded replay
// starts from. It has a lineage, which the replay debits.
ProgramTransitionPublication published_finished_source(BlockingProgramTransitionStore& store) {
    auto start = start_publication();
    attach_initial_lineage(start);
    if (store.compare_publish("owner-a", {}, 1, start) != ProgramTransitionPublishResult::Published)
        throw std::runtime_error("could not publish the replay source");
    auto finished = terminal_publication(start, ProgramTerminalStatus::Completed,
                                         ContinuationState::Completed, 20, true);
    attach_same_generation_lineage(finished, *start.run_lineage);
    if (store.compare_publish("owner-a", start.journal_record.id, 1, finished) !=
        ProgramTransitionPublishResult::Published)
        throw std::runtime_error("could not publish the finished replay source");
    return finished;
}

// The first publication of a recorded replay of `source`: a new run and lineage that take the
// source lineage's whole remainder, recorded as one debit of the source in the same unit.
ProgramTransitionPublication recorded_replay_publication(const ProgramTransitionPublication& source,
                                                         std::string run_id = "run-2") {
    auto target = start_publication_for(std::move(run_id), digest('1'), digest('2'), budget(), 30);
    auto data   = copy_run_record_data(target.run_record);
    data.recorded_binding_set_fingerprint = digest('f');
    target.run_record                     = ProgramRunRecord::create(std::move(data));
    attach_initial_lineage(target);
    const auto& previous                  = *source.run_lineage;
    target.recorded_replay_source = ProgramRecordedReplaySource{
        source.run_record.run_id(), source.run_record.id(), source.run_record.journal_head(),
        previous.id()};
    target.recorded_replay_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        previous.owner_scope(), previous.lineage_id(), previous.root_run_id(),
        previous.active_generation(), previous.active_generation_id(),
        previous.active_run_record_id(), previous.active_journal_head(), RunBudget{},
        previous.inflight_reservation(), previous.id(), previous.created_at_ms(), 30,
        previous.committed_descendant_budget()});
    return target;
}
}  // namespace

// ---------------------------------------------------------------------------
// Golden verdicts. Each row publishes into an empty store and names what the last
// call returned or threw. The rows pin the validator's decisions, so a change to how
// a store reaches one has to change a row, and every backend has to agree on it.
// ---------------------------------------------------------------------------

namespace {
using Verdict = std::string;

Verdict verdict_of(ProgramTransitionPublishResult result) {
    switch (result) {
    case ProgramTransitionPublishResult::Published: return "Published";
    case ProgramTransitionPublishResult::AlreadyPresent: return "AlreadyPresent";
    case ProgramTransitionPublishResult::Conflict: return "Conflict";
    case ProgramTransitionPublishResult::Stale: return "Stale";
    case ProgramTransitionPublishResult::Unknown: return "Unknown";
    case ProgramTransitionPublishResult::Collected: return "Collected";
    case ProgramTransitionPublishResult::RetryableConflict: return "RetryableConflict";
    }
    return "a value the enum does not name";
}

template <typename Call>
Verdict verdict_of_call(Call&& call) {
    try {
        return verdict_of(call());
    } catch (const std::invalid_argument&) {
        return "throws invalid_argument";
    } catch (const std::runtime_error&) {
        return "throws runtime_error";
    } catch (...) {
        return "throws unexpected";
    }
}

struct GoldenRow {
    const char* name;
    Verdict     expected;
    std::function<Verdict(BlockingProgramTransitionStore&)> run;
};

ProgramTransitionPublication published(BlockingProgramTransitionStore&       store,
                                       ProgramTransitionPublication publication,
                                       std::string_view             expected_head = {}) {
    if (store.compare_publish("owner-a", expected_head, 1, publication) !=
        ProgramTransitionPublishResult::Published)
        throw std::runtime_error("golden setup publication was not published");
    return publication;
}

ProgramTransitionPublication published_start(BlockingProgramTransitionStore& store, bool lineage = false) {
    auto start = start_publication();
    if (lineage) attach_initial_lineage(start);
    return published(store, std::move(start));
}

ProgramTransitionPublication published_interrupted_source(BlockingProgramTransitionStore& store) {
    auto source_start = published_start(store, true);
    auto source       = interrupted_effect_publication(source_start);
    attach_same_generation_lineage(source, *source_start.run_lineage);
    return published(store, std::move(source), source_start.journal_record.id);
}

ProgramTransitionPublication fork_of(const ProgramTransitionPublication& source,
                                     std::string                         run_id) {
    auto target = start_publication_for(std::move(run_id), digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(target);
    target.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(target, *source.run_lineage);
    return target;
}

const std::vector<GoldenRow>& golden_rows() {
    static const std::vector<GoldenRow> rows{
        {"first publication", "Published",
         [](auto& store) {
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, start_publication()); });
         }},
        {"exact retry of the first publication", "AlreadyPresent",
         [](auto& store) {
             published_start(store);
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, start_publication()); });
         }},
        {"first publication naming an expected head", "Conflict",
         [](auto& store) {
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", digest('9'), 1, start_publication()); });
         }},
        {"first publication under another owner", "Conflict",
         [](auto& store) {
             return verdict_of_call([&] { return store.compare_publish("owner-b", {}, 1, start_publication()); });
         }},
        {"increment against the head", "Published",
         [](auto& store) {
             const auto start = published_start(store);
             return verdict_of_call([&] {
                 return store.compare_publish(
                     "owner-a", start.journal_record.id, 1,
                     terminal_publication(start, ProgramTerminalStatus::Completed,
                                          ContinuationState::Completed));
             });
         }},
        {"exact retry of an increment", "AlreadyPresent",
         [](auto& store) {
             const auto start    = published_start(store);
             const auto terminal = published(
                 store, terminal_publication(start, ProgramTerminalStatus::Completed,
                                             ContinuationState::Completed),
                 start.journal_record.id);
             return verdict_of_call([&] {
                 return store.compare_publish("owner-a", start.journal_record.id, 1, terminal);
             });
         }},
        {"retry of an increment naming another head", "Conflict",
         [](auto& store) {
             const auto start    = published_start(store);
             const auto terminal = published(
                 store, terminal_publication(start, ProgramTerminalStatus::Completed,
                                             ContinuationState::Completed),
                 start.journal_record.id);
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", digest('9'), 1, terminal); });
         }},
        {"increment against an unknown head", "Conflict",
         [](auto& store) {
             const auto start = published_start(store);
             return verdict_of_call([&] {
                 return store.compare_publish(
                     "owner-a", digest('9'), 1,
                     terminal_publication(start, ProgramTerminalStatus::Completed,
                                          ContinuationState::Completed));
             });
         }},
        {"increment against a head that has moved", "Conflict",
         [](auto& store) {
             const auto start = published_start(store);
             published(store,
                       terminal_publication(start, ProgramTerminalStatus::Completed,
                                            ContinuationState::Completed),
                       start.journal_record.id);
             return verdict_of_call([&] {
                 return store.compare_publish(
                     "owner-a", start.journal_record.id, 1,
                     terminal_publication(start, ProgramTerminalStatus::Failed,
                                          ContinuationState::Failed, 21));
             });
         }},
        {"event sequence out of order", "Conflict",
         [](auto& store) {
             const auto start = published_start(store);
             auto       bad   = terminal_publication(start, ProgramTerminalStatus::Completed,
                                                     ContinuationState::Completed);
             bad.events.front().sequence = 7;
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", start.journal_record.id, 1, bad); });
         }},
        {"terminal result without a terminal event", "Conflict",
         [](auto& store) {
             const auto start = published_start(store);
             auto       bad   = terminal_publication(start, ProgramTerminalStatus::Completed,
                                                     ContinuationState::Completed);
             bad.events.clear();
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", start.journal_record.id, 1, bad); });
         }},
        {"effect outbox naming another effect", "Conflict",
         [](auto& store) {
             const auto start = published_start(store);
             auto       bad   = interrupted_effect_publication(start);
             bad.effects      = {ProgramEffectOutboxEntry(1, pending_effect("different-effect"))};
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", start.journal_record.id, 1, bad); });
         }},
        {"reused effect id", "Conflict",
         [](auto& store) {
             const auto start       = published_start(store);
             const auto interrupted = published(store, interrupted_effect_publication(start),
                                                 start.journal_record.id);
             const auto resumed     = published(store, resumed_effect_publication(interrupted),
                                                interrupted.journal_record.id);
             return verdict_of_call([&] {
                 return store.compare_publish("owner-a", resumed.journal_record.id, 1,
                                              second_interruption_publication(resumed, "effect-one"));
             });
         }},
        {"command published before its predecessor", "Conflict",
         [](auto& store) {
             const auto start   = published_start(store);
             const auto pending = published(
                 store, javascript_command_publication(start, javascript_command_entry(1, false), 20),
                 start.journal_record.id);
             return verdict_of_call([&] {
                 return store.compare_publish(
                     "owner-a", pending.journal_record.id, 1,
                     javascript_command_publication(pending, javascript_command_entry(2, false, 2), 25));
             });
         }},
        {"command completed twice", "Conflict",
         [](auto& store) {
             const auto start   = published_start(store);
             const auto pending = published(
                 store, javascript_command_publication(start, javascript_command_entry(1, false), 20),
                 start.journal_record.id);
             const auto completed = published(
                 store, javascript_command_publication(pending, javascript_command_entry(2, true), 30),
                 pending.journal_record.id);
             return verdict_of_call([&] {
                 return store.compare_publish(
                     "owner-a", completed.journal_record.id, 1,
                     javascript_command_publication(completed, javascript_command_entry(3, true), 40));
             });
         }},
        {"command completed with a conflicting payload", "Conflict",
         [](auto& store) {
             const auto start   = published_start(store);
             const auto pending = published(
                 store, javascript_command_publication(start, javascript_command_entry(1, false), 20),
                 start.journal_record.id);
             const auto conflicting = ProgramJavaScriptCommandJournalEntry(
                 ProgramJavaScriptCommandJournalEntryData{
                     2, digest('2'), 1,
                     JavaScriptCommand::call_core("journal:store", "main", json{{"input", 2}}),
                     digest('8'), json{{"status", "completed"}}});
             return verdict_of_call([&] {
                 return store.compare_publish(
                     "owner-a", pending.journal_record.id, 1,
                     javascript_command_publication(pending, conflicting, 30));
             });
         }},
        {"command with a sequence gap", "Conflict",
         [](auto& store) {
             const auto start   = published_start(store);
             const auto pending = published(
                 store, javascript_command_publication(start, javascript_command_entry(1, false), 20),
                 start.journal_record.id);
             return verdict_of_call([&] {
                 return store.compare_publish(
                     "owner-a", pending.journal_record.id, 1,
                     javascript_command_publication(pending, javascript_command_entry(3, true), 30));
             });
         }},
        {"command with a stale ordinal", "Conflict",
         [](auto& store) {
             const auto start   = published_start(store);
             const auto pending = published(
                 store, javascript_command_publication(start, javascript_command_entry(1, false), 20),
                 start.journal_record.id);
             const auto completed = published(
                 store, javascript_command_publication(pending, javascript_command_entry(2, true), 30),
                 pending.journal_record.id);
             return verdict_of_call([&] {
                 return store.compare_publish(
                     "owner-a", completed.journal_record.id, 1,
                     javascript_command_publication(completed, javascript_command_entry(3, false, 1), 40));
             });
         }},
        {"ordinary publication under a live lease", "Conflict",
         [](auto& store) {
             auto start = start_publication();
             attach_initial_lineage(start);
             store.compare_publish_execution("owner-a", "", 1, start, std::nullopt, execution_lease(start));
             auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                                  ContinuationState::Completed);
             attach_same_generation_lineage(terminal, *start.run_lineage);
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", start.journal_record.id, 1, terminal); });
         }},
        {"release with a lease that is not live", "Conflict",
         [](auto& store) {
             auto start = start_publication();
             attach_initial_lineage(start);
             store.compare_publish_execution("owner-a", "", 1, start, std::nullopt, execution_lease(start));
             auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                                  ContinuationState::Completed);
             attach_same_generation_lineage(terminal, *start.run_lineage);
             return verdict_of_call([&] {
                 return store.compare_publish_execution("owner-a", start.journal_record.id, 1, terminal,
                                                        execution_lease(start, digest('7')),
                                                        std::nullopt);
             });
         }},
        {"release with the live lease", "Published",
         [](auto& store) {
             auto start = start_publication();
             attach_initial_lineage(start);
             const auto lease = execution_lease(start);
             store.compare_publish_execution("owner-a", "", 1, start, std::nullopt, lease);
             auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                                  ContinuationState::Completed);
             attach_same_generation_lineage(terminal, *start.run_lineage);
             return verdict_of_call([&] {
                 return store.compare_publish_execution("owner-a", start.journal_record.id, 1, terminal,
                                                        lease, std::nullopt);
             });
         }},
        {"exact retry of a release", "AlreadyPresent",
         [](auto& store) {
             auto start = start_publication();
             attach_initial_lineage(start);
             const auto lease = execution_lease(start);
             store.compare_publish_execution("owner-a", "", 1, start, std::nullopt, lease);
             auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                                  ContinuationState::Completed);
             attach_same_generation_lineage(terminal, *start.run_lineage);
             store.compare_publish_execution("owner-a", start.journal_record.id, 1, terminal, lease,
                                             std::nullopt);
             return verdict_of_call([&] {
                 return store.compare_publish_execution("owner-a", start.journal_record.id, 1, terminal,
                                                        lease, std::nullopt);
             });
         }},
        {"increment that drops the run's lineage", "Conflict",
         [](auto& store) {
             const auto start = published_start(store, true);
             return verdict_of_call([&] {
                 return store.compare_publish(
                     "owner-a", start.journal_record.id, 1,
                     terminal_publication(start, ProgramTerminalStatus::Completed,
                                          ContinuationState::Completed));
             });
         }},
        {"increment that keeps the run's lineage", "Published",
         [](auto& store) {
             const auto start    = published_start(store, true);
             auto       terminal = terminal_publication(start, ProgramTerminalStatus::Completed,
                                                        ContinuationState::Completed);
             attach_same_generation_lineage(terminal, *start.run_lineage);
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", start.journal_record.id, 1, terminal); });
         }},
        {"legacy run adopting a lineage", "Published",
         [](auto& store) {
             const auto legacy   = published_start(store);
             auto       terminal = terminal_publication(legacy, ProgramTerminalStatus::Completed,
                                                        ContinuationState::Completed);
             attach_initial_lineage(terminal);
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", legacy.journal_record.id, 1, terminal); });
         }},
        {"successor generation without a receipt", "Conflict",
         [](auto& store) {
             const auto source = published_start(store, true);
             auto       target = start_publication_for("run-2", digest('7'), digest('8'), budget(), 20);
             attach_successor_lineage(target, *source.run_lineage);
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, target); });
         }},
        {"successor lineage that raises the budget", "Conflict",
         [](auto& store) {
             const auto source   = published_start(store, true);
             auto       raised   = budget();
             ++raised.max_dynamic_compiles;
             auto target = start_publication_for("run-2", digest('7'), digest('8'), raised, 20);
             attach_successor_lineage(target, *source.run_lineage);
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, target); });
         }},
        {"another run taking over the lineage head", "Conflict",
         [](auto& store) {
             const auto source = published_start(store, true);
             auto       target = start_publication_for("run-2", digest('7'), digest('8'), budget(), 20);
             attach_same_generation_lineage(target, *source.run_lineage);
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, target); });
         }},
        {"context epoch that skips a sequence", "Conflict",
         [](auto& store) {
             auto initial                = start_publication();
             initial.context_publication = context_publication(1);
             published(store, initial);
             auto next = javascript_command_publication(initial, javascript_command_entry(1, false), 20);
             next.context_publication =
                 context_publication(3, initial.context_publication->epoch.id());
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", initial.journal_record.id, 1, next); });
         }},
        {"context epoch that carries hook output", "Conflict",
         [](auto& store) {
             auto hook = start_publication_for("run-2", digest('1'), digest('2'), budget(), 10);
             hook.context_publication =
                 context_publication(1, std::nullopt, {hook_output_artifact()}, "run-2");
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, hook); });
         }},
        {"hook transition that skips a state", "Conflict",
         [](auto& store) {
             const auto pending   = pending_hook_outbox_entry();
             const auto succeeded =
                 hook_outbox_entry_with_state(pending, neograph::HookExecutionState::Succeeded);
             auto initial                = start_publication();
             initial.hook_outbox_entries = {pending};
             published(store, initial);
             auto skipped = javascript_command_publication(initial, javascript_command_entry(1, false), 20);
             skipped.hook_outbox_entries = {succeeded};
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", initial.journal_record.id, 1, skipped); });
         }},
        {"fork with its source debit", "Published",
         [](auto& store) {
             const auto source = published_interrupted_source(store);
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", {}, 1, fork_of(source, "run-2")); });
         }},
        {"fork without its source debit", "Conflict",
         [](auto& store) {
             const auto source = published_interrupted_source(store);
             auto       target = fork_of(source, "run-2");
             target.fork_source_lineage.reset();
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, target); });
         }},
        {"fork without a migration proof", "Conflict",
         [](auto& store) {
             const auto source = published_interrupted_source(store);
             auto       target = fork_of(source, "run-2");
             target.migration_plan.reset();
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, target); });
         }},
        {"fork that debits the source's concurrency limit", "Conflict",
         [](auto& store) {
             const auto source = published_interrupted_source(store);
             auto target = start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
             attach_fork_receipt(target);
             target.migration_plan = MigrationPlan::create(MigrationPlanData{
                 digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
             attach_fork_split(target, *source.run_lineage, /*debit_concurrency=*/true);
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, target); });
         }},
        {"fork from a source that is still running", "Conflict",
         [](auto& store) {
             const auto source = published_start(store, true);
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", {}, 1, fork_of(source, "run-2")); });
         }},
        {"replacement at the exact checkpoint", "Published",
         [](auto& store) {
             const auto boundary = publish_replacement_boundary(store);
             const auto lineage  = store.load_run_lineage("owner-a", "run-1");
             const auto predecessor = store.load_generation("owner-a", lineage->lineage_id(), 1);
             auto target = start_publication_for(
                 "run-2", digest('7'), digest('8'),
                 program_replacement_remaining_budget(boundary.publication.run_record, *lineage, 40), 40,
                 json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}}, {"previous_run_id", "run-1"}});
             attach_replacement_successor(target, *lineage, *predecessor,
                                          boundary.publication.run_record, boundary.completed_checkpoint);
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, target); });
         }},
        {"replacement carrying another handoff", "Conflict",
         [](auto& store) {
             const auto boundary = publish_replacement_boundary(store);
             const auto lineage  = store.load_run_lineage("owner-a", "run-1");
             const auto predecessor = store.load_generation("owner-a", lineage->lineage_id(), 1);
             auto target = start_publication_for(
                 "run-2", digest('7'), digest('8'),
                 program_replacement_remaining_budget(boundary.publication.run_record, *lineage, 40), 40,
                 json{{"handoff", json{{"cursor", 8}, {"state", "wrong"}}}, {"previous_run_id", "run-1"}});
             attach_replacement_successor(target, *lineage, *predecessor,
                                          boundary.publication.run_record, boundary.completed_checkpoint);
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, target); });
         }},
        {"replacement from a recorded replay source", "Conflict",
         [](auto& store) {
             const auto boundary = publish_replacement_boundary(store, true);
             const auto lineage  = store.load_run_lineage("owner-a", "run-1");
             const auto predecessor = store.load_generation("owner-a", lineage->lineage_id(), 1);
             auto target = start_publication_for(
                 "run-2", digest('7'), digest('8'),
                 program_replacement_remaining_budget(boundary.publication.run_record, *lineage, 40), 40,
                 json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}}, {"previous_run_id", "run-1"}});
             attach_replacement_successor(target, *lineage, *predecessor,
                                          boundary.publication.run_record, boundary.completed_checkpoint);
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, target); });
         }},
        {"replacement that drops the source's context", "Conflict",
         [](auto& store) {
             const auto source_context = context_publication(1);
             const auto source_hook    = pending_hook_outbox_entry();
             const auto boundary =
                 publish_replacement_boundary(store, false, source_context, {source_hook});
             const auto lineage  = store.load_run_lineage("owner-a", "run-1");
             const auto predecessor = store.load_generation("owner-a", lineage->lineage_id(), 1);
             auto target = start_publication_for(
                 "run-2", digest('7'), digest('8'),
                 program_replacement_remaining_budget(boundary.publication.run_record, *lineage, 40), 40,
                 json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}}, {"previous_run_id", "run-1"}});
             attach_replacement_successor(target, *lineage, *predecessor,
                                          boundary.publication.run_record, boundary.completed_checkpoint);
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, target); });
         }},
        {"fork from a source with an unresolved mandatory hook", "Conflict",
         [](auto& store) {
             auto source_start                = start_publication();
             source_start.hook_outbox_entries = {pending_hook_outbox_entry()};
             attach_initial_lineage(source_start);
             published(store, source_start);
             auto source = interrupted_effect_publication(source_start);
             attach_same_generation_lineage(source, *source_start.run_lineage);
             published(store, source, source_start.journal_record.id);
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", {}, 1, fork_of(source, "run-2")); });
         }},
        {"fork follow-up that repeats its migration proof", "Published",
         [](auto& store) {
             const auto source = published_interrupted_source(store);
             const auto fork   = published(store, fork_of(source, "run-2"));
             auto next = javascript_command_publication(fork, javascript_command_entry(1, false), 40);
             attach_same_generation_lineage(next, *fork.run_lineage);
             next.migration_plan = fork.migration_plan;
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", fork.journal_record.id, 1, next); });
         }},
        {"fork follow-up that carries another migration proof", "Conflict",
         [](auto& store) {
             const auto source = published_interrupted_source(store);
             const auto fork   = published(store, fork_of(source, "run-2"));
             auto next = javascript_command_publication(fork, javascript_command_entry(1, false), 40);
             attach_same_generation_lineage(next, *fork.run_lineage);
             next.migration_plan = MigrationPlan::create(MigrationPlanData{
                 digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {},
                 {MigrationDiagnostic{MigrationDimension::Budget, "budget_unchanged",
                                      "the target keeps the source budget", json::object(),
                                      json::object()}},
                 {}});
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", fork.journal_record.id, 1, next); });
         }},
        {"recorded replay taking the source's whole remainder", "Published",
         [](auto& store) {
             const auto source = published_finished_source(store);
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", {}, 1, recorded_replay_publication(source)); });
         }},
        {"exact retry of a recorded replay", "AlreadyPresent",
         [](auto& store) {
             const auto source = published_finished_source(store);
             const auto replay = published(store, recorded_replay_publication(source));
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, replay); });
         }},
        {"recorded replay naming a stale source lineage head", "Conflict",
         [](auto& store) {
             const auto source = published_finished_source(store);
             auto       replay = recorded_replay_publication(source);
             replay.recorded_replay_source->lineage_head_id = digest('a');
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, replay); });
         }},
        {"recorded replay that debits less than it takes", "Conflict",
         [](auto& store) {
             const auto source = published_finished_source(store);
             auto       replay = recorded_replay_publication(source);
             const auto& debited = *replay.recorded_replay_source_lineage;
             replay.recorded_replay_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
                 debited.owner_scope(), debited.lineage_id(), debited.root_run_id(),
                 debited.active_generation(), debited.active_generation_id(),
                 debited.active_run_record_id(), debited.active_journal_head(),
                 source.run_lineage->remaining_budget(), debited.inflight_reservation(),
                 debited.predecessor_head_id(), debited.created_at_ms(), debited.updated_at_ms(),
                 debited.committed_descendant_budget()});
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, replay); });
         }},
        {"recorded replay of a run that has not finished", "Conflict",
         [](auto& store) {
             const auto source = published_start(store, true);
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", {}, 1, recorded_replay_publication(source)); });
         }},
    };
    return rows;
}
}  // namespace

TEST_P(ProgramTransitionStoreConformance, GoldenVerdictsAreTheSameOnEveryBackend) {
    for (const auto& row : golden_rows()) {
        SCOPED_TRACE(row.name);
        StoreDeployment dep = fresh_deployment();
        const auto      store = dep.blocking_transition_store();
        EXPECT_EQ(row.run(*store), row.expected) << row.name;
    }
}

// Error kinds. A refusal is a Conflict, never an exception; a failed write is a
// runtime_error; and nothing that is thrown leaves a partial publication behind.
TEST_P(ProgramTransitionStoreConformance, ErrorsAreConflictsOrRuntimeErrors) {
    StoreDeployment dep = fresh_deployment();
    const auto      store = dep.blocking_transition_store();
    const auto      start = start_publication();
    dep.arm_fault(WriteStage::Run);
    EXPECT_EQ(verdict_of_call([&] { return store->compare_publish("owner-a", {}, 1, start); }),
              "throws runtime_error");
    dep.disarm_faults();
    EXPECT_FALSE(store->load("owner-a", "run-1"));
    EXPECT_EQ(verdict_of_call([&] { return store->compare_publish("owner-a", {}, 1, start); }),
              "Published");

    auto mismatched = start;
    mismatched.events.front().sequence = 2;
    EXPECT_EQ(verdict_of_call([&] { return store->compare_publish("owner-a", {}, 1, mismatched); }),
              "Conflict");
    EXPECT_EQ(verdict_of_call([&] { return store->compare_publish("owner-a", "not-a-head", 1, start); }),
              "Conflict");
}

namespace {
class CountingTransitionReads : public neograph::program::detail::transition::TransitionReads {
public:
    std::size_t                                               command_log_reads    = 0;
    std::size_t                                               latest_command_reads = 0;
    std::size_t                                               relation_head_reads  = 0;
    std::vector<ProgramJavaScriptCommandJournalEntry>         commands;
    std::vector<ProgramContextPublication>                    contexts;
    std::vector<ProgramChildSynthesisRecord>                  syntheses;
    std::vector<neograph::HookOutboxEntry>                    hooks;

    std::optional<GraphMigrationCapsule> graph_migration_capsule(std::string_view,
                                                                 std::string_view) override {
        return std::nullopt;
    }
    bool effect_id_published(std::string_view, std::string_view) override {
        return false;
    }
    neograph::program::detail::transition::Borrowed<
        std::vector<ProgramJavaScriptCommandJournalEntry>>
    command_log(std::string_view) override {
        ++command_log_reads;
        return neograph::program::detail::transition::Borrowed<
            std::vector<ProgramJavaScriptCommandJournalEntry>>(commands);
    }
    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view) override {
        ++latest_command_reads;
        if (commands.empty()) return std::nullopt;
        return commands.back();
    }
    std::optional<ProgramRunRecord> run_record(std::string_view, Lock) override {
        return std::nullopt;
    }
    std::optional<ProgramRunLineage> lineage_head(std::string_view, Lock) override {
        return std::nullopt;
    }
    std::optional<ProgramRunGeneration> generation(std::string_view, std::uint64_t) override {
        return std::nullopt;
    }
    std::optional<std::string> run_lineage_id(std::string_view) override {
        return std::nullopt;
    }
    neograph::program::detail::transition::Borrowed<std::vector<ProgramContextPublication>>
    context_history(std::string_view) override {
        return neograph::program::detail::transition::Borrowed<
            std::vector<ProgramContextPublication>>(contexts);
    }
    neograph::program::detail::transition::Borrowed<std::vector<ProgramChildSynthesisRecord>>
    synthesis_heads(std::string_view) override {
        return neograph::program::detail::transition::Borrowed<
            std::vector<ProgramChildSynthesisRecord>>(syntheses);
    }
    neograph::program::detail::transition::Borrowed<std::vector<neograph::HookOutboxEntry>>
    hook_heads(std::string_view, const ProgramRunRecord&) override {
        return neograph::program::detail::transition::Borrowed<
            std::vector<neograph::HookOutboxEntry>>(hooks);
    }
    std::optional<ProgramJournalRecord> journal_record(std::string_view, Lock) override {
        return std::nullopt;
    }
    std::optional<ProgramChildRelationHead> relation_head(std::string_view, Lock) override {
        ++relation_head_reads;
        return std::nullopt;
    }
    std::optional<ProgramChildRelation> relation_row(std::string_view, std::string_view, Lock) override {
        return std::nullopt;
    }
};
}  // namespace

namespace {
// The stored state of one parent that still reads as running while its relation head is closed, holding one row that
// was never dispatched.
class ClosedHeadReads final : public CountingTransitionReads {
public:
    std::optional<ProgramRunRecord>         run;
    std::optional<ProgramJournalRecord>     journal;
    std::optional<ProgramChildRelationHead> head;
    std::optional<ProgramChildRelation>     row;

    std::optional<ProgramRunRecord> run_record(std::string_view, Lock) override { return run; }
    std::optional<ProgramJournalRecord> journal_record(std::string_view, Lock) override { return journal; }
    std::optional<ProgramChildRelationHead> relation_head(std::string_view, Lock) override { return head; }
    std::optional<ProgramChildRelation> relation_row(std::string_view, std::string_view, Lock) override {
        return row;
    }
};
}  // namespace

// Moving a row that is still Publishing to Dispatched, as a child's first publication does, is refused as Closed when
// the parent's head is closed, whatever state the parent reads as: the head is the authority for the set of rows.
TEST(ProgramTransitionStoreTest, RelationInsertThatAdvancesAPublishingRowRefusesAClosedHeadAsClosed) {
    namespace transition = neograph::program::detail::transition;
    const auto start     = relation_parent_start();
    ClosedHeadReads reads;
    reads.run     = start.run_record;
    reads.journal = start.journal_record;
    ProgramChildRelationHeadData head;
    head.owner_scope      = "owner-a";
    head.parent_run_id    = "run-1";
    head.epoch            = 2;
    head.count            = 1;
    head.open_count       = 1;
    head.committed_budget = relation_child_reservation();
    head.closed           = true;
    head.closed_by        = start.journal_record.id;
    reads.head            = ProgramChildRelationHead::create(std::move(head));
    reads.row = ProgramChildRelation::create(
        ProgramChildRelationData{"owner-a", "run-1", 0, relation_child("child-1"), 1});

    const auto refused = transition::plan_relation_insert(
        reads, "owner-a", "run-1", 1, relation_child("child-1", ProgramChildState::Dispatched), true);
    EXPECT_EQ(refused.status, ProgramChildRelationStatus::Refused);
    EXPECT_EQ(refused.refusal, ProgramChildRelationRefusal::Closed);
}

TEST(ProgramTransitionStoreTest, ValidIncrementReadsCommandLogOnlyWhenNeeded) {
    namespace transition = neograph::program::detail::transition;

    CountingTransitionReads reads;
    const auto              start = start_publication();
    const auto check_increment    = [&](const ProgramTransitionPublication& old_pub,
                                        const ProgramTransitionPublication& next_pub) {
        const transition::CurrentHead old_head{
            old_pub.run_record, old_pub.journal_record, old_pub.migration_plan, {}};
        return transition::valid_increment(reads, old_head, next_pub, old_pub.journal_record.id,
                                           nullptr, nullptr, nullptr);
    };

    // A publication without commands and without a budget increase does not read the command log.
    const auto child_pub = next_parent_publication(start, 20);
    EXPECT_TRUE(check_increment(start, child_pub));
    EXPECT_EQ(reads.command_log_reads, 0U);
    EXPECT_EQ(reads.latest_command_reads, 0U);

    const auto dispatched_pub =
        next_parent_publication(child_pub, 25);
    EXPECT_TRUE(check_increment(child_pub, dispatched_pub));
    EXPECT_EQ(reads.command_log_reads, 0U);
    EXPECT_EQ(reads.latest_command_reads, 0U);

    const auto terminal_pub =
        terminal_publication(start, ProgramTerminalStatus::Completed, ContinuationState::Completed, 30);
    EXPECT_TRUE(check_increment(start, terminal_pub));
    EXPECT_EQ(reads.command_log_reads, 0U);
    EXPECT_EQ(reads.latest_command_reads, 0U);

    // A publication that carries a command reads latest_command once and command_log zero times.
    const auto pending_entry = javascript_command_entry(1, false, 1);
    const auto pending_pub   = javascript_command_publication(start, pending_entry, 20);
    EXPECT_TRUE(check_increment(start, pending_pub));
    EXPECT_EQ(reads.latest_command_reads, 1U);
    EXPECT_EQ(reads.command_log_reads, 0U);

    reads.commands.push_back(pending_entry);

    // A publication without commands that raises the remaining budget reads latest_command
    // and is rejected because no command completed to settle an in-flight reservation.
    auto raised_budget = start.journal_record.remaining_budget;
    ++raised_budget.wall_time_ms;
    auto raised_journal = ProgramJournalRecord::create({pending_pub.journal_record.id,
                                                        "run-1",
                                                        digest('1'),
                                                        digest('2'),
                                                        pending_pub.journal_record.sequence + 1,
                                                        {"root", ContinuationState::Running, 1},
                                                        raised_budget,
                                                        {},
                                                        std::nullopt,
                                                        25});
    auto raised_data             = copy_run_record_data(pending_pub.run_record);
    raised_data.remaining_budget = raised_budget;
    raised_data.journal_head     = raised_journal.id;
    raised_data.updated_at_ms    = 25;
    const ProgramTransitionPublication raised_pub{
        ProgramRunRecord::create(std::move(raised_data)), std::move(raised_journal), {}, {}};
    EXPECT_FALSE(check_increment(pending_pub, raised_pub));
    EXPECT_EQ(reads.latest_command_reads, 2U);
    EXPECT_EQ(reads.command_log_reads, 0U);

    // Reject cases on the command log and child transitions remain rejected.
    const auto conflicting_payload_entry = ProgramJavaScriptCommandJournalEntry(
        ProgramJavaScriptCommandJournalEntryData{
            2, digest('2'), 1,
            JavaScriptCommand::call_core("journal:store", "main", json{{"input", 2}}),
            digest('8'), json{{"status", "completed"}}});
    const auto conflicting_payload_pub =
        javascript_command_publication(pending_pub, conflicting_payload_entry, 30);
    EXPECT_FALSE(check_increment(pending_pub, conflicting_payload_pub));

    const auto new_ordinal_while_pending_pub =
        javascript_command_publication(pending_pub, javascript_command_entry(2, false, 2), 30);
    EXPECT_FALSE(check_increment(pending_pub, new_ordinal_while_pending_pub));

    const auto sequence_gap_pub =
        javascript_command_publication(pending_pub, javascript_command_entry(3, true, 1), 30);
    EXPECT_FALSE(check_increment(pending_pub, sequence_gap_pub));

    const auto completed_entry = javascript_command_entry(2, true, 1);
    const auto completed_pub   = javascript_command_publication(pending_pub, completed_entry, 30);
    EXPECT_TRUE(check_increment(pending_pub, completed_pub));
    reads.commands.push_back(completed_entry);

    const auto second_completion_pub =
        javascript_command_publication(completed_pub, javascript_command_entry(3, true, 1), 40);
    EXPECT_FALSE(check_increment(completed_pub, second_completion_pub));

    const auto stale_ordinal_pub =
        javascript_command_publication(completed_pub, javascript_command_entry(3, false, 1), 40);
    EXPECT_FALSE(check_increment(completed_pub, stale_ordinal_pub));
    EXPECT_EQ(reads.command_log_reads, 0U);

    // Reservation settlement (with command completion) and interrupted CallCore reservation
    // release (without commands, raising remaining_budget) both validate from latest_command.
    auto available                   = budget();
    available.wall_time_ms           = 800;
    available.max_program_operations = 0;
    RunBudget reservation;
    reservation.wall_time_ms = 200;
    const auto reserved_pending_entry = javascript_command_entry(3, false, 2);
    const auto reserved_pending_pub   = javascript_command_publication(
        completed_pub, reserved_pending_entry, 45, available, reservation);
    EXPECT_TRUE(check_increment(completed_pub, reserved_pending_pub));
    reads.commands.push_back(reserved_pending_entry);

    auto call_core_checkpoint = checkpoint();
    {
        std::string identity = "run-1";
        identity.push_back('\0');
        identity.append("root.javascript.2");
        identity.push_back('\0');
        identity.append(digest('4'));
        call_core_checkpoint.core_thread_id =
            detail::sha256_identity("program-core-thread/v1", identity);
    }
    call_core_checkpoint.checkpoint_id = "checkpoint-2";
    auto settled                       = available;
    settled.wall_time_ms               = 950;
    const ProgramUsage usage{50, 0, 0, 0, 0, 0};
    auto               release_journal = ProgramJournalRecord::create(
        {reserved_pending_pub.journal_record.id,
         "run-1",
         digest('1'),
         digest('2'),
         reserved_pending_pub.journal_record.sequence + 1,
         {"root", ContinuationState::Interrupted, 1},
         settled,
         {},
         call_core_checkpoint,
         50});
    ProgramPendingInputData pending_data;
    pending_data.operation_id         = "root.javascript.2";
    pending_data.call_id              = "call-1";
    pending_data.kind                 = ProgramPendingInputKind::Input;
    pending_data.result_schema        = json::object();
    pending_data.payload              = json::object();
    pending_data.core_node            = "main";
    pending_data.core_interrupt_value = json::object();
    auto              pending_input   = ProgramPendingInput(std::move(pending_data));
    ProgramResultData result_data;
    result_data.status             = ProgramTerminalStatus::Interrupted;
    result_data.run_id             = "run-1";
    result_data.program_version_id = digest('1');
    result_data.bundle_id          = digest('2');
    result_data.attempt            = 1;
    result_data.usage              = usage;
    result_data.remaining_budget   = settled;
    result_data.checkpoint         = call_core_checkpoint;
    result_data.interrupt =
        ProgramInterrupt{"main", json::object(), pending_input, std::nullopt};
    auto release_data             = copy_run_record_data(reserved_pending_pub.run_record);
    release_data.continuation     = release_journal.continuation;
    release_data.remaining_budget = settled;
    release_data.exact_checkpoint = call_core_checkpoint;
    release_data.pending_input    = pending_input;
    release_data.terminal_result  = ProgramResult::create(std::move(result_data));
    release_data.journal_head     = release_journal.id;
    release_data.event_sequence   = reserved_pending_pub.run_record.event_sequence() + 2;
    release_data.updated_at_ms    = 50;
    const ProgramTransitionPublication release_pub{
        ProgramRunRecord::create(std::move(release_data)),
        std::move(release_journal),
        {event(reserved_pending_pub.run_record.event_sequence() + 1,
               ProgramEventKind::CheckpointPublished,
               ProgramCheckpointEvent{call_core_checkpoint}, 50),
         event(reserved_pending_pub.run_record.event_sequence() + 2, ProgramEventKind::Terminal,
               ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 50)},
        {}};
    const auto reads_before_release = reads.latest_command_reads;
    EXPECT_TRUE(check_increment(reserved_pending_pub, release_pub));
    EXPECT_EQ(reads.latest_command_reads, reads_before_release + 1U);
    EXPECT_EQ(reads.command_log_reads, 0U);

    const auto settled_command_entry = ProgramJavaScriptCommandJournalEntry(
        ProgramJavaScriptCommandJournalEntryData{
            4, digest('2'), 2,
            JavaScriptCommand::call_core("journal:store", "main", json{{"input", 1}}),
            digest('8'),
            json{{"status", "completed"},
                 {"usage", json{{"wall_time_ms", 50U},
                                {"model_tokens", 0U},
                                {"monetary_microunits", 0U},
                                {"program_operations", 1U},
                                {"core_steps", 0U},
                                {"peak_concurrency", 0U}}}}});
    auto over_refund         = settled;
    over_refund.wall_time_ms = 951;
    EXPECT_FALSE(check_increment(
        reserved_pending_pub,
        javascript_command_publication(reserved_pending_pub, settled_command_entry, 50,
                                       over_refund, RunBudget{})));
    const auto reads_before_settle = reads.latest_command_reads;
    EXPECT_TRUE(check_increment(
        reserved_pending_pub,
        javascript_command_publication(reserved_pending_pub, settled_command_entry, 50, settled,
                                       RunBudget{})));
    EXPECT_EQ(reads.latest_command_reads, reads_before_settle + 1U);
    EXPECT_EQ(reads.command_log_reads, 0U);
}

TEST(ProgramTransitionStoreTest, ValidCommandHistoryAppendAfterEquivalence) {
    namespace transition = neograph::program::detail::transition;

    const auto start = start_publication();
    const auto& run  = start.run_record;

    const auto expect_same = [&](
                                 const std::vector<ProgramJavaScriptCommandJournalEntry>& log,
                                 const std::vector<ProgramJavaScriptCommandJournalEntry>& appended,
                                 bool expected) {
        const auto last =
            log.empty() ? std::nullopt
                        : std::optional<ProgramJavaScriptCommandJournalEntry>(log.back());
        const bool full = transition::valid_command_history_append(run, log, appended);
        const bool tail = transition::valid_command_history_append_after(run, last, appended);
        EXPECT_EQ(full, expected);
        EXPECT_EQ(tail, full);
    };

    const auto append_accepted =
        [&](std::vector<ProgramJavaScriptCommandJournalEntry>        log,
            const std::vector<ProgramJavaScriptCommandJournalEntry>& appended) {
            const auto last =
                log.empty() ? std::nullopt
                            : std::optional<ProgramJavaScriptCommandJournalEntry>(log.back());
            EXPECT_TRUE(transition::valid_command_history_append(run, log, appended));
            EXPECT_TRUE(transition::valid_command_history_append_after(run, last, appended));
            log.insert(log.end(), appended.begin(), appended.end());
            return log;
        };

    const auto join_cmd = JavaScriptCommand::join(
        "journal:join", "all",
        {JavaScriptCommand::call_core("journal:m0", "main", json{{"input", 1}}),
         JavaScriptCommand::call_core("journal:m1", "main", json{{"input", 2}})});
    const auto await_cmd = JavaScriptCommand::await(
        "journal:await",
        JavaScriptCommand::call_core("journal:inner", "main", json{{"input", 1}}), 500);

    // 1. Empty log.
    const std::vector<ProgramJavaScriptCommandJournalEntry> empty_log;
    expect_same(empty_log, {}, true);
    expect_same(empty_log, {javascript_command_entry(1, false, 1)}, true);
    expect_same(empty_log, {javascript_command_entry(1, true, 1)}, false);
    expect_same(empty_log, {javascript_command_entry(1, false, 2)}, false);
    expect_same(empty_log, {javascript_command_entry(2, false, 1)}, false);

    // 2. Pending last entry, and 3. Completed last entry (built only via accepted appends).
    const auto pending_log   = append_accepted(empty_log, {javascript_command_entry(1, false, 1)});
    const auto completed_log = append_accepted(pending_log, {javascript_command_entry(2, true, 1)});
    const auto two_ordinals_pending_log =
        append_accepted(completed_log, {javascript_command_entry(3, false, 2)});
    const auto two_ordinals_completed_log =
        append_accepted(two_ordinals_pending_log, {javascript_command_entry(4, true, 2)});
    const auto three_ordinals_pending_log =
        append_accepted(two_ordinals_completed_log, {javascript_command_entry(5, false, 3)});

    // 4. New ordinal = highest + 1.
    expect_same(completed_log, {javascript_command_entry(3, false, 2)}, true);
    expect_same(two_ordinals_completed_log, {javascript_command_entry(5, false, 3)}, true);
    expect_same(three_ordinals_pending_log, {javascript_command_entry(6, true, 3)}, true);
    expect_same(pending_log, {javascript_command_entry(2, false, 2)}, false);
    expect_same(three_ordinals_pending_log, {javascript_command_entry(6, false, 4)}, false);

    // 5. New ordinal skipping one.
    expect_same(empty_log, {javascript_command_entry(1, false, 2)}, false);
    expect_same(completed_log, {javascript_command_entry(3, false, 3)}, false);
    expect_same(two_ordinals_completed_log, {javascript_command_entry(5, false, 4)}, false);

    // 6. Repeated old ordinal whose coordinate is completed.
    expect_same(completed_log, {javascript_command_entry(3, false, 1)}, false);
    expect_same(completed_log, {javascript_command_entry(3, true, 1)}, false);
    expect_same(two_ordinals_pending_log, {javascript_command_entry(4, false, 1)}, false);
    expect_same(two_ordinals_pending_log, {javascript_command_entry(4, true, 1)}, false);
    expect_same(two_ordinals_completed_log, {javascript_command_entry(5, false, 1)}, false);
    expect_same(two_ordinals_completed_log, {javascript_command_entry(5, true, 1)}, false);
    expect_same(two_ordinals_completed_log, {javascript_command_entry(5, false, 2)}, false);
    expect_same(three_ordinals_pending_log, {javascript_command_entry(6, true, 1)}, false);
    expect_same(three_ordinals_pending_log, {javascript_command_entry(6, true, 2)}, false);

    // 7. Settled members on a pending join.
    const ProgramJavaScriptCommandJournalEntry join_pending(
        ProgramJavaScriptCommandJournalEntryData{3, digest('2'), 2, join_cmd, digest('8'),
                                                 std::nullopt});
    const ProgramJavaScriptCommandJournalEntry join_settled_initial(
        ProgramJavaScriptCommandJournalEntryData{
            3, digest('2'), 2, join_cmd, digest('8'), std::nullopt,
            json{{"root.javascript.2/member/0", json{{"status", "completed"}}}}});
    expect_same(completed_log, {join_settled_initial}, false);
    const auto join_pending_log = append_accepted(completed_log, {join_pending});
    const ProgramJavaScriptCommandJournalEntry join_settled(
        ProgramJavaScriptCommandJournalEntryData{
            4, digest('2'), 2, join_cmd, digest('8'), std::nullopt,
            json{{"root.javascript.2/member/0", json{{"status", "completed"}}}}});
    expect_same(join_pending_log, {join_settled}, true);
    const auto join_settled_log = append_accepted(join_pending_log, {join_settled});
    const ProgramJavaScriptCommandJournalEntry join_completed(
        ProgramJavaScriptCommandJournalEntryData{
            5, digest('2'), 2, join_cmd, digest('8'), json{{"status", "completed"}}});
    expect_same(join_settled_log, {join_completed}, true);

    // 8. An await start.
    const ProgramJavaScriptCommandJournalEntry await_pending(
        ProgramJavaScriptCommandJournalEntryData{3, digest('2'), 2, await_cmd, digest('8'),
                                                 std::nullopt});
    const ProgramJavaScriptCommandJournalEntry await_start_initial(
        ProgramJavaScriptCommandJournalEntryData{
            3, digest('2'), 2, await_cmd, digest('8'), std::nullopt, std::nullopt,
            json{{"root.javascript.2/await", 1000}}});
    expect_same(completed_log, {await_start_initial}, false);
    const auto await_pending_log = append_accepted(completed_log, {await_pending});
    const ProgramJavaScriptCommandJournalEntry await_started(
        ProgramJavaScriptCommandJournalEntryData{
            4, digest('2'), 2, await_cmd, digest('8'), std::nullopt, std::nullopt,
            json{{"root.javascript.2/await", 1000}}});
    expect_same(await_pending_log, {await_started}, true);
    const auto await_started_log = append_accepted(await_pending_log, {await_started});
    const ProgramJavaScriptCommandJournalEntry await_completed(
        ProgramJavaScriptCommandJournalEntryData{
            5, digest('2'), 2, await_cmd, digest('8'), json{{"status", "completed"}}});
    expect_same(await_started_log, {await_completed}, true);
    const ProgramJavaScriptCommandJournalEntry await_ord1_pending(
        ProgramJavaScriptCommandJournalEntryData{1, digest('2'), 1, await_cmd, digest('8'),
                                                 std::nullopt});
    const ProgramJavaScriptCommandJournalEntry await_ord1_started(
        ProgramJavaScriptCommandJournalEntryData{
            2, digest('2'), 1, await_cmd, digest('8'), std::nullopt, std::nullopt,
            json{{"root.javascript.1/await", 1000}}});
    const ProgramJavaScriptCommandJournalEntry await_ord1_completed(
        ProgramJavaScriptCommandJournalEntryData{
            3, digest('2'), 1, await_cmd, digest('8'), json{{"status", "completed"}}});
    const auto await_ord1_pending_log = append_accepted(empty_log, {await_ord1_pending});
    const auto await_ord1_started_log =
        append_accepted(await_ord1_pending_log, {await_ord1_started});
    expect_same(await_ord1_started_log, {await_ord1_completed}, true);

    // 9. A second completion.
    expect_same(completed_log, {javascript_command_entry(3, true, 1)}, false);
    expect_same(two_ordinals_completed_log, {javascript_command_entry(5, true, 2)}, false);

    // 10. A conflicting payload for the same ordinal.
    const ProgramJavaScriptCommandJournalEntry conflicting_payload(
        ProgramJavaScriptCommandJournalEntryData{
            2, digest('2'), 1,
            JavaScriptCommand::call_core("journal:store", "main", json{{"input", 99}}),
            digest('8'), json{{"status", "completed"}}});
    expect_same(pending_log, {conflicting_payload}, false);

    // 11. A sequence gap in the new entries.
    expect_same(empty_log, {javascript_command_entry(2, false, 1)}, false);
    expect_same(pending_log, {javascript_command_entry(3, true, 1)}, false);
    expect_same(completed_log,
                {javascript_command_entry(3, false, 2), javascript_command_entry(5, true, 2)},
                false);

    // 12. A wrong bundle id.
    const ProgramJavaScriptCommandJournalEntry wrong_bundle_initial(
        ProgramJavaScriptCommandJournalEntryData{
            1, digest('9'), 1,
            JavaScriptCommand::call_core("journal:store", "main", json{{"input", 1}}),
            digest('8'), std::nullopt});
    const ProgramJavaScriptCommandJournalEntry wrong_bundle_complete(
        ProgramJavaScriptCommandJournalEntryData{
            2, digest('9'), 1,
            JavaScriptCommand::call_core("journal:store", "main", json{{"input", 1}}),
            digest('8'), json{{"status", "completed"}}});
    expect_same(empty_log, {wrong_bundle_initial}, false);
    expect_same(pending_log, {wrong_bundle_complete}, false);

    // 13. Two (and three) new entries in one publication.
    expect_same(empty_log,
                {javascript_command_entry(1, false, 1), javascript_command_entry(2, true, 1)},
                true);
    expect_same(pending_log,
                {javascript_command_entry(2, true, 1), javascript_command_entry(3, false, 2)},
                true);
    expect_same(completed_log,
                {javascript_command_entry(3, false, 2), javascript_command_entry(4, true, 2)},
                true);
    expect_same(completed_log, {join_pending, join_settled, join_completed}, true);
    expect_same(completed_log, {await_pending, await_started, await_completed}, true);
    expect_same(empty_log,
                {javascript_command_entry(1, false, 1), javascript_command_entry(2, true, 1),
                 javascript_command_entry(3, true, 1)},
                false);
    expect_same(completed_log,
                {javascript_command_entry(3, false, 2), javascript_command_entry(4, false, 3)},
                false);
    expect_same(completed_log,
                {javascript_command_entry(3, false, 2), javascript_command_entry(4, true, 1)},
                false);

    // Call-counting TransitionReads verification on a publication with commands, plus
    // disagreement / nullopt checks on latest_command and valid_command_reservation_transition.
    EXPECT_FALSE(transition::valid_command_history_append_after(
        run, std::nullopt, {javascript_command_entry(3, false, 2)}));
    EXPECT_FALSE(transition::valid_command_history_append_after(
        run, pending_log.front(), {javascript_command_entry(3, false, 2)}));
    const auto ordinary_child_pub = next_parent_publication(start);
    EXPECT_TRUE(transition::valid_command_reservation_transition(
        start.run_record, start.journal_record, ordinary_child_pub.journal_record, std::nullopt,
        ordinary_child_pub, nullptr, nullptr, nullptr));

    CountingTransitionReads reads;
    reads.commands = completed_log;
    const auto second_Completed_pub = javascript_command_publication(
        javascript_command_publication(start, pending_log.front(), 20), completed_log.back(), 30);
    const auto third_pending_pub = javascript_command_publication(
        second_Completed_pub, javascript_command_entry(3, false, 2), 40);
    const transition::CurrentHead head{second_Completed_pub.run_record,
                                       second_Completed_pub.journal_record,
                                       second_Completed_pub.migration_plan,
                                       {}};
    EXPECT_TRUE(transition::valid_increment(reads, head, third_pending_pub,
                                            second_Completed_pub.journal_record.id, nullptr,
                                            nullptr, nullptr));
    EXPECT_EQ(reads.latest_command_reads, 1U);
    EXPECT_EQ(reads.command_log_reads, 0U);
}

TEST_P(ProgramTransitionStoreConformance,
       RunRecordCachePreservesReadsPublicationsTamperDetectionZeroCapacityAndEviction) {
    if (!deployment().durable()) GTEST_SKIP() << NOT_DURABLE;

    const auto expect_same_record = [](const ProgramRunRecord& actual,
                                       const ProgramRunRecord& expected) {
        EXPECT_EQ(actual.id(), expected.id());
        EXPECT_EQ(actual.serialize_canonical(), expected.serialize_canonical());
    };
    const auto expect_loaded_record = [&](const std::optional<ProgramRunRecord>& actual,
                                          const ProgramRunRecord&                expected) {
        ASSERT_TRUE(actual.has_value());
        expect_same_record(*actual, expected);
    };

    auto verify_with_capacity = [&](std::size_t capacity) {
        // The run record cache alone: a store that keeps decoded frames also keeps a run's head records with them,
        // bounded by its kept budget (SqliteV3HeadContent.TwoHeadReadsShareTheKeptRunRecordAndNoneWithoutAKeptBudget),
        // so the store this test reads through keeps none.
        auto store =
            deployment().blocking_transition_store_with_run_record_cache_capacity(capacity, std::int64_t{0});
        const std::string owner    = "owner-a";
        const std::string prefix   = "cap-" + std::to_string(capacity) + "-";
        const std::string run_1_id = prefix + "run-1";

        // (a) Reading the same unchanged run twice returns equal records across all head readers.
        const auto start_1 =
            start_publication_for(run_1_id, digest('1'), digest('2'), budget(), 10);
        ASSERT_EQ(store->compare_publish(owner, {}, 1, start_1),
                  ProgramTransitionPublishResult::Published);
        const auto first_read  = store->load(owner, run_1_id);
        const auto second_read = store->load(owner, run_1_id);
        expect_loaded_record(first_read, start_1.run_record);
        expect_loaded_record(second_read, *first_read);
        // A read returns what the stored bytes parse to. A published record that has no runtime-only state is
        // exactly that, so the store keeps it for the next read; the second read of unchanged bytes reuses the
        // first parse. A record that carries state its bytes do not is never kept (checked below).
        if (capacity > 0) {
            EXPECT_EQ(&first_read->id(), &second_read->id());
        } else {
            EXPECT_NE(&first_read->id(), &second_read->id());
        }

        const auto run_head_1 = store->load_run_publication_head(owner, run_1_id);
        const auto run_head_2 = store->load_run_publication_head(owner, run_1_id);
        ASSERT_TRUE(run_head_1.has_value());
        ASSERT_TRUE(run_head_2.has_value());
        expect_same_record(run_head_1->run_record, start_1.run_record);
        expect_same_record(run_head_2->run_record, run_head_1->run_record);
        if (capacity > 0) {
            EXPECT_EQ(&run_head_1->run_record.id(), &run_head_2->run_record.id());
        } else {
            EXPECT_NE(&run_head_1->run_record.id(), &run_head_2->run_record.id());
        }

        const auto cmd_head_1 = store->load_command_publication_head(owner, run_1_id);
        const auto cmd_head_2 = store->load_command_publication_head(owner, run_1_id);
        ASSERT_TRUE(cmd_head_1.has_value());
        ASSERT_TRUE(cmd_head_2.has_value());
        expect_same_record(cmd_head_1->run_record, start_1.run_record);
        expect_same_record(cmd_head_2->run_record, cmd_head_1->run_record);
        if (capacity > 0) {
            EXPECT_EQ(&cmd_head_1->run_record.id(), &cmd_head_2->run_record.id());
        } else {
            EXPECT_NE(&cmd_head_1->run_record.id(), &cmd_head_2->run_record.id());
        }

        // (b) After a publication (both on the same store instance and from a second writer),
        // the next read returns the new record.
        const auto progressed_1 =
            javascript_command_publication(start_1, javascript_command_entry(1, false), 20);
        ASSERT_EQ(store->compare_publish(owner, start_1.journal_record.id, 1, progressed_1),
                  ProgramTransitionPublishResult::Published);
        expect_loaded_record(store->load(owner, run_1_id), progressed_1.run_record);
        const auto progressed_run_head = store->load_run_publication_head(owner, run_1_id);
        ASSERT_TRUE(progressed_run_head.has_value());
        expect_same_record(progressed_run_head->run_record, progressed_1.run_record);
        const auto progressed_cmd_head = store->load_command_publication_head(owner, run_1_id);
        ASSERT_TRUE(progressed_cmd_head.has_value());
        expect_same_record(progressed_cmd_head->run_record, progressed_1.run_record);

        auto peer = deployment().blocking_transition_store();
        const auto completed_1 =
            javascript_command_publication(progressed_1, javascript_command_entry(2, true), 30);
        ASSERT_EQ(peer->compare_publish(owner, progressed_1.journal_record.id, 1, completed_1),
                  ProgramTransitionPublishResult::Published);
        expect_loaded_record(store->load(owner, run_1_id), completed_1.run_record);
        const auto completed_run_head = store->load_run_publication_head(owner, run_1_id);
        ASSERT_TRUE(completed_run_head.has_value());
        expect_same_record(completed_run_head->run_record, completed_1.run_record);

        // (e) Eviction keeps reads correct when more runs than the capacity are read in turn.
        std::vector<ProgramTransitionPublication> runs;
        for (int index = 2; index <= 6; ++index) {
            auto pub = start_publication_for(
                prefix + "run-" + std::to_string(index), digest('1'), digest('2'), budget(),
                20 + index);
            ASSERT_EQ(store->compare_publish(owner, {}, 1, pub),
                      ProgramTransitionPublishResult::Published);
            runs.push_back(std::move(pub));
        }
        const auto run_2_id = runs[0].run_record.run_id();
        const auto run_3_id = runs[1].run_record.run_id();
        const auto run_4_id = runs[2].run_record.run_id();
        if (capacity == 2) {
            const auto cached_2 = store->load(owner, run_2_id);
            const auto cached_3 = store->load(owner, run_3_id);
            const auto touch_2  = store->load(owner, run_2_id);
            ASSERT_TRUE(cached_2 && cached_3 && touch_2);
            EXPECT_EQ(&cached_2->id(), &touch_2->id());
            // Loading run-4 evicts LRU (run-3) while keeping MRU (run-2).
            expect_loaded_record(store->load(owner, run_4_id), runs[2].run_record);
            const auto after_2 = store->load(owner, run_2_id);
            const auto after_3 = store->load(owner, run_3_id);
            ASSERT_TRUE(after_2 && after_3);
            EXPECT_EQ(&after_2->id(), &cached_2->id());
            EXPECT_NE(&after_3->id(), &cached_3->id());
        }
        for (int pass = 0; pass < 3; ++pass) {
            expect_loaded_record(store->load(owner, run_1_id), completed_1.run_record);
            for (const auto& pub : runs) {
                expect_loaded_record(store->load(owner, pub.run_record.run_id()), pub.run_record);
                const auto head = store->load_run_publication_head(owner, pub.run_record.run_id());
                ASSERT_TRUE(head.has_value());
                expect_same_record(head->run_record, pub.run_record);
            }
        }

        // (c) Changing the stored bytes outside the store while the old value is cached still
        // fails closed on the next read.
        expect_loaded_record(store->load(owner, run_2_id), runs[0].run_record);
        deployment().replace_run_record_bytes(owner, run_3_id, run_2_id);
        EXPECT_THROW((void)store->load(owner, run_2_id), std::invalid_argument);
        EXPECT_THROW((void)store->load_run_publication_head(owner, run_2_id),
                     std::invalid_argument);
        EXPECT_THROW((void)store->load_command_publication_head(owner, run_2_id),
                     std::invalid_argument);

        expect_loaded_record(store->load(owner, run_3_id), runs[1].run_record);
        deployment().corrupt_run_record(owner, run_3_id);
        EXPECT_THROW((void)store->load(owner, run_3_id), std::exception);
        EXPECT_THROW((void)store->load_run_publication_head(owner, run_3_id), std::exception);
        EXPECT_THROW((void)store->load_command_publication_head(owner, run_3_id), std::exception);
        const auto next_3 =
            javascript_command_publication(runs[1], javascript_command_entry(1, false), 40);
        EXPECT_THROW((void)store->compare_publish(owner, runs[1].journal_record.id, 1, next_3),
                     std::exception);
    };

    // (d) Capacity 0 disables caching and behaves identically; small capacity (2) exercises LRU
    // eviction across 6 runs.
    verify_with_capacity(0);
    verify_with_capacity(2);
}

TEST_P(ProgramTransitionStoreConformance,
       TakeoverIncrementsFenceOnceAndRefusesStaleFenceAndSecondTakeover) {
    auto       store = deployment().blocking_transition_store();
    const auto start = start_publication();
    ASSERT_EQ(store->compare_publish("owner-a", {}, 2, start),
              ProgramTransitionPublishResult::Conflict);
    ASSERT_EQ(store->compare_publish("owner-a", {}, 1, start),
              ProgramTransitionPublishResult::Published);

    const auto stale_progress =
        javascript_command_publication(start, javascript_command_entry(1, false), 20);
    EXPECT_EQ(store->compare_publish("owner-a", start.journal_record.id, 2, stale_progress),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store->compare_publish("owner-a", start.journal_record.id, 0, stale_progress),
              ProgramTransitionPublishResult::Conflict);

    // Takeover with wrong expected_fence or wrong journal head is refused.
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "run-1", start.journal_record.id, 2),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "run-1", digest('9'), 1),
              ProgramTransitionPublishResult::Conflict);

    // First takeover with expected_fence = 1 succeeds and increments fence to 2.
    ASSERT_EQ(store->compare_publish_takeover("owner-a", "run-1", start.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);

    const auto taken_run = store->load("owner-a", "run-1");
    ASSERT_TRUE(taken_run.has_value());
    EXPECT_EQ(taken_run->continuation().state, ContinuationState::Running);
    EXPECT_EQ(taken_run->continuation().attempt, 1U);
    EXPECT_EQ(taken_run->continuation().fence, 2U);

    const auto taken_journal = store->latest("owner-a", "run-1");
    ASSERT_TRUE(taken_journal.has_value());
    EXPECT_EQ(taken_journal->sequence, 2U);
    EXPECT_EQ(taken_journal->previous_id, start.journal_record.id);
    EXPECT_EQ(taken_journal->continuation.state, ContinuationState::Running);
    EXPECT_EQ(taken_journal->continuation.attempt, 1U);
    EXPECT_EQ(taken_journal->continuation.fence, 2U);
    EXPECT_EQ(taken_run->journal_head(), taken_journal->id);

    // A second takeover with the old fence (or old journal head) is refused; the fence is below the stored one.
    const auto below = deployment().verdict_below_stored_fence();
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "run-1", start.journal_record.id, 1), below);
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "run-1", taken_journal->id, 1), below);

    // A publication from the stale writer (carrying fence 1, even against the new journal head)
    // is refused.
    ProgramTransitionPublication taken_base{*taken_run, *taken_journal, {}, {}};
    const auto                   progressed_fence_2 =
        javascript_command_publication(taken_base, javascript_command_entry(1, false), 20);
    EXPECT_EQ(store->compare_publish("owner-a", start.journal_record.id, 1, stale_progress), below);
    // The publication carries fence 2 but names fence 1: the writer's own fences disagree, which is a refusal of the
    // request, not a writer below the stored fence.
    EXPECT_EQ(store->compare_publish("owner-a", taken_journal->id, 1, progressed_fence_2),
              ProgramTransitionPublishResult::Conflict);

    // A stale writer that reloaded the new journal head but still writes its own fence 1 is refused, whether it names
    // its own fence or the stored one. (Fence 1 is also written in the older schema, so this case alone does not
    // isolate the fence comparison; the second takeover below does.)
    auto stale_run_data                 = copy_run_record_data(*taken_run);
    stale_run_data.continuation.fence   = 1;
    const ProgramTransitionPublication stale_base{
        ProgramRunRecord::create(std::move(stale_run_data)), *taken_journal, {}, {}};
    const auto stale_on_new_head =
        javascript_command_publication(stale_base, javascript_command_entry(1, false), 20);
    ASSERT_EQ(stale_on_new_head.journal_record.previous_id, taken_journal->id);
    ASSERT_EQ(stale_on_new_head.journal_record.continuation.fence, 1U);
    EXPECT_EQ(store->compare_publish("owner-a", taken_journal->id, 1, stale_on_new_head), below);
    EXPECT_EQ(store->compare_publish("owner-a", taken_journal->id, 2, stale_on_new_head),
              ProgramTransitionPublishResult::Conflict);
    const auto still_taken = store->load("owner-a", "run-1");
    ASSERT_TRUE(still_taken.has_value());
    EXPECT_EQ(still_taken->journal_head(), taken_journal->id);
    EXPECT_EQ(still_taken->continuation().fence, 2U);

    // The new owner (fence 2) can publish.
    ASSERT_EQ(store->compare_publish("owner-a", taken_journal->id, 2, progressed_fence_2),
              ProgramTransitionPublishResult::Published);

    // A second takeover moves the fence to 3. A writer that still holds fence 2 writes the same schema as the new
    // owner, so only the stored fence tells them apart: it is refused on the new head, whichever fence it names, and
    // the same publication carrying fence 3 is accepted.
    ASSERT_EQ(store->compare_publish_takeover("owner-a", "run-1", progressed_fence_2.journal_record.id, 2),
              ProgramTransitionPublishResult::Published);
    const auto second_run     = store->load("owner-a", "run-1");
    const auto second_journal = store->latest("owner-a", "run-1");
    ASSERT_TRUE(second_run.has_value());
    ASSERT_TRUE(second_journal.has_value());
    ASSERT_EQ(second_run->continuation().fence, 3U);
    auto fence_2_data               = copy_run_record_data(*second_run);
    fence_2_data.continuation.fence = 2;
    const ProgramTransitionPublication fence_2_base{
        ProgramRunRecord::create(std::move(fence_2_data)), *second_journal, {}, {}};
    const auto fence_2_on_new_head =
        javascript_command_publication(fence_2_base, javascript_command_entry(2, true), 30);
    ASSERT_EQ(fence_2_on_new_head.journal_record.previous_id, second_journal->id);
    ASSERT_EQ(fence_2_on_new_head.journal_record.continuation.fence, 2U);
    EXPECT_EQ(store->compare_publish("owner-a", second_journal->id, 2, fence_2_on_new_head), below);
    EXPECT_EQ(store->compare_publish("owner-a", second_journal->id, 3, fence_2_on_new_head),
              ProgramTransitionPublishResult::Conflict);
    const ProgramTransitionPublication fence_3_base{*second_run, *second_journal, {}, {}};
    const auto fence_3_on_new_head =
        javascript_command_publication(fence_3_base, javascript_command_entry(2, true), 30);
    EXPECT_EQ(store->compare_publish("owner-a", second_journal->id, 3, fence_3_on_new_head),
              ProgramTransitionPublishResult::Published);
}

TEST_P(ProgramTransitionStoreConformance, AnOrdinaryPublicationCannotRaiseTheFence) {
    auto store = deployment().blocking_transition_store();
    const auto start = start_publication();
    ASSERT_EQ(store->compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store->compare_publish_takeover("owner-a", "run-1", start.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    const auto run     = store->load("owner-a", "run-1");
    const auto journal = store->latest("owner-a", "run-1");
    ASSERT_TRUE(run.has_value());
    ASSERT_TRUE(journal.has_value());
    ASSERT_EQ(run->continuation().fence, 2U);

    // A takeover written as an ordinary publication: the stored fence raised by one in both records, and that raised
    // fence named as the writer's own. Both fences are equal and the step is the one a takeover makes, so only the
    // comparison with the stored fence refuses it: the fence moves through compare_publish_takeover alone.
    auto raised_data               = copy_run_record_data(*run);
    raised_data.continuation.fence = 3;
    const ProgramTransitionPublication raised_base{ProgramRunRecord::create(std::move(raised_data)), *journal, {}, {}};
    const auto raised = javascript_command_publication(raised_base, javascript_command_entry(1, false), 20);
    ASSERT_EQ(raised.run_record.continuation().fence, 3U);
    ASSERT_EQ(raised.journal_record.continuation.fence, 3U);
    ASSERT_EQ(raised.journal_record.previous_id, journal->id);
    EXPECT_EQ(store->compare_publish("owner-a", journal->id, 3, raised), ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store->compare_publish("owner-a", journal->id, 2, raised), ProgramTransitionPublishResult::Conflict);
    const auto unchanged = store->load("owner-a", "run-1");
    ASSERT_TRUE(unchanged.has_value());
    EXPECT_EQ(unchanged->continuation().fence, 2U);
    EXPECT_EQ(unchanged->journal_head(), journal->id);

    // The same publication at the stored fence is accepted.
    const ProgramTransitionPublication same_base{*run, *journal, {}, {}};
    const auto same = javascript_command_publication(same_base, javascript_command_entry(1, false), 20);
    ASSERT_EQ(same.run_record.continuation().fence, 2U);
    EXPECT_EQ(store->compare_publish("owner-a", journal->id, 2, same), ProgramTransitionPublishResult::Published);
}

namespace {
// What a run holds for the checks of the fence verdicts: the fence, the journal head and how many events it stored.
struct StoredRunState {
    std::uint64_t fence = 0;
    std::string   journal_head;
    std::size_t   events = 0;
    bool operator==(const StoredRunState&) const = default;
};

StoredRunState stored_run_state(BlockingProgramTransitionStore& store, std::string_view run_id = "run-1") {
    const auto run = store.load("owner-a", run_id);
    if (!run) throw std::runtime_error("the run is not stored");
    return {run->continuation().fence, run->journal_head(), store.load_events("owner-a", run_id, 0).size()};
}
}  // namespace

// A writer whose fence is below the stored fence was superseded by a takeover. A backend that declares it answers Stale
// (tests/fixtures/program_store_backends.h), the others answer Conflict. The answer writes nothing and leaves an armed
// fault armed.
TEST_P(ProgramTransitionStoreConformance, AWriterBelowTheStoredFenceGetsTheDeclaredVerdictAndWritesNothing) {
    auto       store = deployment().blocking_transition_store();
    const auto start = start_publication();
    ASSERT_EQ(store->compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    const auto superseded_progress = javascript_command_publication(start, javascript_command_entry(1, false), 20);
    ASSERT_EQ(store->compare_publish_takeover("owner-a", "run-1", start.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    const auto taken_run     = store->load("owner-a", "run-1");
    const auto taken_journal = store->latest("owner-a", "run-1");
    ASSERT_TRUE(taken_run.has_value());
    ASSERT_TRUE(taken_journal.has_value());
    const auto before = stored_run_state(*store);
    ASSERT_EQ(before.fence, 2U);

    deployment().arm_fault(WriteStage::Run);
    EXPECT_EQ(store->compare_publish("owner-a", start.journal_record.id, 1, superseded_progress),
              deployment().verdict_below_stored_fence());
    EXPECT_EQ(stored_run_state(*store), before);

    // The fault the answer left armed fires at the next write that reaches the store's staging.
    const ProgramTransitionPublication base{*taken_run, *taken_journal, {}, {}};
    const auto next = javascript_command_publication(base, javascript_command_entry(1, false), 30);
    EXPECT_THROW((void)store->compare_publish("owner-a", taken_journal->id, 2, next), std::runtime_error);
    deployment().disarm_faults();
    EXPECT_EQ(stored_run_state(*store), before);
    EXPECT_EQ(store->compare_publish("owner-a", taken_journal->id, 2, next), ProgramTransitionPublishResult::Published);
}

TEST_P(ProgramTransitionStoreConformance, AWriterAboveTheStoredFenceIsAConflict) {
    auto       store = deployment().blocking_transition_store();
    const auto start = start_publication();
    ASSERT_EQ(store->compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    const auto before = stored_run_state(*store);

    auto raised_data               = copy_run_record_data(*store->load("owner-a", "run-1"));
    raised_data.continuation.fence = 2;
    const ProgramTransitionPublication raised_base{ProgramRunRecord::create(std::move(raised_data)),
                                                   *store->latest("owner-a", "run-1"), {}, {}};
    const auto raised = javascript_command_publication(raised_base, javascript_command_entry(1, false), 20);
    const auto lower  = javascript_command_publication(start, javascript_command_entry(1, false), 20);
    EXPECT_EQ(store->compare_publish("owner-a", start.journal_record.id, 2, lower),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store->compare_publish("owner-a", start.journal_record.id, 2, raised),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "run-1", start.journal_record.id, 2),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(stored_run_state(*store), before);
}

TEST_P(ProgramTransitionStoreConformance, AnEqualFenceWithAMovedHeadIsAConflict) {
    auto       store = deployment().blocking_transition_store();
    const auto start = start_publication();
    ASSERT_EQ(store->compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store->compare_publish("owner-a", start.journal_record.id, 1,
                                     terminal_publication(start, ProgramTerminalStatus::Completed,
                                                          ContinuationState::Completed)),
              ProgramTransitionPublishResult::Published);
    const auto before = stored_run_state(*store);
    ASSERT_EQ(before.fence, 1U);

    // Both name the fence the run still has and the head it had before the move.
    EXPECT_EQ(store->compare_publish("owner-a", start.journal_record.id, 1,
                                     terminal_publication(start, ProgramTerminalStatus::Failed,
                                                          ContinuationState::Failed, 21)),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "run-1", start.journal_record.id, 1),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(stored_run_state(*store), before);
}

// The fence is compared before the stored bytes: an exact retry stays AlreadyPresent while its writer holds the stored
// fence, and answers as a writer below the stored fence once a takeover raised it.
TEST_P(ProgramTransitionStoreConformance, AnExactRetryOfAPrePublicationTakeoverGetsTheDeclaredVerdict) {
    auto       store = deployment().blocking_transition_store();
    const auto start = start_publication();
    ASSERT_EQ(store->compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    const auto progress = javascript_command_publication(start, javascript_command_entry(1, false), 20);
    ASSERT_EQ(store->compare_publish("owner-a", start.journal_record.id, 1, progress),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store->compare_publish("owner-a", start.journal_record.id, 1, progress),
              ProgramTransitionPublishResult::AlreadyPresent);

    ASSERT_EQ(store->compare_publish_takeover("owner-a", "run-1", progress.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    const auto before = stored_run_state(*store);
    ASSERT_EQ(before.fence, 2U);
    EXPECT_EQ(store->compare_publish("owner-a", start.journal_record.id, 1, progress),
              deployment().verdict_below_stored_fence());
    EXPECT_EQ(stored_run_state(*store), before);
}

TEST_P(ProgramTransitionStoreConformance, ATakeoverBelowTheStoredFenceGetsTheDeclaredVerdict) {
    auto       store = deployment().blocking_transition_store();
    const auto start = start_publication();
    ASSERT_EQ(store->compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store->compare_publish_takeover("owner-a", "run-1", start.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    const auto taken_journal = store->latest("owner-a", "run-1");
    ASSERT_TRUE(taken_journal.has_value());
    const auto before = stored_run_state(*store);
    ASSERT_EQ(before.fence, 2U);

    // The old fence, with the head it named and with the head the takeover wrote.
    const auto below = deployment().verdict_below_stored_fence();
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "run-1", start.journal_record.id, 1), below);
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "run-1", taken_journal->id, 1), below);
    EXPECT_EQ(stored_run_state(*store), before);

    // The stored fence with a head that has moved, and a fence above the stored one, stay Conflicts.
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "run-1", start.journal_record.id, 2),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "run-1", taken_journal->id, 3),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(stored_run_state(*store), before);

    // A run that is not stored has no fence to be below.
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "run-9", taken_journal->id, 1),
              ProgramTransitionPublishResult::Conflict);
    ASSERT_EQ(store->compare_publish_takeover("owner-a", "run-1", taken_journal->id, 2),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(stored_run_state(*store).fence, 3U);
}

TEST_P(ProgramTransitionStoreConformance, TakeoverAdvancesTheLineageHead) {
    auto store = deployment().blocking_transition_store();
    auto start = start_publication();
    attach_initial_lineage(start);
    ASSERT_EQ(store->compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    const auto before = store->load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(before.has_value());
    ASSERT_EQ(before->active_run_record_id(), start.run_record.id());
    ASSERT_EQ(before->active_journal_head(), start.journal_record.id);

    ASSERT_EQ(store->compare_publish_takeover("owner-a", "run-1", start.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    const auto taken_run     = store->load("owner-a", "run-1");
    const auto taken_journal = store->latest("owner-a", "run-1");
    ASSERT_TRUE(taken_run.has_value());
    ASSERT_TRUE(taken_journal.has_value());
    ASSERT_NE(taken_run->id(), start.run_record.id());

    // Both reads of the lineage name the taken-over run record and its journal head; the head it replaced stays in
    // the history.
    const auto after = store->load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->active_run_record_id(), taken_run->id());
    EXPECT_EQ(after->active_journal_head(), taken_journal->id);
    EXPECT_EQ(after->active_generation_id(), before->active_generation_id());
    ASSERT_TRUE(after->predecessor_head_id().has_value());
    EXPECT_EQ(*after->predecessor_head_id(), before->id());
    const auto by_lineage_id = store->load_lineage("owner-a", after->lineage_id());
    ASSERT_TRUE(by_lineage_id.has_value());
    EXPECT_EQ(by_lineage_id->id(), after->id());
    const auto old_head = store->load_lineage_head("owner-a", before->lineage_id(), before->id());
    ASSERT_TRUE(old_head.has_value());
    EXPECT_EQ(old_head->id(), before->id());
    const auto new_head = store->load_lineage_head("owner-a", after->lineage_id(), after->id());
    ASSERT_TRUE(new_head.has_value());
    EXPECT_EQ(new_head->id(), after->id());

    // The new owner's next publication is accepted when its lineage is built on the head the takeover wrote, and
    // refused when it is built on the head the takeover replaced; the two differ in nothing else.
    const ProgramTransitionPublication base{*taken_run, *taken_journal, {}, {}};
    auto on_old_head = javascript_command_publication(base, javascript_command_entry(1, false), 20);
    attach_same_generation_lineage(on_old_head, *before);
    EXPECT_EQ(store->compare_publish("owner-a", taken_journal->id, 2, on_old_head),
              ProgramTransitionPublishResult::Conflict);
    auto on_new_head = javascript_command_publication(base, javascript_command_entry(1, false), 20);
    attach_same_generation_lineage(on_new_head, *after);
    ASSERT_EQ(store->compare_publish("owner-a", taken_journal->id, 2, on_new_head),
              ProgramTransitionPublishResult::Published);
    const auto next = store->load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(next->active_run_record_id(), on_new_head.run_record.id());
    ASSERT_TRUE(next->predecessor_head_id().has_value());
    EXPECT_EQ(*next->predecessor_head_id(), after->id());
}

TEST_P(ProgramTransitionStoreConformance, TakeoverActsOnTheNamedRunOnly) {
    auto       store  = deployment().blocking_transition_store();
    const auto first  = start_publication();
    const auto second = start_publication_for("run-2", digest('1'), digest('2'), budget(), 20);
    ASSERT_EQ(store->compare_publish("owner-a", {}, 1, first), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store->compare_publish("owner-a", {}, 1, second), ProgramTransitionPublishResult::Published);

    // A head that belongs to one run, named under another run id, an unknown run, another owner or no run: refused.
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "run-2", first.journal_record.id, 1),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "run-1", second.journal_record.id, 1),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "run-3", first.journal_record.id, 1),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store->compare_publish_takeover("owner-b", "run-1", first.journal_record.id, 1),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store->compare_publish_takeover("owner-a", "", first.journal_record.id, 1),
              ProgramTransitionPublishResult::Conflict);
    for (const auto* publication : {&first, &second}) {
        const auto stored = store->load("owner-a", publication->run_record.run_id());
        ASSERT_TRUE(stored.has_value());
        EXPECT_EQ(stored->continuation().fence, 1U);
        EXPECT_EQ(stored->journal_head(), publication->journal_record.id);
    }

    // The run and head that belong together are taken over, and the other run does not move.
    ASSERT_EQ(store->compare_publish_takeover("owner-a", "run-1", first.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    const auto taken = store->load("owner-a", "run-1");
    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(taken->continuation().fence, 2U);
    const auto untouched = store->load("owner-a", "run-2");
    ASSERT_TRUE(untouched.has_value());
    EXPECT_EQ(untouched->continuation().fence, 1U);
    EXPECT_EQ(untouched->journal_head(), second.journal_record.id);
}

TEST_P(ProgramTransitionStoreConformance,
       LegacyRecordWithoutFenceReadsAsFenceOneAndAcceptsPublications) {
    auto       store = deployment().blocking_transition_store();
    const auto start = start_publication();

    const auto without_key = [](const json& obj, std::string_view skip) {
        json copy = json::object();
        for (const auto& [k, v] : obj.items()) {
            if (k != skip) copy[k] = v;
        }
        return copy;
    };

    auto legacy_journal_json =
        neograph::detail::parse_json_strict(start.journal_record.serialize_canonical());
    legacy_journal_json["storage_schema_version"] = 1;
    legacy_journal_json["continuation"] =
        without_key(legacy_journal_json["continuation"], "fence");
    const auto legacy_journal_body = without_key(legacy_journal_json, "id");
    legacy_journal_json["id"] = neograph::program::detail::sha256_identity(
        "program-journal-record/v1",
        neograph::detail::canonical_json_bytes(legacy_journal_body));
    const auto legacy_journal = ProgramJournalRecord::parse(
        neograph::detail::canonical_json_bytes(legacy_journal_json));
    EXPECT_EQ(legacy_journal.continuation.fence, 1U);

    auto legacy_run_json =
        neograph::detail::parse_json_strict(start.run_record.serialize_canonical());
    legacy_run_json["continuation"] = without_key(legacy_run_json["continuation"], "fence");
    legacy_run_json["journal_head"] = legacy_journal.id;
    const auto legacy_run_body      = without_key(legacy_run_json, "id");
    legacy_run_json["id"] = neograph::program::detail::sha256_identity(
        "program-run-record/v1",
        neograph::detail::canonical_json_bytes(legacy_run_body));
    const auto legacy_run = ProgramRunRecord::parse(
        neograph::detail::canonical_json_bytes(legacy_run_json));
    EXPECT_EQ(legacy_run.continuation().fence, 1U);

    ProgramTransitionPublication legacy_start{legacy_run, legacy_journal, start.events, {}};
    ASSERT_EQ(store->compare_publish("owner-a", {}, 1, legacy_start),
              ProgramTransitionPublishResult::Published);

    const auto loaded_run = store->load("owner-a", "run-1");
    ASSERT_TRUE(loaded_run.has_value());
    EXPECT_EQ(loaded_run->continuation().fence, 1U);
    const auto loaded_journal = store->latest("owner-a", "run-1");
    ASSERT_TRUE(loaded_journal.has_value());
    EXPECT_EQ(loaded_journal->continuation.fence, 1U);

    const auto progressed =
        javascript_command_publication(legacy_start, javascript_command_entry(1, false), 20);
    EXPECT_EQ(store->compare_publish("owner-a", legacy_journal.id, 2, progressed),
              ProgramTransitionPublishResult::Conflict);
    ASSERT_EQ(store->compare_publish("owner-a", legacy_journal.id, 1, progressed),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store->compare_publish_takeover("owner-a", "run-1", progressed.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    const auto taken_run = store->load("owner-a", "run-1");
    ASSERT_TRUE(taken_run.has_value());
    EXPECT_EQ(taken_run->continuation().fence, 2U);
}

TEST(ProgramTransitionStoreTest, RunRecordCacheLruAndFailClosed) {
    const auto expect_same_record = [](const ProgramRunRecord& actual,
                                       const ProgramRunRecord& expected) {
        EXPECT_EQ(actual.id(), expected.id());
        EXPECT_EQ(actual.serialize_canonical(), expected.serialize_canonical());
    };
    const auto pub_1 = start_publication_for("run-1", digest('1'), digest('2'), budget(), 10);
    const auto pub_2 = start_publication_for("run-2", digest('1'), digest('2'), budget(), 20);
    const auto pub_3 = start_publication_for("run-3", digest('1'), digest('2'), budget(), 30);
    const auto bytes_1 = pub_1.run_record.serialize_canonical();
    const auto bytes_2 = pub_2.run_record.serialize_canonical();
    const auto bytes_3 = pub_3.run_record.serialize_canonical();

    neograph::program::detail::RunRecordCache cache(2);
    EXPECT_EQ(cache.capacity(), 2U);
    // Seed unparseable sentinel bytes so a cache hit returns the seeded record whereas an
    // unexpected miss or wrong eviction re-parses the sentinel and throws.
    cache.put("owner-a", "run-1", "unparseable-sentinel-1", pub_1.run_record);
    cache.put("owner-a", "run-2", "unparseable-sentinel-2", pub_2.run_record);
    // Touch run-1 so run-1 is MRU and run-2 is LRU, then insert run-3.
    expect_same_record(cache.parse("owner-a", "run-1", "unparseable-sentinel-1"),
                       pub_1.run_record);
    expect_same_record(cache.parse("owner-a", "run-3", bytes_3), pub_3.run_record);
    // run-1 must still be cached; run-2 must have been evicted.
    expect_same_record(cache.parse("owner-a", "run-1", "unparseable-sentinel-1"),
                       pub_1.run_record);
    EXPECT_THROW((void)cache.parse("owner-a", "run-2", "unparseable-sentinel-2"), std::exception);
    expect_same_record(cache.parse("owner-a", "run-2", bytes_2), pub_2.run_record);

    // Cross-run key mismatch is rejected before entering the cache.
    EXPECT_THROW((void)cache.parse("owner-a", "run-1", bytes_2), std::invalid_argument);

    // Corrupt bytes for a cached run fail closed and evict the old entry.
    EXPECT_THROW((void)cache.parse("owner-a", "run-1", "broken"), std::exception);
    EXPECT_THROW((void)cache.parse("owner-a", "run-1", "broken"), std::exception);
    expect_same_record(cache.parse("owner-a", "run-1", bytes_1), pub_1.run_record);

    neograph::program::detail::RunRecordCache disabled(0);
    EXPECT_EQ(disabled.capacity(), 0U);
    disabled.put("owner-a", "run-1", "unparseable-sentinel-1", pub_1.run_record);
    EXPECT_THROW((void)disabled.parse("owner-a", "run-1", "unparseable-sentinel-1"),
                 std::exception);
    expect_same_record(disabled.parse("owner-a", "run-1", bytes_1), pub_1.run_record);
    EXPECT_THROW((void)disabled.parse("owner-a", "run-1", "broken"), std::exception);
}

// A write scope changes nothing in the cache while it is open; a discarded scope leaves the cache exactly as it was,
// order included; a committed one leaves it as the same calls made outside a scope would have.
TEST(ProgramTransitionStoreTest, RunRecordCacheWriteScopeAppliesInOrderOnCommitAndNothingOtherwise) {
    using Cache = neograph::program::detail::RunRecordCache;
    const auto pub_1   = start_publication_for("run-1", digest('1'), digest('2'), budget(), 10);
    const auto pub_2   = start_publication_for("run-2", digest('1'), digest('2'), budget(), 20);
    const auto pub_3   = start_publication_for("run-3", digest('1'), digest('2'), budget(), 30);
    const auto bytes_1 = pub_1.run_record.serialize_canonical();
    const auto bytes_2 = pub_2.run_record.serialize_canonical();
    const auto bytes_3 = pub_3.run_record.serialize_canonical();
    // The run ids and stored bytes the cache holds, most recent first.
    const auto held = [](const Cache& cache) {
        std::vector<std::pair<std::string, std::string>> out;
        for (const auto& entry : cache.snapshot()) {
            EXPECT_EQ(entry.record.run_id(), entry.run_id);
            out.emplace_back(entry.run_id, entry.stored_bytes);
        }
        return out;
    };
    const auto calls = [&](Cache& cache) {
        EXPECT_EQ(cache.parse("owner-a", "run-1", bytes_1).id(), pub_1.run_record.id());
        EXPECT_EQ(cache.parse("owner-a", "run-3", bytes_3).id(), pub_3.run_record.id());
        cache.erase("owner-a", "run-2");
        EXPECT_EQ(cache.intern("owner-a", "run-2", pub_2.run_record).id(), pub_2.run_record.id());
        EXPECT_EQ(cache.parse("owner-a", "run-1", bytes_1).id(), pub_1.run_record.id());
    };

    Cache cache(3);
    cache.put("owner-a", "run-1", bytes_1, pub_1.run_record);
    cache.put("owner-a", "run-2", bytes_2, pub_2.run_record);
    const auto before = held(cache);
    Cache      immediate(cache);
    calls(immediate);

    cache.open_write_scope();
    EXPECT_TRUE(cache.write_scope_open());
    EXPECT_THROW(cache.open_write_scope(), std::logic_error);
    calls(cache);
    EXPECT_EQ(held(cache), before) << "nothing changes while the scope is open";
    EXPECT_EQ(cache.write_scope_entries(), 4U) << "one per call that returned a record: three served by a held entry, one decoded";
    cache.discard_write_scope();
    EXPECT_FALSE(cache.write_scope_open());
    EXPECT_EQ(held(cache), before) << "a discarded scope leaves the cache as it was, order included";

    cache.open_write_scope();
    calls(cache);
    cache.commit_write_scope();
    EXPECT_EQ(held(cache), held(immediate)) << "a committed scope leaves what the calls made at once leave";

    // A held entry that a read of the scope was served by, and that an earlier change of the same scope evicted, is put
    // back when the scope commits, as the read would have put it after missing.
    Cache small(1);
    small.put("owner-a", "run-1", bytes_1, pub_1.run_record);
    Cache small_immediate(small);
    const auto evict_then_read = [&](Cache& c) {
        EXPECT_EQ(c.parse("owner-a", "run-2", bytes_2).id(), pub_2.run_record.id());
        EXPECT_EQ(c.parse("owner-a", "run-1", bytes_1).id(), pub_1.run_record.id());
    };
    evict_then_read(small_immediate);
    small.open_write_scope();
    evict_then_read(small);
    small.commit_write_scope();
    EXPECT_EQ(held(small), held(small_immediate));
    ASSERT_EQ(held(small).size(), 1U);
    EXPECT_EQ(held(small).front().first, "run-1");

    // A read inside the scope is not served by an entry the same scope put: it decodes the bytes it is given.
    Cache staged(2);
    staged.open_write_scope();
    staged.put("owner-a", "run-1", "unparseable-sentinel-1", pub_1.run_record);
    EXPECT_THROW((void)staged.parse("owner-a", "run-1", "unparseable-sentinel-1"), std::exception);
    EXPECT_EQ(staged.parse("owner-a", "run-1", bytes_1).id(), pub_1.run_record.id());
    staged.commit_write_scope();
    ASSERT_EQ(held(staged).size(), 1U);
    EXPECT_EQ(held(staged).front().second, bytes_1);

    // A cache of capacity 0 holds nothing in a scope either.
    Cache disabled(0);
    disabled.open_write_scope();
    EXPECT_EQ(disabled.parse("owner-a", "run-1", bytes_1).id(), pub_1.run_record.id());
    disabled.put("owner-a", "run-2", bytes_2, pub_2.run_record);
    EXPECT_EQ(disabled.write_scope_entries(), 0U);
    disabled.commit_write_scope();
    EXPECT_TRUE(held(disabled).empty());
}

#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
namespace {

std::string sqlite_journal_mode(const std::string& path) {
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        sqlite3_close_v2(db);
        throw std::runtime_error("cannot open the SQLite file");
    }
    sqlite3_stmt* statement = nullptr;
    std::string   mode;
    if (sqlite3_prepare_v2(db, "PRAGMA journal_mode", -1, &statement, nullptr) == SQLITE_OK &&
        sqlite3_step(statement) == SQLITE_ROW) {
        if (const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(statement, 0)))
            mode = text;
    }
    sqlite3_finalize(statement);
    sqlite3_close_v2(db);
    return mode;
}

// Publishes a start and two command entries, closes the store, and reads every one back from a reopened store.
void expect_sqlite_journal_mode_keeps_every_publication(SQLiteProgramTransitionStore::JournalMode mode,
                                                        const std::string&                        expected_mode) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path =
        (std::filesystem::temp_directory_path() /
         ("neograph-program-journal-mode-" + expected_mode + "-" + std::to_string(sequence.fetch_add(1)) + ".db"))
            .string();
    const auto remove_files = [&] {
        for (const auto* suffix : {"", "-wal", "-shm", "-journal"}) std::filesystem::remove(path + suffix);
    };
    remove_files();
    SQLiteProgramTransitionStore::Options options;
    options.journal_mode = mode;

    const auto start   = start_publication_for("run-1", digest('1'), digest('2'), budget(), 10);
    const auto pending = javascript_command_publication(start, javascript_command_entry(1, false), 20);
    const auto done    = javascript_command_publication(pending, javascript_command_entry(2, true), 30);
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, options);
        EXPECT_EQ(sqlite_journal_mode(path), expected_mode);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, pending),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish("owner-a", pending.journal_record.id, 1, done),
                  ProgramTransitionPublishResult::Published);
    }
    {
        OwnedTransitionStore<SQLiteProgramTransitionStore> store(path, options);
        EXPECT_EQ(sqlite_journal_mode(path), expected_mode);
        const auto run = store.load("owner-a", "run-1");
        ASSERT_TRUE(run.has_value());
        EXPECT_EQ(run->serialize_canonical(), done.run_record.serialize_canonical());
        const auto latest = store.latest("owner-a", "run-1");
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->id, done.journal_record.id);
        EXPECT_EQ(store.load_events("owner-a", "run-1").size(),
                  start.events.size() + pending.events.size() + done.events.size());
        const auto commands = store.load_javascript_commands("owner-a", "run-1", 0);
        ASSERT_EQ(commands.size(), 2U);
        EXPECT_EQ(commands[0].id(), pending.commands.front().id());
        EXPECT_EQ(commands[1].id(), done.commands.front().id());
    }
    remove_files();
}

}  // namespace

TEST(ProgramTransitionStoreTest, SQLiteWalModeReadsEveryCommittedPublicationAfterReopen) {
#if defined(__EMSCRIPTEN__) || defined(__wasi__)
    GTEST_SKIP() << "a WebAssembly host has no shared memory for the WAL index; the rollback journal is used there";
#endif
    expect_sqlite_journal_mode_keeps_every_publication(SQLiteProgramTransitionStore::JournalMode::Wal, "wal");
}

TEST(ProgramTransitionStoreTest, SQLiteRollbackJournalOptionWorksAcrossReopen) {
    expect_sqlite_journal_mode_keeps_every_publication(SQLiteProgramTransitionStore::JournalMode::Rollback,
                                                       "delete");
}
#endif

// ---------------------------------------------------------------------------
// Publication planning and the checks that need no stored state (#661).
// ---------------------------------------------------------------------------
namespace {
void expect_sorted_and_unique(const neograph::program::detail::transition::PublicationLockPlan& plan) {
    const auto strictly_ascending = [](const auto& values) {
        return std::adjacent_find(values.begin(), values.end(),
                                  [](const auto& a, const auto& b) { return !(a < b); }) == values.end();
    };
    const auto lock_ids_match = [](const std::vector<neograph::program::detail::transition::StreamLock>& locks,
                                   const std::vector<std::string>&                                       ids) {
        if (locks.size() != ids.size()) return false;
        for (std::size_t i = 0; i < ids.size(); ++i) {
            if (locks[i].id != ids[i]) return false;
        }
        return true;
    };
    EXPECT_TRUE(strictly_ascending(plan.lineage_ids));
    EXPECT_TRUE(strictly_ascending(plan.run_ids));
    EXPECT_TRUE(strictly_ascending(plan.relation_parent_ids));
    EXPECT_TRUE(strictly_ascending(plan.relation_rows));
    EXPECT_TRUE(lock_ids_match(plan.lineage_locks, plan.lineage_ids));
    EXPECT_TRUE(lock_ids_match(plan.run_locks, plan.run_ids));
    EXPECT_TRUE(lock_ids_match(plan.relation_locks, plan.relation_parent_ids));
    EXPECT_TRUE(strictly_ascending(plan.generation_runs));
}

std::vector<std::string> sorted(std::vector<std::string> values) {
    std::sort(values.begin(), values.end());
    return values;
}

neograph::program::detail::transition::PublicationLockPlan plan_of(const ProgramTransitionPublication& publication) {
    namespace transition = neograph::program::detail::transition;
    return transition::plan_publication_locks(transition::TransitionRequest{"owner-a", {}, 1, publication, {}});
}

}  // namespace

TEST(ProgramTransitionStoreTest, PostgreSQLPublicationPlanLocksInOneOrder) {
    const auto lineage_of = [](std::string_view run) { return program_run_lineage_id("owner-a", run); };

    // A spawn: the child's own lineage and run, the parent's lineage, run and relation head, and the child's row.
    auto spawn = relation_spawn_publication("child-1", 1);
    attach_initial_lineage(spawn);
    const auto spawn_plan = plan_of(spawn);
    expect_sorted_and_unique(spawn_plan);
    EXPECT_EQ(spawn_plan.lineage_ids, sorted({lineage_of("child-1"), lineage_of("run-1")}));
    EXPECT_EQ(spawn_plan.run_ids, (std::vector<std::string>{"child-1", "run-1"}));
    EXPECT_EQ(spawn_plan.relation_parent_ids, (std::vector<std::string>{"child-1", "run-1"}));
    ASSERT_EQ(spawn_plan.relation_rows.size(), 1U);
    EXPECT_EQ(spawn_plan.relation_rows.front(), std::make_pair(std::string("run-1"), std::string("child-1")));

    // A completion always locks the parent's lineage and run (`Share`) alongside the child's run (`Update`), and
    // names the child's lineage and generation run only when the row records a generation that produced the result.
    auto terminal = relation_child_terminal(relation_spawn_publication("child-1", 1), "child-1");
    ProgramChildRelationPart part;
    part.completion = ProgramChildRelationCompletion{
        "run-1", 1, std::nullopt, relation_child_after(relation_child("child-1"), ProgramChildState::Completed)};
    terminal.child_relations = part;
    const auto without_generation = plan_of(terminal);
    expect_sorted_and_unique(without_generation);
    namespace transition = neograph::program::detail::transition;
    EXPECT_EQ(without_generation.lineage_ids, (std::vector<std::string>{lineage_of("run-1")}));
    EXPECT_EQ(without_generation.lineage_locks,
              (std::vector<transition::StreamLock>{{lineage_of("run-1"), transition::LockMode::Share}}));
    EXPECT_EQ(without_generation.run_ids, (std::vector<std::string>{"child-1", "run-1"}));
    EXPECT_EQ(without_generation.run_locks,
              (std::vector<transition::StreamLock>{{"child-1", transition::LockMode::Update},
                                                   {"run-1", transition::LockMode::Share}}));
    EXPECT_EQ(without_generation.relation_parent_ids, (std::vector<std::string>{"child-1", "run-1"}));
    ASSERT_EQ(without_generation.relation_rows.size(), 1U);
    EXPECT_TRUE(without_generation.generation_runs.empty());
    terminal.child_relations->completion->child.terminal_generation = 2;
    const auto with_generation = plan_of(terminal);
    expect_sorted_and_unique(with_generation);
    EXPECT_EQ(with_generation.lineage_ids, sorted({lineage_of("child-1"), lineage_of("run-1")}));
    EXPECT_EQ(with_generation.run_ids, (std::vector<std::string>{"child-1", "run-1"}));
    EXPECT_EQ(with_generation.generation_runs,
              (std::vector<std::pair<std::string, std::uint64_t>>{{lineage_of("child-1"), 2U}}));

    // A fork also locks the source lineage it debits; a recorded replay also locks its source lineage and run.
    auto source = start_publication();
    attach_initial_lineage(source);
    auto fork = start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_fork_split(fork, *source.run_lineage);
    const auto fork_plan = plan_of(fork);
    expect_sorted_and_unique(fork_plan);
    EXPECT_EQ(fork_plan.lineage_ids, sorted({lineage_of("run-1"), lineage_of("run-2")}));
    EXPECT_EQ(fork_plan.run_ids, (std::vector<std::string>{"run-2"}));

    auto replay = start_publication_for("run-3", digest('1'), digest('2'), budget(), 30);
    attach_initial_lineage(replay);
    replay.recorded_replay_source         = ProgramRecordedReplaySource{"run-1", digest('3'), digest('4'), digest('5')};
    replay.recorded_replay_source_lineage = *source.run_lineage;
    const auto replay_plan                = plan_of(replay);
    expect_sorted_and_unique(replay_plan);
    EXPECT_EQ(replay_plan.lineage_ids, sorted({lineage_of("run-1"), lineage_of("run-3")}));
    EXPECT_EQ(replay_plan.run_ids, (std::vector<std::string>{"run-1", "run-3"}));
}

TEST(ProgramTransitionStoreTest, PreparedTransitionRefusesInconsistentFenceBeforeAnyRead) {
    namespace transition = neograph::program::detail::transition;
    const auto start     = start_publication();
    const auto head_id   = start.journal_record.id;
    const auto prepare   = [&](const ProgramTransitionPublication& publication, std::uint64_t expected_fence) {
        return transition::prepare_transition("owner-a", head_id, expected_fence, publication, nullptr, nullptr,
                                              nullptr, nullptr);
    };
    const auto same_fence = next_publication_with_fences(start, 1, 1);
    EXPECT_TRUE(prepare(same_fence, 1).has_value());
    EXPECT_FALSE(prepare(same_fence, 0).has_value());  // no writer holds fence 0
    EXPECT_FALSE(prepare(same_fence, 2).has_value());  // the records carry fence 1
    EXPECT_FALSE(prepare(next_publication_with_fences(start, 2, 1), 1).has_value());  // the run record differs
    EXPECT_FALSE(prepare(next_publication_with_fences(start, 1, 2), 1).has_value());  // the journal record differs
    EXPECT_FALSE(prepare(next_publication_with_fences(start, 2, 1), 2).has_value());  // and so does the journal record
    EXPECT_TRUE(prepare(next_publication_with_fences(start, 2, 2), 2).has_value());   // consistent, whatever is stored

    // The stores answer such a publication with Conflict, the in-memory one too, and the run is left as it was.
    OwnedTransitionStore<InMemoryProgramTransitionStore> store;
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.compare_publish("owner-a", head_id, 0, same_fence), ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.compare_publish("owner-a", head_id, 1, next_publication_with_fences(start, 1, 2)),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.compare_publish("owner-a", head_id, 1, next_publication_with_fences(start, 2, 1)),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.compare_publish("owner-a", head_id, 2, next_publication_with_fences(start, 2, 2)),
              ProgramTransitionPublishResult::Conflict);  // consistent, but not the fence the stored run holds
    EXPECT_EQ(store.latest("owner-a", "run-1")->id, head_id);
    EXPECT_EQ(store.compare_publish("owner-a", head_id, 1, same_fence), ProgramTransitionPublishResult::Published);

    // The validator reads nothing for a stored head whose fence differs from the writer's.
    CountingTransitionReads reads;
    const auto              head = transition::CurrentHead{start.run_record, start.journal_record, {}, {}};
    transition::TransitionPlan plan;
    const auto                 fence_two = next_publication_with_fences(start, 2, 2);
    EXPECT_EQ(transition::validate_transition({"owner-a", head_id, 2, fence_two, {}}, &head, nullptr, reads, plan),
              transition::TransitionVerdict::Conflict);
    EXPECT_EQ(reads.command_log_reads + reads.latest_command_reads + reads.relation_head_reads, 0U);
}

TEST(ProgramTransitionStoreTest, LineageLedgerWithZeroClaimReadsNoRelationHead) {
    namespace transition = neograph::program::detail::transition;
    auto initial         = start_publication();
    attach_initial_lineage(initial);

    // An ordinary publication that claims no permanent budget is at most any aggregate, so the relation head is not read.
    auto ordinary = javascript_command_publication(initial, javascript_command_entry(1, false), 20);
    attach_same_generation_lineage(ordinary, *initial.run_lineage);
    CountingTransitionReads zero_claim;
    EXPECT_TRUE(transition::lineage_ledger_binds(zero_claim, ordinary));
    EXPECT_EQ(zero_claim.relation_head_reads, 0U);

    // A publication that starts a generation states the aggregate exactly: it reads the head.
    CountingTransitionReads exact;
    EXPECT_TRUE(transition::lineage_ledger_binds(exact, initial));
    EXPECT_EQ(exact.relation_head_reads, 1U);

    // A claim that is not zero is compared with the aggregate, which this stored state does not have.
    auto claiming = ordinary;
    {
        const auto& previous = *initial.run_lineage;
        const auto& run      = claiming.run_record;
        RunBudget   claimed;
        claimed.max_total_children = 1;
        claiming.run_lineage       = ProgramRunLineage::create(ProgramRunLineageData{
            previous.owner_scope(), previous.lineage_id(), previous.root_run_id(), previous.active_generation(),
            previous.active_generation_id(), run.id(), run.journal_head(),
            claiming.journal_record.remaining_budget, claiming.journal_record.inflight_reservation, previous.id(),
            previous.created_at_ms(), run.updated_at_ms(), claimed});
    }
    CountingTransitionReads nonzero;
    EXPECT_FALSE(transition::lineage_ledger_binds(nonzero, claiming));
    EXPECT_EQ(nonzero.relation_head_reads, 1U);

    // A publication without a lineage claims nothing and reads nothing.
    CountingTransitionReads none;
    EXPECT_TRUE(transition::lineage_ledger_binds(none, start_publication()));
    EXPECT_EQ(none.relation_head_reads, 0U);
}

// ---------------------------------------------------------------------------
// The PostgreSQL store sends a publication in two pipelines, and in one statement for the common shapes (#661).
// ---------------------------------------------------------------------------
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
namespace {
// A publication path of the store: the options of a store and the name a failure is reported under.
struct PostgresPublicationPath {
    const char* name;
    bool        batched;
    bool        pipeline;
};
constexpr PostgresPublicationPath POSTGRES_PATHS[] = {
    {"sequential", false, true}, {"batched without pipeline", true, false}, {"batched with pipeline", true, true}};

PostgreSQLProgramTransitionStore::Options postgres_path_options(const PostgresPublicationPath& path) {
    PostgreSQLProgramTransitionStore::Options options;
    options.write_format        = 2;
    options.batched_publication = path.batched;
    options.use_pipeline        = path.pipeline;
    return options;
}

std::string postgres_verdict(const std::function<ProgramTransitionPublishResult()>& call) {
    try {
        switch (call()) {
        case ProgramTransitionPublishResult::Published: return "Published";
        case ProgramTransitionPublishResult::AlreadyPresent: return "AlreadyPresent";
        case ProgramTransitionPublishResult::Conflict: return "Conflict";
        case ProgramTransitionPublishResult::Stale: return "Stale";
        case ProgramTransitionPublishResult::Unknown: return "Unknown";
        case ProgramTransitionPublishResult::Collected: return "Collected";
        case ProgramTransitionPublishResult::RetryableConflict: return "RetryableConflict";
        }
    } catch (const std::exception& error) {
        return std::string("throws ") + error.what();
    }
    return "a value the enum does not name";
}

// Every row of one table, as the server writes it, in an order that does not depend on how the rows were written.
std::vector<std::string> postgres_table_rows(const char* url, const std::string& table) {
    std::unique_ptr<PGconn, decltype(&PQfinish)> connection(PQconnectdb(url), PQfinish);
    if (PQstatus(connection.get()) != CONNECTION_OK) throw std::runtime_error("PostgreSQL snapshot connection failed");
    std::unique_ptr<PGresult, decltype(&PQclear)> result(
        PQexec(connection.get(), ("SELECT t::text FROM " + table + " t ORDER BY t::text").c_str()), PQclear);
    if (PQresultStatus(result.get()) != PGRES_TUPLES_OK)
        throw std::runtime_error("PostgreSQL snapshot failed: " + std::string(PQerrorMessage(connection.get())));
    std::vector<std::string> rows;
    for (int row = 0; row < PQntuples(result.get()); ++row) rows.emplace_back(PQgetvalue(result.get(), row, 0));
    return rows;
}

const char* const POSTGRES_TRANSITION_TABLES[] = {
    "neograph_program_transition_run_heads_v2",
    "neograph_program_transition_event_log_v2",
    "neograph_program_transition_effect_log_v2",
    "neograph_program_transition_javascript_command_log_v2",
    "neograph_program_transition_context_log_v1",
    "neograph_program_transition_synthesis_log_v1",
    "neograph_program_transition_hook_outbox_log_v1",
    "neograph_program_run_lineage_heads_v1",
    "neograph_program_run_generations_v1",
    "neograph_program_run_generation_publications_v1",
    "neograph_program_run_lineage_history_v1",
    "neograph_program_run_lineage_runs_v1",
    "neograph_program_graph_migration_capsules_v1",
    "neograph_program_execution_leases_v1",
    "neograph_program_child_relation_heads_v1",
    "neograph_program_child_relations_v1",
};

struct PostgresRun {
    std::vector<std::string>                          verdicts;
    std::map<std::string, std::vector<std::string>>   rows;
};

void snapshot_postgres_rows(const char* url, PostgresRun& run, const std::string& prefix) {
    for (const auto* table : POSTGRES_TRANSITION_TABLES)
        run.rows[prefix + table] = postgres_table_rows(url, table);
}

// A parent with two children (one that publishes commands, one that completes its row), a spend, a stale retry, the
// parent's end that closes the relation head, an exact retry and a refused publication.
void run_relation_shapes(PostgresTestStore& store, PostgresRun& run) {
    const auto publish = [&](std::string_view expected, const ProgramTransitionPublication& publication,
                             std::uint64_t fence = 1) {
        run.verdicts.push_back(postgres_verdict(
            [&] { return store.compare_publish("owner-a", expected, fence, publication); }));
    };
    auto parent = relation_parent_start();
    attach_initial_lineage(parent);
    publish({}, parent);

    auto spawn = relation_spawn_publication("child-1", 1);
    attach_child_lineage(spawn);
    publish({}, spawn);
    publish({}, spawn);  // an exact retry
    auto pending = javascript_command_publication(spawn, command_entry_for_bundle(1, false, digest('6')), 21);
    attach_same_generation_lineage(pending, *spawn.run_lineage);
    publish(spawn.journal_record.id, pending);
    auto stale = javascript_command_publication(spawn, command_entry_for_bundle(1, false, digest('6')), 22);
    attach_same_generation_lineage(stale, *spawn.run_lineage);
    publish(spawn.journal_record.id, stale);  // built on a head that moved
    auto done = javascript_command_publication(pending, command_entry_for_bundle(2, true, digest('6')), 23);
    attach_same_generation_lineage(done, *pending.run_lineage);
    publish(pending.journal_record.id, done);

    auto second = relation_spawn_publication("child-2", 1);
    attach_child_lineage(second);
    publish({}, second);
    auto terminal = relation_child_terminal(second, "child-2");
    attach_same_generation_lineage(terminal, *second.run_lineage);
    ProgramChildRelationPart part;
    part.completion = ProgramChildRelationCompletion{
        "run-1", 1, 1, relation_child_after(relation_child("child-2"), ProgramChildState::Completed)};
    terminal.child_relations = std::move(part);
    publish(second.journal_record.id, terminal);

    // A spend that leaves room for one child only is refused; one that leaves room for both commits.
    auto leaves_one = relation_parent_budget();
    leaves_one.max_total_children = 1;
    auto too_much = relation_running_publication(parent, 30, leaves_one);
    attach_same_generation_lineage(too_much, *parent.run_lineage);
    publish(parent.journal_record.id, too_much);
    auto leaves_two = relation_parent_budget();
    leaves_two.max_total_children = 2;
    auto spend = relation_running_publication(parent, 31, leaves_two);
    attach_same_generation_lineage(spend, *parent.run_lineage);
    publish(parent.journal_record.id, spend);

    auto end = terminal_publication(spend, ProgramTerminalStatus::Completed, ContinuationState::Completed, 40);
    attach_same_generation_lineage(end, *spend.run_lineage);
    publish(spend.journal_record.id, end);
    publish(spend.journal_record.id, end);  // retried after it committed
    publish({}, relation_spawn_publication("child-3", 1));  // refused: the parent ended
    publish({}, parent, 2);                                  // refused: the writer's fence is not the records'
}

// An interrupted run with an effect, a fork that debits it, and a run that starts with a context.
void run_effect_and_fork_shapes(PostgresTestStore& store, PostgresRun& run) {
    const auto publish = [&](std::string_view expected, const ProgramTransitionPublication& publication) {
        run.verdicts.push_back(postgres_verdict(
            [&] { return store.compare_publish("owner-a", expected, 1, publication); }));
    };
    auto start = start_publication();
    attach_initial_lineage(start);
    publish({}, start);
    auto interrupted = interrupted_effect_publication(start);
    attach_same_generation_lineage(interrupted, *start.run_lineage);
    publish(start.journal_record.id, interrupted);
    publish(start.journal_record.id, interrupted);  // an exact retry
    publish({}, interrupted);                       // refused: a first publication of a run that exists

    auto fork = start_publication_for("run-2", digest('1'), digest('2'), budget(), 30);
    attach_fork_receipt(fork);
    fork.migration_plan = MigrationPlan::create(MigrationPlanData{
        digest('1'), digest('1'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_fork_split(fork, *interrupted.run_lineage);
    publish({}, fork);

    auto with_context = start_publication_for("run-3", digest('1'), digest('2'), budget(), 31);
    with_context.context_publication = context_publication(1, std::nullopt, {}, "run-3");
    attach_initial_lineage(with_context);
    publish({}, with_context);
}

// A run that reaches a checkpoint and is replaced by a successor generation; a second successor is refused.
void run_successor_shapes(PostgresTestStore& store, PostgresRun& run) {
    const auto boundary = publish_replacement_boundary(store);
    const auto lineage  = store.load_run_lineage("owner-a", boundary.publication.run_record.run_id());
    const auto predecessor =
        store.load_generation("owner-a", lineage->lineage_id(), lineage->active_generation());
    const auto input = json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}}, {"previous_run_id", "run-1"}};
    const auto successor_budget =
        program_replacement_remaining_budget(boundary.publication.run_record, *lineage, 40);
    auto first  = start_publication_for("run-2", digest('7'), digest('8'), successor_budget, 40, input);
    auto second = start_publication_for("run-3", digest('9'), digest('a'), successor_budget, 40, input);
    attach_replacement_successor(first, *lineage, *predecessor, boundary.publication.run_record,
                                 boundary.completed_checkpoint);
    attach_replacement_successor(second, *lineage, *predecessor, boundary.publication.run_record,
                                 boundary.completed_checkpoint);
    run.verdicts.push_back(postgres_verdict([&] { return store.compare_publish("owner-a", {}, 1, first); }));
    run.verdicts.push_back(postgres_verdict([&] { return store.compare_publish("owner-a", {}, 1, second); }));
}
}  // namespace

TEST(ProgramTransitionStoreTest, PostgreSQLBatchedAndSequentialPathsStoreTheSameRows) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    std::vector<PostgresRun> runs;
    for (const auto& path : POSTGRES_PATHS) {
        reset_postgres_transition_schema(url);
        PostgresRun run;
        {
            PostgresTestStore store(url, postgres_path_options(path));
            run_relation_shapes(store, run);
            snapshot_postgres_rows(url, run, "relations ");
        }
        reset_postgres_transition_schema(url);
        {
            PostgresTestStore store(url, postgres_path_options(path));
            run_effect_and_fork_shapes(store, run);
            snapshot_postgres_rows(url, run, "effects ");
        }
        reset_postgres_transition_schema(url);
        {
            PostgresTestStore store(url, postgres_path_options(path));
            run_successor_shapes(store, run);
            snapshot_postgres_rows(url, run, "successor ");
        }
        runs.push_back(std::move(run));
    }
    // The verdicts are the ones the sequence is built to give, and every path stores the same rows.
    const auto& reference = runs.front();
    EXPECT_EQ(reference.verdicts,
              (std::vector<std::string>{
                  "Published", "Published", "AlreadyPresent", "Published", "Conflict", "Published", "Published",
                  "Published", "Conflict", "Published", "Published", "AlreadyPresent", "Conflict", "Conflict",
                  "Published", "Published", "AlreadyPresent", "Conflict", "Published", "Published", "Published",
                  "Conflict"}));
    for (std::size_t index = 1; index < runs.size(); ++index) {
        EXPECT_EQ(runs[index].verdicts, reference.verdicts) << POSTGRES_PATHS[index].name;
        for (const auto& [table, rows] : reference.rows)
            EXPECT_EQ(runs[index].rows.at(table), rows) << POSTGRES_PATHS[index].name << ": " << table;
    }
    // The sequence does write: the tables the shapes use are not empty.
    for (const char* table : {"relations neograph_program_transition_event_log_v2",
                              "relations neograph_program_child_relations_v1",
                              "effects neograph_program_transition_effect_log_v2",
                              "effects neograph_program_transition_context_log_v1",
                              "successor neograph_program_run_generations_v1"})
        EXPECT_FALSE(reference.rows.at(table).empty()) << table;
}

// STEP3-TEST-BEGIN
TEST(ProgramTransitionStoreTest, PostgreSQLBatchedPublicationSendsFewerStatementsThanTheSequentialPath) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    reset_postgres_transition_schema(url);
    PostgresTestStore batched(url, postgres_test_options(true));
    PostgresTestStore sequential(url, postgres_test_options(false));

    const auto leaf_statements = [](PostgresTestStore& store, const std::string& run_id) {
        const auto leaf = leaf_run(run_id);
        EXPECT_EQ(store.compare_publish("owner-a", {}, 1, leaf.start), ProgramTransitionPublishResult::Published);
        const auto before = store.store().statements_sent();
        EXPECT_EQ(store.compare_publish("owner-a", leaf.start.journal_record.id, 1, leaf.command),
                  ProgramTransitionPublishResult::Published);
        return store.store().statements_sent() - before;
    };
    const auto with_batches = leaf_statements(batched, "run-batched");
    const auto one_by_one   = leaf_statements(sequential, "run-sequential");
    EXPECT_LT(with_batches, one_by_one);
    EXPECT_LE(with_batches, 7U);  // BEGIN, owner lock, three read groups, one write statement, COMMIT
}
// STEP3-TEST-END

TEST(ProgramTransitionStoreTest, PostgreSQLInitialPublicationRacedByAnotherConnectionIsReplanned) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    for (const auto& path : POSTGRES_PATHS) {
        if (!path.batched) continue;  // the sequential path does not replan
        for (const bool identical : {false, true}) {
            SCOPED_TRACE(std::string(path.name) + (identical ? ", identical bytes" : ", different bytes"));
            reset_postgres_transition_schema(url);
            PostgresTestStore first(url, postgres_path_options(path));
            PostgresTestStore peer(url, postgres_path_options(path));
            // The peer does not take the owner lock, as a writer of another locking protocol would not.
            auto peer_hooks             = std::make_shared<detail::PublicationTestHooks>();
            peer_hooks->skip_owner_lock = true;
            peer.store().set_publication_test_hooks(peer_hooks);

            auto mine = start_publication_for("run-race", digest('1'), digest('2'), budget(), 10);
            attach_initial_lineage(mine);
            auto theirs = identical ? mine : start_publication_for("run-race", digest('1'), digest('2'), budget(), 11);
            if (!identical) attach_initial_lineage(theirs);

            int  fired = 0;
            auto hooks = std::make_shared<detail::PublicationTestHooks>();
            hooks->after_reads = [&] {
                if (fired++ != 0) return;
                EXPECT_EQ(peer.compare_publish("owner-a", {}, 1, theirs), ProgramTransitionPublishResult::Published);
            };
            first.store().set_publication_test_hooks(hooks);
            EXPECT_EQ(first.compare_publish("owner-a", {}, 1, mine),
                      identical ? ProgramTransitionPublishResult::AlreadyPresent
                                : ProgramTransitionPublishResult::Conflict);
            EXPECT_EQ(fired, 2) << "the publication is decided a second time against what the peer stored";
            const auto stored = first.latest("owner-a", "run-race");
            ASSERT_TRUE(stored.has_value());
            EXPECT_EQ(stored->id, theirs.journal_record.id);
            EXPECT_EQ(first.load_events("owner-a", "run-race").size(), 1U);
        }
    }
}

TEST(ProgramTransitionStoreTest, PostgreSQLPipelineWriteErrorRollsBackAndLeavesTheConnectionUsable) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    for (const auto& path : POSTGRES_PATHS) {
        if (!path.batched) continue;
        SCOPED_TRACE(path.name);
        reset_postgres_transition_schema(url);
        PostgresTestStore store(url, postgres_path_options(path));
        const auto        leaf = leaf_run("run-fail");
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, leaf.start), ProgramTransitionPublishResult::Published);

        auto hooks        = std::make_shared<detail::PublicationTestHooks>();
        hooks->fail_write = true;
        store.store().set_publication_test_hooks(hooks);
        EXPECT_THROW((void)store.compare_publish("owner-a", leaf.start.journal_record.id, 1, leaf.command),
                     std::runtime_error);
        // Nothing of the publication is stored, and no transaction is left open on the connection.
        EXPECT_EQ(store.latest("owner-a", "run-fail")->id, leaf.start.journal_record.id);
        EXPECT_TRUE(store.load_javascript_commands("owner-a", "run-fail").empty());
        EXPECT_EQ(store.load_run_lineage("owner-a", "run-fail")->id(), leaf.start.run_lineage->id());

        hooks->fail_write = false;
        EXPECT_EQ(store.compare_publish("owner-a", leaf.start.journal_record.id, 1, leaf.command),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.load_javascript_commands("owner-a", "run-fail").size(), 1U);
    }
}

// A compare-and-swap that changes no row (here the execution lease the publication releases was deleted after the
// validator read it) aborts the transaction on the server before the COMMIT that follows it in the pipeline.
TEST(ProgramTransitionStoreTest, PostgreSQLCompareAndSwapMissLeavesNoCommittedChange) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    for (const auto& path : POSTGRES_PATHS) {
        if (!path.batched) continue;
        SCOPED_TRACE(path.name);
        reset_postgres_transition_schema(url);
        PostgresTestStore store(url, postgres_path_options(path));
        auto              start = start_publication();
        attach_initial_lineage(start);
        const auto lease = execution_lease(start);
        ASSERT_EQ(store.compare_publish_execution("owner-a", "", 1, start, std::nullopt, lease),
                  ProgramTransitionPublishResult::Published);

        auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed, ContinuationState::Completed);
        attach_same_generation_lineage(terminal, *start.run_lineage);
        auto hooks          = std::make_shared<detail::PublicationTestHooks>();
        hooks->before_write = [&] {
            neograph::program::test_support::detail::postgres_execute(
                url, "DELETE FROM neograph_program_execution_leases_v1");
        };
        store.store().set_publication_test_hooks(hooks);
        EXPECT_THROW((void)store.compare_publish_execution("owner-a", start.journal_record.id, 1, terminal, lease,
                                                           std::nullopt),
                     std::runtime_error);
        // Nothing of the publication is committed: not the head, not the terminal event, not the lineage head.
        EXPECT_EQ(store.latest("owner-a", "run-1")->id, start.journal_record.id);
        EXPECT_EQ(store.load_events("owner-a", "run-1").size(), start.events.size());
        EXPECT_EQ(store.load_run_lineage("owner-a", "run-1")->id(), start.run_lineage->id());
        EXPECT_FALSE(store.load("owner-a", "run-1")->terminal_result().has_value());
    }
}

// The server ends the session between the two pipelines of a publication: the publication throws and nothing of it is
// stored. The store starts its session over when the publication ends, so its own next call runs on a new connection,
// and another store over the database publishes.
TEST(ProgramTransitionStoreTest, PostgreSQLConnectionLostBetweenThePipelinesStoresNothing) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    reset_postgres_transition_schema(url);
    PostgresTestStore store(url, postgres_test_options(true));
    PostgresTestStore other(url, postgres_test_options(true));
    const auto        leaf = leaf_run("run-drop");
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, leaf.start), ProgramTransitionPublishResult::Published);

    auto hooks           = std::make_shared<detail::PublicationTestHooks>();
    hooks->before_commit = [&] {
        neograph::program::test_support::detail::postgres_execute(
            url, "SELECT pg_terminate_backend(pid) FROM pg_stat_activity WHERE datname = current_database() "
                 "AND pid <> pg_backend_pid() AND state = 'idle in transaction'");
    };
    store.store().set_publication_test_hooks(hooks);
    EXPECT_THROW((void)store.compare_publish("owner-a", leaf.start.journal_record.id, 1, leaf.command),
                 std::runtime_error);
    EXPECT_EQ(store.latest("owner-a", "run-drop")->id, leaf.start.journal_record.id);
    EXPECT_EQ(other.latest("owner-a", "run-drop")->id, leaf.start.journal_record.id);
    EXPECT_TRUE(other.load_javascript_commands("owner-a", "run-drop").empty());
    EXPECT_EQ(other.compare_publish("owner-a", leaf.start.journal_record.id, 1, leaf.command),
              ProgramTransitionPublishResult::Published);
}

// The number of times a publication is decided again after a lost insert race is the store's option.
TEST(ProgramTransitionStoreTest, PostgreSQLLostRaceReplansFollowTheOption) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    for (const std::size_t replans : {std::size_t{0}, std::size_t{1}}) {
        SCOPED_TRACE("replans " + std::to_string(replans));
        reset_postgres_transition_schema(url);
        auto options              = postgres_test_options(true);
        options.lost_race_replans = replans;
        PostgresTestStore first(url, options);
        PostgresTestStore peer(url, postgres_test_options(true));
        auto peer_hooks             = std::make_shared<detail::PublicationTestHooks>();
        peer_hooks->skip_owner_lock = true;
        peer.store().set_publication_test_hooks(peer_hooks);

        auto mine = start_publication_for("run-race", digest('1'), digest('2'), budget(), 10);
        attach_initial_lineage(mine);
        int  fired = 0;
        auto hooks = std::make_shared<detail::PublicationTestHooks>();
        hooks->after_reads = [&] {
            if (fired++ != 0) return;
            EXPECT_EQ(peer.compare_publish("owner-a", {}, 1, mine), ProgramTransitionPublishResult::Published);
        };
        first.store().set_publication_test_hooks(hooks);
        // The peer published the same bytes: decided again, the publication is already there; not decided again,
        // the lost race is a Conflict.
        EXPECT_EQ(first.compare_publish("owner-a", {}, 1, mine),
                  replans == 0 ? ProgramTransitionPublishResult::Conflict
                               : ProgramTransitionPublishResult::AlreadyPresent);
        EXPECT_EQ(fired, static_cast<int>(replans) + 1);
    }
}

// The number of rows `sql` counts for the server processes `pids` (its one parameter is their comma-separated list),
// read on a connection of its own.
std::size_t postgres_count_for_pids(const char* url, const char* sql, const std::vector<int>& pids) {
    std::string list;
    for (const int pid : pids) list += (list.empty() ? "" : ",") + std::to_string(pid);
    std::unique_ptr<PGconn, decltype(&PQfinish)> connection(PQconnectdb(url), PQfinish);
    if (!connection || PQstatus(connection.get()) != CONNECTION_OK)
        throw std::runtime_error("PostgreSQL monitor connection failed");
    const char*                                   values[] = {list.c_str()};
    std::unique_ptr<PGresult, decltype(&PQclear)> result(
        PQexecParams(connection.get(), sql, 1, nullptr, values, nullptr, nullptr, 0), PQclear);
    if (PQresultStatus(result.get()) != PGRES_TUPLES_OK) throw std::runtime_error("PostgreSQL monitor query failed");
    return static_cast<std::size_t>(std::stoull(PQgetvalue(result.get(), 0, 0)));
}
// The locks (row, table, transaction id and advisory) the server processes `pids` hold.
std::size_t postgres_locks_held_by(const char* url, const std::vector<int>& pids) {
    return postgres_count_for_pids(url,
                                   "SELECT count(*) FROM pg_locks WHERE granted "
                                   "AND locktype IN ('relation', 'tuple', 'transactionid', 'advisory') "
                                   "AND pid = ANY(string_to_array($1, ',')::int[])",
                                   pids);
}
// How many of the server processes `pids` are not idle.
std::size_t postgres_not_idle(const char* url, const std::vector<int>& pids) {
    return postgres_count_for_pids(url,
                                   "SELECT count(*) FROM pg_stat_activity WHERE state <> 'idle' "
                                   "AND pid = ANY(string_to_array($1, ',')::int[])",
                                   pids);
}

// A pipeline that does not leave pipeline mode resets the store's connection: neither an open transaction nor locks
// survive on the server, and the store's next call runs on a clean connection out of pipeline mode.
TEST(ProgramTransitionStoreTest, PostgreSQLPipelineLeaveFailureResetsConnectionAndEndsTransaction) {
#ifndef LIBPQ_HAS_PIPELINING
    GTEST_SKIP() << "libpq built without pipeline mode";
#else
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    if (!neograph::program::detail::pipeline_mode_supported()) GTEST_SKIP() << "libpq has no pipeline mode";
    reset_postgres_transition_schema(url);
    PostgresTestStore store(url, postgres_test_options(true));

    const auto leaf = leaf_run("run-pipeline-leave");
    auto       done = javascript_command_publication(leaf.command, javascript_command_entry(2, true), 30);
    attach_same_generation_lineage(done, *leaf.command.run_lineage);
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, leaf.start), ProgramTransitionPublishResult::Published);
    const auto initial_pids = store.store().connection_backend_pids();
    ASSERT_EQ(initial_pids.size(), 1U);
    const int first_pid = initial_pids.front();

    std::size_t locks_before_reset    = 0;
    std::size_t not_idle_before_reset = 0;
    auto        hooks                 = std::make_shared<detail::PublicationTestHooks>();
    hooks->fail_pipeline_leave        = true;
    hooks->after_reads                = [&] {
        locks_before_reset    = postgres_locks_held_by(url, {first_pid});
        not_idle_before_reset = postgres_not_idle(url, {first_pid});
    };
    store.store().set_publication_test_hooks(hooks);
    // The read pipeline locks the run's rows in a transaction and leaves the connection in pipeline mode; the expected
    // head does not match, and ending the read transaction with PQexec fails in pipeline mode, so the call unwinds
    // through the transaction's cleanup.
    EXPECT_THROW((void)store.compare_publish("owner-a", digest('9'), 1, leaf.command), std::runtime_error);
    hooks->after_reads = nullptr;
    EXPECT_FALSE(hooks->fail_pipeline_leave);
    EXPECT_GT(locks_before_reset, 0U);
    EXPECT_EQ(not_idle_before_reset, 1U);

    const auto pids_after_read_leave_failure = store.store().connection_backend_pids();
    ASSERT_EQ(pids_after_read_leave_failure.size(), 1U);
    const int second_pid = pids_after_read_leave_failure.front();
    EXPECT_NE(second_pid, first_pid) << "the connection that stayed in pipeline mode was reset";
    EXPECT_EQ(postgres_locks_held_by(url, pids_after_read_leave_failure), 0U);
    EXPECT_EQ(postgres_not_idle(url, pids_after_read_leave_failure), 0U);

    // The store's next calls run on the reset connection, and no lock of the old session blocks an update of the run.
    ASSERT_TRUE(store.load("owner-a", "run-pipeline-leave").has_value());
    EXPECT_EQ(store.compare_publish("owner-a", leaf.start.journal_record.id, 1, leaf.command),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.store().connection_backend_pids().front(), second_pid);

    // A write pipeline whose COMMIT the server answered as a commit, but that stays in pipeline mode, is reset as well,
    // and its publication is stored.
    hooks->before_commit = [&] { hooks->fail_pipeline_leave = true; };
    EXPECT_EQ(store.compare_publish("owner-a", leaf.command.journal_record.id, 1, done),
              ProgramTransitionPublishResult::Published);
    hooks->before_commit = nullptr;
    EXPECT_FALSE(hooks->fail_pipeline_leave);
    const auto pids_after_write_leave_failure = store.store().connection_backend_pids();
    ASSERT_EQ(pids_after_write_leave_failure.size(), 1U);
    const int third_pid = pids_after_write_leave_failure.front();
    EXPECT_NE(third_pid, second_pid);
    EXPECT_EQ(postgres_locks_held_by(url, pids_after_write_leave_failure), 0U);
    EXPECT_EQ(postgres_not_idle(url, pids_after_write_leave_failure), 0U);

    const auto loaded = store.load("owner-a", "run-pipeline-leave");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->id(), done.run_record.id());
    const auto latest = store.latest("owner-a", "run-pipeline-leave");
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, done.journal_record.id);
    EXPECT_EQ(store.load_javascript_commands("owner-a", "run-pipeline-leave").size(), 2U);
    EXPECT_EQ(store.store().connection_backend_pids().front(), third_pid);
#endif
}

namespace {
void shutdown_postgres_socket(int socket) {
#ifdef _WIN32
    EXPECT_EQ(::shutdown(static_cast<SOCKET>(socket), SD_BOTH), 0);
#else
    EXPECT_EQ(::shutdown(socket, SHUT_RDWR), 0);
#endif
}
}  // namespace

// A session terminated before COMMIT arrives is fenced and checked on a new session: the validator returns Proceed,
// the publication throws an exception that is not ProgramTransitionOutcomeUnknown, nothing of it is stored, and the
// next publication on the same store succeeds.
TEST(ProgramTransitionStoreTest, PostgreSQLConnectionLostBeforeCommitArrivedThrowsAndNextPublicationSucceeds) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    for (const auto& path : POSTGRES_PATHS) {
        if (path.batched && path.pipeline && !neograph::program::detail::pipeline_mode_supported()) continue;
        SCOPED_TRACE(path.name);
        reset_postgres_transition_schema(url);
        PostgresTestStore store(url, postgres_path_options(path));
        const auto        leaf = leaf_run("run-lost-before-commit");
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, leaf.start), ProgramTransitionPublishResult::Published);
        const auto pids = store.store().connection_backend_pids();
        ASSERT_EQ(pids.size(), 1U);
        const int store_pid = pids.front();

        auto hooks           = std::make_shared<detail::PublicationTestHooks>();
        hooks->before_commit = [&] {
            neograph::program::test_support::detail::postgres_execute(
                url, "SELECT pg_terminate_backend(" + std::to_string(store_pid) + ")");
        };
        store.store().set_publication_test_hooks(hooks);
        bool threw_not_committed = false;
        try {
            (void)store.compare_publish("owner-a", leaf.start.journal_record.id, 1, leaf.command);
            FAIL() << "expected publication to throw when its session is terminated before COMMIT";
        } catch (const ProgramTransitionOutcomeUnknown& error) {
            FAIL() << "unexpected ProgramTransitionOutcomeUnknown: " << error.what();
        } catch (const std::exception&) {
            threw_not_committed = true;
        }
        EXPECT_TRUE(threw_not_committed);
        hooks->before_commit = nullptr;

        EXPECT_EQ(store.load("owner-a", "run-lost-before-commit")->id(), leaf.start.run_record.id());
        EXPECT_EQ(store.latest("owner-a", "run-lost-before-commit")->id, leaf.start.journal_record.id);
        EXPECT_TRUE(store.load_javascript_commands("owner-a", "run-lost-before-commit").empty());
        EXPECT_EQ(store.load_run_lineage("owner-a", "run-lost-before-commit")->id(), leaf.start.run_lineage->id());

        EXPECT_EQ(store.compare_publish("owner-a", leaf.start.journal_record.id, 1, leaf.command),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.latest("owner-a", "run-lost-before-commit")->id, leaf.command.journal_record.id);
        EXPECT_EQ(store.load_javascript_commands("owner-a", "run-lost-before-commit").size(), 1U);
    }
}

// When the connection is lost after the server committed the publication and before the COMMIT answer was read, the
// outcome check on a new session finds AlreadyPresent and returns Published.
TEST(ProgramTransitionStoreTest, PostgreSQLConnectionLostAfterCommitAppliedReturnsPublished) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    for (const auto& path : POSTGRES_PATHS) {
        if (path.batched && path.pipeline && !neograph::program::detail::pipeline_mode_supported()) continue;
        SCOPED_TRACE(path.name);
        reset_postgres_transition_schema(url);
        PostgresTestStore store(url, postgres_path_options(path));
        const auto        leaf = leaf_run("run-lost-after-commit");
        auto              done = javascript_command_publication(leaf.command, javascript_command_entry(2, true), 30);
        attach_same_generation_lineage(done, *leaf.command.run_lineage);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, leaf.start), ProgramTransitionPublishResult::Published);

        auto hooks        = std::make_shared<detail::PublicationTestHooks>();
        hooks->after_send = [&](int socket) {
            neograph::program::test_support::detail::postgres_execute(
                url, "BEGIN; SELECT pg_advisory_xact_lock(hashtextextended('owner-a', 0)); COMMIT");
            shutdown_postgres_socket(socket);
        };
        store.store().set_publication_test_hooks(hooks);
        EXPECT_EQ(store.compare_publish("owner-a", leaf.start.journal_record.id, 1, leaf.command),
                  ProgramTransitionPublishResult::Published);
        hooks->after_send = nullptr;

        EXPECT_EQ(store.load("owner-a", "run-lost-after-commit")->id(), leaf.command.run_record.id());
        EXPECT_EQ(store.latest("owner-a", "run-lost-after-commit")->id, leaf.command.journal_record.id);
        EXPECT_EQ(store.load_javascript_commands("owner-a", "run-lost-after-commit").size(), 1U);
        EXPECT_EQ(store.load_run_lineage("owner-a", "run-lost-after-commit")->id(), leaf.command.run_lineage->id());
        const auto hint = store.store().own_head_hint("owner-a", "run-lost-after-commit");
        ASSERT_TRUE(hint.has_value());
        EXPECT_EQ(hint->journal_record.id, leaf.command.journal_record.id);

        EXPECT_EQ(store.compare_publish("owner-a", leaf.command.journal_record.id, 1, done),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.latest("owner-a", "run-lost-after-commit")->id, done.journal_record.id);
        EXPECT_EQ(store.load_javascript_commands("owner-a", "run-lost-after-commit").size(), 2U);
    }
}

// When the old session is still running its writes while the connection is lost, the outcome check terminates it by
// pid and backend_start and waits on the owner lock before reading stored state, so the old session cannot commit
// after the check decided.
TEST(ProgramTransitionStoreTest, PostgreSQLOutcomeCheckFencesOldSessionStillRunning) {
#ifndef LIBPQ_HAS_PIPELINING
    GTEST_SKIP() << "libpq built without pipeline mode";
#else
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    if (!neograph::program::detail::pipeline_mode_supported()) GTEST_SKIP() << "libpq has no pipeline mode";
    reset_postgres_transition_schema(url);
    PostgresTestStore store(url, postgres_test_options(true));
    const auto        leaf = leaf_run("run-still-running");
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, leaf.start), ProgramTransitionPublishResult::Published);

    std::unique_ptr<PGconn, decltype(&PQfinish)> blocker(PQconnectdb(url), PQfinish);
    ASSERT_NE(blocker.get(), nullptr);
    ASSERT_EQ(PQstatus(blocker.get()), CONNECTION_OK);
    const auto exec_blocker = [&](const char* sql) {
        std::unique_ptr<PGresult, decltype(&PQclear)> res(PQexec(blocker.get(), sql), PQclear);
        ASSERT_TRUE(res && (PQresultStatus(res.get()) == PGRES_COMMAND_OK ||
                            PQresultStatus(res.get()) == PGRES_TUPLES_OK))
            << (blocker ? PQerrorMessage(blocker.get()) : "");
    };
    exec_blocker("SELECT pg_advisory_lock(hashtextextended('neograph-recheck-fence-lock', 0))");

    auto hooks                    = std::make_shared<detail::PublicationTestHooks>();
    hooks->extra_write_statements = {"SELECT pg_advisory_xact_lock(hashtextextended('neograph-recheck-fence-lock', 0))"};
    hooks->after_send             = [&](int socket) { shutdown_postgres_socket(socket); };
    store.store().set_publication_test_hooks(hooks);

    std::optional<ProgramTransitionPublishResult> published;
    bool                                          threw_not_committed = false;
    try {
        published = store.compare_publish("owner-a", leaf.start.journal_record.id, 1, leaf.command);
    } catch (const ProgramTransitionOutcomeUnknown& error) {
        exec_blocker("SELECT pg_advisory_unlock(hashtextextended('neograph-recheck-fence-lock', 0))");
        FAIL() << "unexpected ProgramTransitionOutcomeUnknown: " << error.what();
    } catch (const std::exception&) {
        threw_not_committed = true;
    }
    hooks->extra_write_statements.clear();
    hooks->after_send = nullptr;

    // Release K and wait on the owner lock so an unfenced old session that was still holding the owner lock finishes
    // whatever buffered statements it had before the stored state is inspected.
    exec_blocker("SELECT pg_advisory_unlock(hashtextextended('neograph-recheck-fence-lock', 0))");
    exec_blocker("BEGIN; SELECT pg_advisory_xact_lock(hashtextextended('owner-a', 0)); COMMIT");

    if (published) {
        EXPECT_EQ(*published, ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.load("owner-a", "run-still-running")->id(), leaf.command.run_record.id());
        EXPECT_EQ(store.latest("owner-a", "run-still-running")->id, leaf.command.journal_record.id);
        EXPECT_EQ(store.load_javascript_commands("owner-a", "run-still-running").size(), 1U);
    } else {
        EXPECT_TRUE(threw_not_committed);
        EXPECT_EQ(store.load("owner-a", "run-still-running")->id(), leaf.start.run_record.id());
        EXPECT_EQ(store.latest("owner-a", "run-still-running")->id, leaf.start.journal_record.id);
        EXPECT_TRUE(store.load_javascript_commands("owner-a", "run-still-running").empty());
        EXPECT_EQ(store.load_run_lineage("owner-a", "run-still-running")->id(), leaf.start.run_lineage->id());
    }
#endif
}

// When the connection is lost after COMMIT was sent and the outcome check cannot fence the old session (unknown
// session identity or a refused terminate statement), the store throws ProgramTransitionOutcomeUnknown; clearing the
// fault on the same store lets the check classify Published and Conflict verdicts through the validator.
TEST(ProgramTransitionStoreTest, PostgreSQLOutcomeCheckThrowsOutcomeUnknownWhenItCannotDecide) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    for (const auto& path : POSTGRES_PATHS) {
        if (path.batched && path.pipeline && !neograph::program::detail::pipeline_mode_supported()) continue;
        for (const bool refuse_terminate : {false, true}) {
            SCOPED_TRACE(std::string(path.name) + (refuse_terminate ? ", refused terminate" : ", unknown identity"));
            reset_postgres_transition_schema(url);
            PostgresTestStore store(url, postgres_path_options(path));
            PostgresTestStore peer(url, postgres_path_options(path));
            const auto        leaf = leaf_run("run-outcome-unknown");
            ASSERT_EQ(store.compare_publish("owner-a", {}, 1, leaf.start), ProgramTransitionPublishResult::Published);

            auto hooks                      = std::make_shared<detail::PublicationTestHooks>();
            hooks->unknown_session_identity = !refuse_terminate;
            hooks->fail_recheck_terminate   = refuse_terminate;
            hooks->after_send               = [&](int socket) { shutdown_postgres_socket(socket); };
            store.store().set_publication_test_hooks(hooks);
            EXPECT_THROW((void)store.compare_publish("owner-a", leaf.start.journal_record.id, 1, leaf.command),
                         ProgramTransitionOutcomeUnknown);
            neograph::program::test_support::detail::postgres_execute(
                url, "BEGIN; SELECT pg_advisory_xact_lock(hashtextextended('owner-a', 0)); COMMIT");

            // Clearing the fault on the same store lets the outcome check run the validator and return Conflict when a
            // peer published a competing transition after the old session was terminated.
            hooks->unknown_session_identity = false;
            hooks->fail_recheck_terminate   = false;
            hooks->after_send               = nullptr;
            const auto recovered            = leaf_run("run-outcome-recovered");
            ASSERT_EQ(store.compare_publish("owner-a", {}, 1, recovered.start),
                      ProgramTransitionPublishResult::Published);
            auto competing = javascript_command_publication(
                recovered.start, javascript_command_entry(1, false), 21);
            attach_same_generation_lineage(competing, *recovered.start.run_lineage);
            const int store_pid  = store.store().connection_backend_pids().front();
            hooks->before_commit = [&] {
                neograph::program::test_support::detail::postgres_execute(
                    url, "SELECT pg_terminate_backend(" + std::to_string(store_pid) + ")");
                EXPECT_EQ(peer.compare_publish("owner-a", recovered.start.journal_record.id, 1, competing),
                          ProgramTransitionPublishResult::Published);
            };
            EXPECT_EQ(store.compare_publish("owner-a", recovered.start.journal_record.id, 1, recovered.command),
                      ProgramTransitionPublishResult::Conflict);
            hooks->before_commit = nullptr;
        }
    }
}

// A send or flush failure after the batch or statement containing COMMIT began to be sent, while libpq still reports
// CONNECTION_OK, runs the outcome check: it returns Published when the server committed, and fences an uncommitted
// session and throws when it did not.
TEST(ProgramTransitionStoreTest, PostgreSQLCommitSendFailureWithConnectionOkRunsOutcomeCheck) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    for (const auto& path : POSTGRES_PATHS) {
        if (path.batched && path.pipeline && !neograph::program::detail::pipeline_mode_supported()) continue;
        SCOPED_TRACE(path.name);
        reset_postgres_transition_schema(url);
        PostgresTestStore store(url, postgres_path_options(path));
        const auto        leaf = leaf_run("run-commit-send-failure");
        auto              done = javascript_command_publication(leaf.command, javascript_command_entry(2, true), 30);
        attach_same_generation_lineage(done, *leaf.command.run_lineage);
        ASSERT_EQ(store.compare_publish("owner-a", {}, 1, leaf.start), ProgramTransitionPublishResult::Published);

        auto hooks              = std::make_shared<detail::PublicationTestHooks>();
        hooks->fail_commit_send = true;
        hooks->after_send       = [&](int) {
            neograph::program::test_support::detail::postgres_execute(
                url, "BEGIN; SELECT pg_advisory_xact_lock(hashtextextended('owner-a', 0)); COMMIT");
        };
        store.store().set_publication_test_hooks(hooks);
        EXPECT_EQ(store.compare_publish("owner-a", leaf.start.journal_record.id, 1, leaf.command),
                  ProgramTransitionPublishResult::Published);
        hooks->fail_commit_send = false;
        hooks->after_send       = nullptr;

        EXPECT_EQ(store.load("owner-a", "run-commit-send-failure")->id(), leaf.command.run_record.id());
        EXPECT_EQ(store.latest("owner-a", "run-commit-send-failure")->id, leaf.command.journal_record.id);
        EXPECT_EQ(store.load_javascript_commands("owner-a", "run-commit-send-failure").size(), 1U);
        const auto hint = store.store().own_head_hint("owner-a", "run-commit-send-failure");
        ASSERT_TRUE(hint.has_value());
        EXPECT_EQ(hint->journal_record.id, leaf.command.journal_record.id);

        std::unique_ptr<PGconn, decltype(&PQfinish)> blocker(PQconnectdb(url), PQfinish);
        ASSERT_NE(blocker.get(), nullptr);
        ASSERT_EQ(PQstatus(blocker.get()), CONNECTION_OK);
        const auto exec_blocker = [&](const char* sql) {
            std::unique_ptr<PGresult, decltype(&PQclear)> res(PQexec(blocker.get(), sql), PQclear);
            ASSERT_TRUE(res && (PQresultStatus(res.get()) == PGRES_COMMAND_OK ||
                                PQresultStatus(res.get()) == PGRES_TUPLES_OK))
                << (blocker ? PQerrorMessage(blocker.get()) : "");
        };
        if (path.batched && path.pipeline) {
            exec_blocker("SELECT pg_advisory_lock(hashtextextended('neograph-recheck-fence-lock', 0))");
            hooks->extra_write_statements = {
                "SELECT pg_advisory_xact_lock(hashtextextended('neograph-recheck-fence-lock', 0))"};
        }
        hooks->fail_commit_send  = true;
        bool threw_not_committed = false;
        try {
            (void)store.compare_publish("owner-a", leaf.command.journal_record.id, 1, done);
            FAIL() << "expected publication to throw when old session was fenced before COMMIT";
        } catch (const ProgramTransitionOutcomeUnknown& error) {
            if (path.batched && path.pipeline)
                exec_blocker("SELECT pg_advisory_unlock(hashtextextended('neograph-recheck-fence-lock', 0))");
            FAIL() << "unexpected ProgramTransitionOutcomeUnknown: " << error.what();
        } catch (const std::runtime_error&) {
            threw_not_committed = true;
        }
        hooks->extra_write_statements.clear();
        hooks->fail_commit_send = false;
        if (path.batched && path.pipeline)
            exec_blocker("SELECT pg_advisory_unlock(hashtextextended('neograph-recheck-fence-lock', 0))");
        exec_blocker("BEGIN; SELECT pg_advisory_xact_lock(hashtextextended('owner-a', 0)); COMMIT");
        EXPECT_TRUE(threw_not_committed);
        EXPECT_EQ(store.latest("owner-a", "run-commit-send-failure")->id, leaf.command.journal_record.id);
        EXPECT_EQ(store.load_javascript_commands("owner-a", "run-commit-send-failure").size(), 1U);

        EXPECT_EQ(store.compare_publish("owner-a", leaf.command.journal_record.id, 1, done),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.latest("owner-a", "run-commit-send-failure")->id, done.journal_record.id);
        EXPECT_EQ(store.load_javascript_commands("owner-a", "run-commit-send-failure").size(), 2U);
    }
}
#endif

namespace {
// A final publication of a replaced generation (its run id differs from its logical run id, and invocation.parent_run_id
// is the logical run id) whose child relation names the run's own logical run id as the parent, and the start it
// follows.
struct SelfParentPublications {
    ProgramTransitionPublication start;
    ProgramTransitionPublication terminal;
};
SelfParentPublications self_parent_publications() {
    auto start = relation_child_start("child-gen-2");
    attach_initial_lineage(start);
    auto start_data           = copy_run_record_data(start.run_record);
    start_data.logical_run_id = "run-1";
    start.run_record          = ProgramRunRecord::create(std::move(start_data));

    auto terminal = relation_child_terminal(start, "child-gen-2");
    attach_same_generation_lineage(terminal, *start.run_lineage);
    auto self_relation                = relation_child_after(relation_child("run-1"), ProgramChildState::Completed);
    self_relation.terminal_generation = 2;
    self_relation.terminal_result     = terminal.run_record.terminal_result();
    ProgramChildRelationPart part;
    part.completion          = ProgramChildRelationCompletion{"run-1", 1, std::nullopt, self_relation};
    terminal.child_relations = part;
    return {std::move(start), std::move(terminal)};
}
}  // namespace

// A child relation that names the run itself as its parent is refused: a store would otherwise plan two changes of one
// relation head for the publication.
TEST(ProgramTransitionStoreTest, SelfParentRelationInFinalPublicationIsRefused) {
    namespace transition = neograph::program::detail::transition;
    auto [start, terminal] = self_parent_publications();

    try {
        (void)terminal.serialize_canonical();
        FAIL() << "expected serialize_canonical to refuse a child relation that names the run itself as parent";
    } catch (const std::invalid_argument& error) {
        EXPECT_EQ(std::string_view(error.what()), "Program child relation cannot name the run itself as its parent");
    }

    terminal.run_lineage.reset();
    auto terminal_without_relation = terminal;
    terminal_without_relation.child_relations.reset();
    {
        CountingTransitionReads    baseline_reads;
        const auto                 head = transition::CurrentHead{start.run_record, start.journal_record, {}, "stored-start"};
        transition::TransitionPlan baseline_plan;
        EXPECT_EQ(transition::validate_transition(
                      {"owner-a", start.journal_record.id, 1, terminal_without_relation, "terminal-bytes"}, &head,
                      nullptr, baseline_reads, baseline_plan),
                  transition::TransitionVerdict::Proceed);
    }
    CountingTransitionReads    reads;
    const auto                 head = transition::CurrentHead{start.run_record, start.journal_record, {}, "stored-start"};
    transition::TransitionPlan plan;
    EXPECT_EQ(transition::validate_transition({"owner-a", start.journal_record.id, 1, terminal, "terminal-bytes"}, &head,
                                              nullptr, reads, plan),
              transition::TransitionVerdict::Conflict);
    EXPECT_EQ(reads.relation_head_reads, 0U);
    EXPECT_FALSE(plan.relation_head.has_value());
    EXPECT_FALSE(plan.closed_relation_head.has_value());

    // A spawn that names the run's own logical run id as the parent is refused the same way.
    auto self_spawn = start;
    attach_same_generation_lineage(self_spawn, *start.run_lineage);
    ProgramChildRelationPart spawn_part;
    spawn_part.spawn           = ProgramChildRelationSpawn{"run-1", 1, relation_child("child-gen-2")};
    self_spawn.child_relations = spawn_part;
    try {
        (void)self_spawn.serialize_canonical();
        FAIL() << "expected serialize_canonical to refuse a child spawn that names the run itself as parent";
    } catch (const std::invalid_argument& error) {
        EXPECT_EQ(std::string_view(error.what()), "Program child relation cannot name the run itself as its parent");
    }
    self_spawn.run_lineage.reset();
    CountingTransitionReads    spawn_reads;
    transition::TransitionPlan spawn_plan;
    EXPECT_EQ(transition::validate_transition({"owner-a", {}, 1, self_spawn, "spawn-bytes"}, nullptr, nullptr,
                                              spawn_reads, spawn_plan),
              transition::TransitionVerdict::Conflict);
    EXPECT_EQ(spawn_reads.relation_head_reads, 0U);
    EXPECT_FALSE(spawn_plan.relation_head.has_value());
}

#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
// The PostgreSQL store refuses a self-parent child relation as a Conflict before it sends any statement. (The
// publication is otherwise well formed: without the refusal it would open a transaction.)
TEST(ProgramTransitionStoreTest, PostgreSQLRefusesASelfParentRelationBeforeAnyStatement) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
    auto [start, terminal] = self_parent_publications();
    reset_postgres_transition_schema(url);
    PostgresTestStore store(url, postgres_test_options(true));
    const auto        statements_before = store.store().statements_sent();
    EXPECT_EQ(store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(store.store().statements_sent(), statements_before) << "refused before any statement is sent";
}
#endif

// ---------------------------------------------------------------------------
// The context-chain check and the hook-head fold every transition store shares (transition_history_fold.h). They
// take typed records in append order.
// ---------------------------------------------------------------------------
namespace {
namespace history_fold = neograph::program::detail::transition;

// Epochs 1..length of run-1, each naming the one before it.
std::vector<ProgramContextPublication> intact_context_chain(std::size_t length) {
    std::vector<ProgramContextPublication> chain;
    for (std::uint64_t sequence = 1; sequence <= length; ++sequence) {
        chain.push_back(context_publication(
            sequence, chain.empty() ? std::nullopt : std::optional<std::string>(chain.back().epoch.id())));
    }
    return chain;
}

// The pending hook head of three invocations of run-1, in invocation-id order.
std::array<neograph::HookOutboxEntry, 3> pending_hooks_in_id_order() {
    std::array<neograph::HookOutboxEntry, 3> hooks{pending_hook_outbox_entry('d'), pending_hook_outbox_entry('e'),
                                                   pending_hook_outbox_entry('f')};
    std::sort(hooks.begin(), hooks.end(), [](const auto& left, const auto& right) {
        return left.data().invocation.id() < right.data().invocation.id();
    });
    return hooks;
}

// The head that follows a pending one: its one fenced attempt, leased up to the deadline.
neograph::HookOutboxEntry dispatched_hook_of(const neograph::HookOutboxEntry& pending) {
    auto data             = pending.data();
    data.state            = neograph::HookExecutionState::Dispatched;
    data.attempt_count    = pending.data().attempt_count + 1;
    data.fencing_token    = pending.data().fencing_token + 1;
    data.lease_expires_at = data.deadline;
    return neograph::HookOutboxEntry::create(std::move(data));
}

std::vector<std::string> ids_of(const std::vector<neograph::HookOutboxEntry>& heads) {
    std::vector<std::string> ids;
    for (const auto& head : heads) ids.push_back(head.id());
    return ids;
}
}  // namespace

TEST(ProgramTransitionHistoryFoldTest, ContextChainOfNoEpochsOneEpochAndSeveralIsIntact) {
    for (const std::size_t length : {0U, 1U, 2U, 5U})
        EXPECT_TRUE(history_fold::context_chain_is_intact(intact_context_chain(length))) << length;
}

// An epoch cannot be built with sequence 1 and a predecessor, or with a later sequence and none, so a chain that does
// not start at its first epoch starts at a later epoch that names one that is not stored.
TEST(ProgramTransitionHistoryFoldTest, ContextChainThatDoesNotStartAtItsFirstEpochIsBroken) {
    const auto second = context_publication(2, digest('e'));
    EXPECT_FALSE(history_fold::context_chain_is_intact({second}));
    const auto third = context_publication(3, second.epoch.id());
    EXPECT_FALSE(history_fold::context_chain_is_intact({second, third}));
}

TEST(ProgramTransitionHistoryFoldTest, ContextChainBrokenInTheMiddleIsRefused) {
    const auto chain = intact_context_chain(4);
    // The third epoch names an epoch that is not the second.
    EXPECT_FALSE(history_fold::context_chain_is_intact(
        {chain[0], chain[1], context_publication(3, digest('e')), chain[3]}));
    // The second epoch is missing.
    EXPECT_FALSE(history_fold::context_chain_is_intact({chain[0], chain[2], chain[3]}));
    // Two epochs are swapped.
    EXPECT_FALSE(history_fold::context_chain_is_intact({chain[0], chain[2], chain[1], chain[3]}));
}

TEST(ProgramTransitionHistoryFoldTest, ContextChainBrokenAtItsLastEpochIsRefused) {
    const auto chain = intact_context_chain(3);
    // The last epoch names the first instead of the second.
    EXPECT_FALSE(history_fold::context_chain_is_intact(
        {chain[0], chain[1], context_publication(3, chain[0].epoch.id())}));
    // The last epoch is the second one again.
    EXPECT_FALSE(history_fold::context_chain_is_intact({chain[0], chain[1], chain[1]}));
}

// A claim to extend the predecessor's request prefix has to hold for every epoch of the chain.
TEST(ProgramTransitionHistoryFoldTest, ContextChainWithAnExtendsClaimThatDoesNotHoldIsBroken) {
    const auto skill   = context_skill("Verify before editing.");
    const auto first   = ordered_context_publication(1, std::nullopt, 3, {skill, context_note("reading 1")}, std::nullopt);
    const auto grown   = ordered_context_publication(2, first.epoch.id(), 5, {skill, context_note("reading 2")},
                                                     ContextPrefixClaim::Extends);
    const auto stalled = ordered_context_publication(2, first.epoch.id(), 3, {skill, context_note("reading 2")},
                                                     ContextPrefixClaim::Extends);
    EXPECT_TRUE(history_fold::context_chain_is_intact({first, grown}));
    EXPECT_FALSE(history_fold::context_chain_is_intact({first, stalled}));
}

TEST(ProgramTransitionHistoryFoldTest, HookHeadFoldOfNoEntriesHasNoHeads) {
    history_fold::HookHeadFold folded;
    EXPECT_TRUE(std::move(folded).heads().empty());
}

TEST(ProgramTransitionHistoryFoldTest, HookHeadFoldOfOneEntryHoldsIt) {
    const auto run     = start_publication().run_record;
    const auto pending = pending_hook_outbox_entry();
    history_fold::HookHeadFold folded;
    ASSERT_TRUE(folded.append_checked(pending, run));
    EXPECT_EQ(ids_of(std::move(folded).heads()), (std::vector<std::string>{pending.id()}));
}

TEST(ProgramTransitionHistoryFoldTest, HookHeadFoldKeepsTheLatestHeadOfEachInvocationInInvocationIdOrder) {
    const auto run                 = start_publication().run_record;
    const auto [low, middle, high] = pending_hooks_in_id_order();
    const auto high_dispatched     = dispatched_hook_of(high);
    const auto high_succeeded =
        hook_outbox_entry_with_state(high_dispatched, neograph::HookExecutionState::Succeeded);
    history_fold::HookHeadFold folded;
    // The highest id first, advanced twice between the others.
    for (const auto* entry : {&high, &middle, &high_dispatched, &low, &high_succeeded})
        ASSERT_TRUE(folded.append_checked(*entry, run));
    EXPECT_EQ(ids_of(std::move(folded).heads()),
              (std::vector<std::string>{low.id(), middle.id(), high_succeeded.id()}));
}

TEST(ProgramTransitionHistoryFoldTest, HookHeadFoldRefusesAnEntryThatDoesNotFollowItsHeadAndKeepsTheHead) {
    const auto run       = start_publication().run_record;
    const auto pending   = pending_hook_outbox_entry();
    const auto succeeded = hook_outbox_entry_with_state(pending, neograph::HookExecutionState::Succeeded);
    const auto dispatched = dispatched_hook_of(pending);
    history_fold::HookHeadFold folded;
    ASSERT_TRUE(folded.append_checked(pending, run));
    EXPECT_FALSE(folded.append_checked(succeeded, run));  // skips Dispatched
    EXPECT_FALSE(folded.append_checked(pending, run));    // the head again
    // Had a refused entry replaced the head, Succeeded would be terminal and Dispatched could not follow it.
    ASSERT_TRUE(folded.append_checked(dispatched, run));
    EXPECT_EQ(ids_of(std::move(folded).heads()), (std::vector<std::string>{dispatched.id()}));
}

// An invocation with no head yet takes any first entry that binds the run, whatever its state.
TEST(ProgramTransitionHistoryFoldTest, HookHeadFoldTakesAnyFirstEntryOfAnInvocation) {
    const auto run        = start_publication().run_record;
    const auto dispatched = dispatched_hook_of(pending_hook_outbox_entry());
    history_fold::HookHeadFold folded;
    ASSERT_TRUE(folded.append_checked(dispatched, run));
    EXPECT_EQ(ids_of(std::move(folded).heads()), (std::vector<std::string>{dispatched.id()}));
}

// An entry that does not bind the run is not a refusal the fold answers: what the validator throws propagates.
TEST(ProgramTransitionHistoryFoldTest, HookHeadFoldLetsAnEntryOfAnotherRunThrow) {
    const auto other_run = start_publication_for("run-2", digest('1'), digest('2'), budget(), 10).run_record;
    history_fold::HookHeadFold folded;
    EXPECT_THROW((void)folded.append_checked(pending_hook_outbox_entry(), other_run), std::invalid_argument);
}

TEST(ProgramTransitionHistoryFoldTest, HookHeadFoldStartedFromHeadsTakesTheLaterHeadOfAnInvocation) {
    const auto pending    = pending_hook_outbox_entry();
    const auto dispatched = dispatched_hook_of(pending);
    history_fold::HookHeadFold folded(std::vector<neograph::HookOutboxEntry>{pending, dispatched});
    EXPECT_EQ(ids_of(std::move(folded).heads()), (std::vector<std::string>{dispatched.id()}));
}

TEST(ProgramTransitionHistoryFoldTest, HookHeadsAfterAPublicationReplaceTheNamedHeadsAndKeepInvocationIdOrder) {
    const auto [low, middle, high] = pending_hooks_in_id_order();
    const std::vector<neograph::HookOutboxEntry> heads{low, high};
    EXPECT_EQ(ids_of(history_fold::hook_heads_after(heads, {})), ids_of(heads));

    const auto high_dispatched = dispatched_hook_of(high);
    EXPECT_EQ(ids_of(history_fold::hook_heads_after(heads, {high_dispatched, middle})),
              (std::vector<std::string>{low.id(), middle.id(), high_dispatched.id()}));

    // The merge does not check the step: the publication was validated before it reached the store.
    const auto high_succeeded = hook_outbox_entry_with_state(high, neograph::HookExecutionState::Succeeded);
    EXPECT_EQ(ids_of(history_fold::hook_heads_after(heads, {high_succeeded})),
              (std::vector<std::string>{low.id(), high_succeeded.id()}));
}

// The limits of a publication's text. Each record in it is checked when it is written; the publication nests them a level
// or more deeper and charges them together. The writer refuses a publication whose text the parser would refuse, so every
// store either refuses it before it writes anything, or stores one that it reads back and continues.
namespace {
json input_nested(std::size_t levels) {
    std::string text(levels, '[');
    text += "1";
    text += std::string(levels, ']');
    return json::parse(text, levels + 1);
}
json input_string(std::size_t length) { return json(std::string(length, 'a')); }
json input_members(std::size_t count) {
    std::string text = "[";
    for (std::size_t i = 0; i < count; ++i) text += i == 0 ? "1" : ",1";
    text += "]";
    return json::parse(text);
}

// The first publication of run-1, with a lineage, whose invocation carries `input`.
ProgramTransitionPublication start_with_input(const json& input) {
    auto journal = start_journal();
    auto data    = copy_run_record_data(start_run(journal));
    data.invocation.input = input;
    ProgramTransitionPublication publication{ProgramRunRecord::create(std::move(data)), journal,
                                             {event(1, ProgramEventKind::Started, ProgramStartedEvent{budget()})}, {}};
    attach_initial_lineage(publication);
    return publication;
}

struct InputShape {
    std::function<json(std::size_t)> make;
    std::size_t                      upper;  // a size the writer refuses
};

bool writer_accepts(const InputShape& shape, std::size_t size) {
    try {
        (void)start_with_input(shape.make(size)).serialize_canonical();
        return true;
    } catch (const std::invalid_argument&) {
        return false;
    }
}

// The largest size of `shape` whose publication the writer accepts.
std::size_t largest_accepted(const InputShape& shape) {
    std::size_t low = 1, high = shape.upper;
    if (!writer_accepts(shape, low) || writer_accepts(shape, high)) throw std::logic_error("the shape has no bound");
    while (high - low > 1) {
        const std::size_t middle = low + (high - low) / 2;
        (writer_accepts(shape, middle) ? low : high) = middle;
    }
    return low;
}

const InputShape& nesting_shape() {
    static const InputShape shape{input_nested, 2 * neograph::detail::MAX_JSON_DEPTH};
    return shape;
}
const InputShape& string_shape() {
    static const InputShape shape{input_string, neograph::detail::MAX_JSON_BYTES};
    return shape;
}
const InputShape& members_shape() {
    static const InputShape shape{input_members, neograph::detail::MAX_JSON_BYTES / 8};
    return shape;
}
std::size_t deepest_nesting() {
    static const std::size_t size = largest_accepted(nesting_shape());
    return size;
}
std::size_t longest_string() {
    static const std::size_t size = largest_accepted(string_shape());
    return size;
}
std::size_t most_members() {
    static const std::size_t size = largest_accepted(members_shape());
    return size;
}

using neograph::detail::JsonLimit;
using neograph::program::test_support::StoreBackend;

// The one place that reads a thrown limit: a publication over a stored document's limits raises
// neograph::detail::JsonLimitExceeded, carried out of the store unchanged, and the limit it names is read from the
// typed value, never from the message text.
template <class Fn>
void expect_limit_throw(JsonLimit expected, Fn&& fn) {
    try {
        fn();
        ADD_FAILURE() << "expected a JsonLimitExceeded";
    } catch (const neograph::detail::JsonLimitExceeded& limit) {
        EXPECT_EQ(limit.limit(), expected);
    } catch (const std::exception& error) {
        ADD_FAILURE() << "expected a JsonLimitExceeded, caught: " << error.what();
    }
}

class ProgramTransitionTextLimits : public ProgramTransitionStoreConformance {
protected:
    // The publication is stored, read back before and after a restart, and the run continues.
    void expect_stored_and_continued(const ProgramTransitionPublication& start) {
        const auto text = start.serialize_canonical();
        EXPECT_EQ(ProgramTransitionPublication::parse(text).serialize_canonical(), text);
        ASSERT_EQ(primary_store().compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
        auto second = next_publication_with_fences(start, 1, 1);
        attach_same_generation_lineage(second, *start.run_lineage);
        EXPECT_EQ(primary_store().compare_publish("owner-a", start.journal_record.id, 1, second),
                  ProgramTransitionPublishResult::Published);
        for (int pass = 0; pass < 2; ++pass) {
            SCOPED_TRACE(pass == 0 ? "before a restart" : "after a restart");
            const auto run = primary_store().load("owner-a", "run-1");
            ASSERT_TRUE(run.has_value());
            EXPECT_EQ(run->id(), second.run_record.id());
            const auto latest = primary_store().latest("owner-a", "run-1");
            ASSERT_TRUE(latest.has_value());
            EXPECT_EQ(latest->id, second.journal_record.id);
            const auto initial =
                primary_store().load_generation_initial_publication("owner-a", start.run_lineage->lineage_id(), 1);
            ASSERT_TRUE(initial.has_value());
            EXPECT_EQ(initial->serialize_canonical(), text);
            restart_store();
        }
    }
    // The first publication of a run is over the limit: its text raises the typed limit, the store raises the same
    // limit instead of a Conflict, and nothing is stored.
    void expect_first_publication_refused(const ProgramTransitionPublication& over, JsonLimit limit) {
        expect_limit_throw(limit, [&] { (void)over.serialize_canonical(); });
        expect_limit_throw(limit, [&] { (void)primary_store().compare_publish("owner-a", {}, 1, over); });
        EXPECT_FALSE(primary_store().load("owner-a", "run-1").has_value());
        EXPECT_FALSE(primary_store().latest("owner-a", "run-1").has_value());
    }
};

INSTANTIATE_TEST_SUITE_P(
    Backends, ProgramTransitionTextLimits,
    ::testing::ValuesIn(neograph::program::test_support::transition_store_cases()),
    [](const ::testing::TestParamInfo<StoreCase>& info) {
        return neograph::program::test_support::case_name(info.param);
    });
}  // namespace

// Every store: the depth shape, accepted at the boundary and refused one level deeper.
TEST_P(ProgramTransitionTextLimits, TheDeepestInputTheWriterAcceptsIsStoredReadBackAndContinued) {
    expect_stored_and_continued(start_with_input(input_nested(deepest_nesting())));
}
TEST_P(ProgramTransitionTextLimits, AnInputOneLevelDeeperIsRefusedAsTheTypedLimit) {
    expect_first_publication_refused(start_with_input(input_nested(deepest_nesting() + 1)), JsonLimit::Depth);
}
// Every store: a run exists, and its later publication is over the limit: the store raises the typed limit, the stored
// run is unchanged (still its start, not terminal), and the head does not move.
TEST_P(ProgramTransitionTextLimits, ALaterPublicationOverTheLimitLeavesTheRunUnchanged) {
    auto start = start_with_input(input_nested(deepest_nesting()));
    ASSERT_EQ(primary_store().compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    const auto over = start_with_input(input_nested(deepest_nesting() + 1));
    expect_limit_throw(JsonLimit::Depth,
                       [&] { (void)primary_store().compare_publish("owner-a", start.journal_record.id, 1, over); });
    const auto run = primary_store().load("owner-a", "run-1");
    ASSERT_TRUE(run.has_value());
    EXPECT_EQ(run->id(), start.run_record.id());
    EXPECT_FALSE(run->terminal_result().has_value());
    const auto latest = primary_store().latest("owner-a", "run-1");
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, start.journal_record.id);
}

// Every store: a publication whose records each fit, but which carries the same content in two of its parts (the run's
// input and a command's arguments) so that its assembled text exceeds the byte limit, is refused with the typed byte
// limit, never a Conflict, and nothing is stored.
TEST_P(ProgramTransitionTextLimits, APublicationWhosePartsTogetherExceedTheByteLimitIsRefusedAsTheTypedLimit) {
    const auto half = input_string(neograph::detail::MAX_JSON_BYTES / 2 + 1);
    auto       over = start_with_input(half);
    over.commands   = {ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        1, digest('2'), 1, JavaScriptCommand::call_core("journal:store", "main", half), digest('8'), std::nullopt})};
    ASSERT_LT(over.run_record.serialize_canonical().size(), neograph::detail::MAX_JSON_BYTES);
    ASSERT_LT(over.commands.front().serialize_canonical().size(), neograph::detail::MAX_JSON_BYTES);
    expect_first_publication_refused(over, JsonLimit::Bytes);
}

// One store: the 16 MiB shapes, a long string and many small members, accepted at the boundary and refused one over.
TEST_P(ProgramTransitionTextLimits, TheLongestStringTheWriterAcceptsIsStoredReadBackAndContinued) {
    if (GetParam().backend != StoreBackend::InMemory)
        GTEST_SKIP() << "the 16 MiB round trip runs on one store; every store runs the depth shape";
    expect_stored_and_continued(start_with_input(input_string(longest_string())));
}
TEST_P(ProgramTransitionTextLimits, AStringOneByteLongerIsRefusedAsTheTypedLimit) {
    if (GetParam().backend != StoreBackend::InMemory)
        GTEST_SKIP() << "the 16 MiB round trip runs on one store; every store runs the depth shape";
    expect_first_publication_refused(start_with_input(input_string(longest_string() + 1)), JsonLimit::Bytes);
}
TEST_P(ProgramTransitionTextLimits, TheMostMembersTheWriterAcceptsAreStoredReadBackAndContinued) {
    if (GetParam().backend != StoreBackend::InMemory)
        GTEST_SKIP() << "the 16 MiB round trip runs on one store; every store runs the depth shape";
    expect_stored_and_continued(start_with_input(input_members(most_members())));
}
TEST_P(ProgramTransitionTextLimits, OneMoreMemberIsRefusedAsTheTypedLimit) {
    if (GetParam().backend != StoreBackend::InMemory)
        GTEST_SKIP() << "the 16 MiB round trip runs on one store; every store runs the depth shape";
    expect_first_publication_refused(start_with_input(input_members(most_members() + 1)), JsonLimit::Bytes);
}

// The in-memory store that writes its typed maps only answers every request as the store that writes the v3 layout beside
// them does. The conformance suite runs on the two of them given the same calls (the InMemoryDifferential cases); the tests
// below add the requests that reach each refusal the v3 layout's writer and stage check can make, each refused first by a
// typed check, and show that a refusal made by the v3 layout alone is found as a difference.
namespace {
using neograph::program::test_support::DifferentialMemoryTransitionStore;
using neograph::program::test_support::DifferentialReport;

class ProgramTransitionStoreLayoutDifferential : public ProgramTransitionStoreConformance {};

INSTANTIATE_TEST_SUITE_P(
    Backends, ProgramTransitionStoreLayoutDifferential,
    ::testing::ValuesIn(neograph::program::test_support::memory_differential_cases()),
    [](const ::testing::TestParamInfo<StoreCase>& info) {
        return neograph::program::test_support::case_name(info.param);
    });

// The next publication of run-1 after `previous` whose journal record carries `sequence`.
ProgramTransitionPublication next_publication_at_sequence(const ProgramTransitionPublication& previous,
                                                          std::uint64_t                       sequence) {
    auto journal = ProgramJournalRecord::create({previous.journal_record.id,
                                                 "run-1",
                                                 digest('1'),
                                                 digest('2'),
                                                 sequence,
                                                 {"root", ContinuationState::Running, 1},
                                                 budget(),
                                                 {},
                                                 std::nullopt,
                                                 20});
    auto data          = copy_run_record_data(previous.run_record);
    data.continuation  = journal.continuation;
    data.journal_head  = journal.id;
    data.updated_at_ms = 20;
    return {ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
}

// The deepest terminal result output whose terminal publication the writer accepts.
bool terminal_output_accepted(std::size_t levels) {
    try {
        (void)terminal_publication(start_publication(), ProgramTerminalStatus::Completed, ContinuationState::Completed, 20,
                                   false, input_nested(levels))
            .serialize_canonical();
        return true;
    } catch (const std::invalid_argument&) {
        return false;
    }
}
std::size_t deepest_terminal_output() {
    static const std::size_t size = [] {
        std::size_t low = 1, high = 2 * neograph::detail::MAX_JSON_DEPTH;
        if (!terminal_output_accepted(low) || terminal_output_accepted(high))
            throw std::logic_error("the terminal output has no bound");
        while (high - low > 1) {
            const std::size_t middle = low + (high - low) / 2;
            (terminal_output_accepted(middle) ? low : high) = middle;
        }
        return low;
    }();
    return size;
}

// A request whose builder refuses it: the store is never called.
constexpr const char* REFUSED_WHEN_BUILT = "refused when built";

template <typename Build, typename Send>
Verdict verdict_of_built(Build&& build, Send&& send) {
    std::optional<ProgramTransitionPublication> publication;
    try {
        publication.emplace(build());
    } catch (const std::invalid_argument&) {
        return REFUSED_WHEN_BUILT;
    }
    return verdict_of_call([&] { return send(*publication); });
}

// One request that reaches a refusal of the v3 layout's writer or stage check, and the answer of the typed side.
struct LayoutRefusalRow {
    const char* refusal;   // the v3 layout's refusal the request reaches
    const char* request;
    Verdict     expected;  // REFUSED_WHEN_BUILT: the typed side refuses the request where it is built
    std::function<Verdict(BlockingProgramTransitionStore&)> run;
};

const std::vector<LayoutRefusalRow>& layout_refusal_rows() {
    static const std::vector<LayoutRefusalRow> rows{
        {"OwnerMismatch", "a first publication under another owner than its run's", "Conflict",
         [](auto& store) {
             return verdict_of_call([&] { return store.compare_publish("owner-b", {}, 1, start_publication()); });
         }},
        {"OwnerMismatch", "a takeover naming another owner than the run's", "Conflict",
         [](auto& store) {
             const auto start = published_start(store);
             return verdict_of_call(
                 [&] { return store.compare_publish_takeover("owner-b", "run-1", start.journal_record.id, 1); });
         }},
        {"OwnerMismatch", "a takeover by the run's owner (the control)", "Published",
         [](auto& store) {
             const auto start = published_start(store);
             return verdict_of_call(
                 [&] { return store.compare_publish_takeover("owner-a", "run-1", start.journal_record.id, 1); });
         }},
        {"GenerationWithoutLineage", "a generation without its lineage head", "Conflict",
         [](auto& store) {
             auto start = start_publication();
             attach_initial_lineage(start);
             start.run_lineage.reset();
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, start); });
         }},
        {"GenerationLineageMismatch", "a generation of another lineage than its lineage head", "Conflict",
         [](auto& store) {
             auto start = start_publication();
             attach_initial_lineage(start);
             auto other = start_publication_for("run-2", digest('1'), digest('2'), budget(), 10);
             attach_initial_lineage(other);
             start.run_generation = other.run_generation;
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, start); });
         }},
        {"ForkAndReplay", "a fork with its source debit (the control)", "Published",
         [](auto& store) {
             const auto source = published_interrupted_source(store);
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, fork_of(source, "run-2")); });
         }},
        {"ForkAndReplay", "a fork that also names a recorded replay source", "Conflict",
         [](auto& store) {
             const auto source = published_interrupted_source(store);
             auto       target = fork_of(source, "run-2");
             target.recorded_replay_source = ProgramRecordedReplaySource{
                 source.run_record.run_id(), source.run_record.id(), source.run_record.journal_head(),
                 source.run_lineage->id()};
             target.recorded_replay_source_lineage = target.fork_source_lineage;
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, target); });
         }},
        {"SourceWithoutOwnLineage", "a fork source debit without the target's own lineage", "Conflict",
         [](auto& store) {
             const auto source = published_interrupted_source(store);
             auto       target = fork_of(source, "run-2");
             target.run_lineage.reset();
             target.run_generation.reset();
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, target); });
         }},
        {"SourceIsOwnLineage", "a fork whose source debit names the target's own lineage", "Conflict",
         [](auto& store) {
             const auto source = published_interrupted_source(store);
             auto       target = fork_of(source, "run-2");
             target.fork_source_lineage = target.run_lineage;
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, target); });
         }},
        {"SourceIsOwnLineage", "a recorded replay whose source debit names the replay's own lineage", "Conflict",
         [](auto& store) {
             const auto source = published_finished_source(store);
             auto       target = recorded_replay_publication(source);
             target.recorded_replay_source_lineage = target.run_lineage;
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, target); });
         }},
        {"TwoRelationWritesToOneSet", "a child's first publication that carries a spawn and a completion", "Conflict",
         [](auto& store) {
             published(store, relation_parent_start());
             auto spawn = relation_spawn_publication("child-1", 1);
             spawn.child_relations->completion = ProgramChildRelationCompletion{
                 "run-1", 1, std::nullopt, relation_child_after(relation_child("child-1"), ProgramChildState::Completed)};
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, spawn); });
         }},
        {"TwoRelationWritesToOneSet", "a spawn that names the child itself as its parent", "Conflict",
         [](auto& store) {
             published(store, relation_parent_start());
             auto spawn = relation_spawn_publication("child-1", 1);
             spawn.child_relations->spawn->parent_run_id = "child-1";
             return verdict_of_call([&] { return store.compare_publish("owner-a", {}, 1, spawn); });
         }},
        {"TwoRelationWritesToOneSet", "a spawn into the parent's set (the control)", "Published",
         [](auto& store) {
             published(store, relation_parent_start());
             return verdict_of_call(
                 [&] { return store.compare_publish("owner-a", {}, 1, relation_spawn_publication("child-1", 1)); });
         }},
        {"RunSequenceMismatch", "an increment whose journal record skips a sequence", "Conflict",
         [](auto& store) {
             const auto start = published_start(store);
             return verdict_of_call([&] {
                 return store.compare_publish("owner-a", start.journal_record.id, 1,
                                              next_publication_at_sequence(start, start.journal_record.sequence + 2));
             });
         }},
        {"RunSequenceMismatch", "the increment at the next sequence (the control)", "Published",
         [](auto& store) {
             const auto start = published_start(store);
             return verdict_of_call([&] {
                 return store.compare_publish("owner-a", start.journal_record.id, 1,
                                              next_publication_at_sequence(start, start.journal_record.sequence + 1));
             });
         }},
        {"RunLineageOrdinalSet", "an increment of a run of one lineage that names another run's lineage", "Conflict",
         [](auto& store) {
             const auto start = published_start(store, true);
             auto       other = start_publication_for("run-2", digest('1'), digest('2'), budget(), 10);
             attach_initial_lineage(other);
             published(store, other);
             auto next = terminal_publication(start, ProgramTerminalStatus::Completed, ContinuationState::Completed);
             attach_same_generation_lineage(next, *other.run_lineage);
             return verdict_of_call([&] { return store.compare_publish("owner-a", start.journal_record.id, 1, next); });
         }},
        {"UniqueKeyTaken (generation)", "an increment that carries the lineage's first generation again", "Conflict",
         [](auto& store) {
             const auto start = published_start(store, true);
             auto next = terminal_publication(start, ProgramTerminalStatus::Completed, ContinuationState::Completed);
             attach_same_generation_lineage(next, *start.run_lineage);
             next.run_generation = start.run_generation;
             return verdict_of_call([&] { return store.compare_publish("owner-a", start.journal_record.id, 1, next); });
         }},
        {"EncodeRefused (depth)", "a terminal publication whose result output is the deepest the writer accepts",
         "Published",
         [](auto& store) {
             const auto start = published_start(store);
             return verdict_of_built(
                 [&] {
                     return terminal_publication(start, ProgramTerminalStatus::Completed, ContinuationState::Completed,
                                                 20, false, input_nested(deepest_terminal_output()));
                 },
                 [&](const auto& terminal) {
                     return store.compare_publish("owner-a", start.journal_record.id, 1, terminal);
                 });
         }},
        {"EncodeRefused (depth)", "a terminal publication whose result output is one level deeper",
         "throws invalid_argument",
         [](auto& store) {
             const auto start = published_start(store);
             return verdict_of_built(
                 [&] {
                     return terminal_publication(start, ProgramTerminalStatus::Completed, ContinuationState::Completed,
                                                 20, false, input_nested(deepest_terminal_output() + 1));
                 },
                 [&](const auto& terminal) {
                     return store.compare_publish("owner-a", start.journal_record.id, 1, terminal);
                 });
         }},
        {"EncodeRefused (BadUtf8)", "a first publication whose input holds a string that is not UTF-8",
         REFUSED_WHEN_BUILT,
         [](auto& store) {
             return verdict_of_built([] { return start_with_input(json(std::string("\xc3\x28"))); },
                                     [&](const auto& start) { return store.compare_publish("owner-a", {}, 1, start); });
         }},
        {"EncodeRefused (UnsupportedFloat)", "a first publication whose input holds a number that is not finite",
         REFUSED_WHEN_BUILT,
         [](auto& store) {
             return verdict_of_built(
                 [] { return start_with_input(json(std::numeric_limits<double>::quiet_NaN())); },
                 [&](const auto& start) { return store.compare_publish("owner-a", {}, 1, start); });
         }},
    };
    return rows;
}
}  // namespace

// Each request that reaches a refusal of the v3 layout gets the same answer from the store that writes its typed maps only
// as from the store that writes both, and the v3 layout refuses none of them itself.
TEST_P(ProgramTransitionStoreLayoutDifferential, EveryRequestOfTheLayoutsRefusalsIsAnsweredTheSameWithoutTheLayout) {
    std::size_t compared = 0;
    for (const auto& row : layout_refusal_rows()) {
        SCOPED_TRACE(std::string(row.refusal) + ": " + row.request);
        StoreDeployment dep   = fresh_deployment();
        const auto      store = dep.blocking_transition_store();
        EXPECT_EQ(row.run(*store), row.expected);
        const auto& pair = *dep.memory_differential();
        EXPECT_TRUE(pair.differences().empty());
        EXPECT_EQ(pair.layout_refusals(), 0U);
        compared += pair.writes_compared();
    }
    EXPECT_GE(compared, layout_refusal_rows().size());
}

// The case's deployment hands out the two stores: a write through it is compared, and so is a read.
TEST_P(ProgramTransitionStoreLayoutDifferential, TheCasesStoreIsTheTwoStoresComparedOnEveryCall) {
    auto* pair = deployment().memory_differential();
    ASSERT_NE(pair, nullptr);
    const auto start = start_publication();
    EXPECT_EQ(primary_store().compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    EXPECT_EQ(primary_store().latest("owner-a", "run-1")->id, start.journal_record.id);
    EXPECT_EQ(pair->writes_compared(), 1U);
    EXPECT_TRUE(pair->differences().empty());
    EXPECT_TRUE(pair->maps_only().latest_sync("owner-a", "run-1").has_value());
}

// A write that only the v3 layout refuses is found: the store that writes both layouts refuses a stage that misses its run
// ref move, the store that writes its maps only publishes, and the request is named as one difference.
TEST_P(ProgramTransitionStoreLayoutDifferential, AWriteThatOnlyTheLayoutRefusesIsFoundAsADifference) {
    const auto pair = std::make_shared<DifferentialMemoryTransitionStore>(DifferentialReport::Record);
    BlockingProgramTransitionStore store(std::shared_ptr<ProgramTransitionStore>(pair),
                                         neograph::program::test_support::form_policy(GetParam().form));
    const auto start = start_publication();
    ASSERT_EQ(store.compare_publish("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    ASSERT_TRUE(pair->differences().empty());
    neograph::program::detail::InMemoryStoreShadowAccess::set_plan_hook(
        pair->both_layouts(), [](neograph::program::detail::memory_v3::WritePlan& plan) { plan.run_moves.clear(); });
    const auto terminal = terminal_publication(start, ProgramTerminalStatus::Completed, ContinuationState::Completed);
    EXPECT_THROW((void)store.compare_publish("owner-a", start.journal_record.id, 1, terminal),
                 neograph::program::detail::ShadowDisagreement);
    EXPECT_EQ(pair->layout_refusals(), 1U);
    const auto found = pair->differences();
    ASSERT_EQ(found.size(), 1U);
    EXPECT_NE(found.front().find(terminal.journal_record.id), std::string::npos) << found.front();
    EXPECT_TRUE(pair->maps_only().latest_sync("owner-a", "run-1").has_value());
    EXPECT_EQ(pair->maps_only().latest_sync("owner-a", "run-1")->id, terminal.journal_record.id);
}

// The layout work counters and the process default are part of the Program test access (a testing build).
#if defined(NEOGRAPH_PROGRAM_TESTING)
// The option that decides whether an in-memory store writes the binary record layout beside its typed maps. A store built
// without it does the shipping store's work only: for a publication, a takeover and a relation write it plans and stages
// nothing of the layout, takes no write gate, holds no layout, and refuses a check, a plan hook and a layout access. A
// store that asks for the layout plans every one of those writes for it.
namespace {
using neograph::program::detail::InMemoryStoreShadowAccess;
using neograph::program::detail::LayoutWorkCounts;
using neograph::program::detail::RecordLayoutNotWritten;

// A publication, a takeover and a relation write, each answered as written, on stores of `options`; the layout work of
// the two stores together.
LayoutWorkCounts layout_work_of_each_write_kind(InMemoryStoreShadowAccess::InternalOptions options) {
    auto runs = InMemoryStoreShadowAccess::make_store(options);
    const auto                     start = start_publication();
    EXPECT_EQ(runs.compare_publish_sync("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);
    EXPECT_EQ(runs.compare_publish_takeover_sync("owner-a", "run-1", start.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    auto relations = InMemoryStoreShadowAccess::make_store(options);
    EXPECT_EQ(relations.compare_publish_sync("owner-a", {}, 1, relation_parent_start()),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(relations.insert_child_relation_sync("owner-a", "run-1", 1, relation_child("child-1")).status,
              ProgramChildRelationStatus::Applied);
    const auto a = InMemoryStoreShadowAccess::layout_work(runs);
    const auto b = InMemoryStoreShadowAccess::layout_work(relations);
    return LayoutWorkCounts{a.publication_plans + b.publication_plans, a.takeover_plans + b.takeover_plans,
                            a.relation_plans + b.relation_plans, a.staged_bytes + b.staged_bytes,
                            a.gate_holds + b.gate_holds};
}
void expect_no_layout_work(const LayoutWorkCounts& work) {
    EXPECT_EQ(work.publication_plans, 0U);
    EXPECT_EQ(work.takeover_plans, 0U);
    EXPECT_EQ(work.relation_plans, 0U);
    EXPECT_EQ(work.staged_bytes, 0U);
    EXPECT_EQ(work.gate_holds, 0U);
}
}  // namespace

TEST(InMemoryProgramTransitionStoreLayoutOption, AStoreBuiltWithoutTheLayoutDoesNoLayoutWorkForAnyWriteKind) {
    SCOPED_TRACE("asked not to write the layout");
    expect_no_layout_work(layout_work_of_each_write_kind(InMemoryStoreShadowAccess::InternalOptions{false}));
    {
        SCOPED_TRACE("asked explicitly for write_format 2");
        InMemoryStoreShadowAccess::InternalOptions wf2;
        wf2.write_format = 2;
        expect_no_layout_work(layout_work_of_each_write_kind(wf2));
    }
    // Without the shadow-mode default override, an option-free store writes format 3 authoritatively with no shadow gate.
    if (!InMemoryStoreShadowAccess::layout_written_by_default()) {
        SCOPED_TRACE("built without options (default write_format = 3)");
        const auto work = layout_work_of_each_write_kind(InMemoryStoreShadowAccess::InternalOptions{});
        EXPECT_EQ(work.publication_plans, 2U);
        EXPECT_EQ(work.takeover_plans, 1U);
        EXPECT_EQ(work.relation_plans, 1U);
        EXPECT_GT(work.staged_bytes, 0U);
        EXPECT_EQ(work.gate_holds, 0U);
    }
}

TEST(InMemoryProgramTransitionStoreLayoutOption, AStoreThatAsksForTheLayoutPlansEachWriteKindForIt) {
    const auto work = layout_work_of_each_write_kind(InMemoryStoreShadowAccess::InternalOptions{true});
    EXPECT_EQ(work.publication_plans, 2U);
    EXPECT_EQ(work.takeover_plans, 1U);
    EXPECT_EQ(work.relation_plans, 1U);
    EXPECT_GT(work.staged_bytes, 0U);
    EXPECT_EQ(work.gate_holds, 4U);
}

TEST(InMemoryProgramTransitionStoreLayoutOption, ACheckAPlanHookOrALayoutAccessOnAStoreWithoutTheLayoutIsRefused) {
    const auto check = [](const InMemoryProgramTransitionStore&, const neograph::program::detail::memory_v3::MemoryV3Storage&,
                          const neograph::program::detail::ShadowWrite&) noexcept {};
    const auto verify_no_layout_refusals = [&](InMemoryProgramTransitionStore& store) {
        EXPECT_FALSE(InMemoryStoreShadowAccess::writes_layout(store));
        EXPECT_EQ(InMemoryStoreShadowAccess::write_format(store), 2);
        EXPECT_THROW(InMemoryStoreShadowAccess::install(store, check), RecordLayoutNotWritten);
        EXPECT_THROW(InMemoryStoreShadowAccess::set_plan_hook(store, [](neograph::program::detail::memory_v3::WritePlan&) {}),
                     RecordLayoutNotWritten);
        EXPECT_THROW((void)InMemoryStoreShadowAccess::storage(store), RecordLayoutNotWritten);
        EXPECT_THROW((void)InMemoryStoreShadowAccess::mutable_storage(store), RecordLayoutNotWritten);
        EXPECT_THROW((void)InMemoryStoreShadowAccess::layout_options(store), RecordLayoutNotWritten);
        EXPECT_EQ(store.compare_publish_sync("owner-a", {}, 1, start_publication()),
                  ProgramTransitionPublishResult::Published);
        expect_no_layout_work(InMemoryStoreShadowAccess::layout_work(store));
    };

    {
        auto without = InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{false});
        verify_no_layout_refusals(without);
    }
    {
        InMemoryStoreShadowAccess::InternalOptions opts;
        opts.write_format = 2;
        auto wf2          = InMemoryStoreShadowAccess::make_store(opts);
        verify_no_layout_refusals(wf2);
    }

    auto with = InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{true});
    EXPECT_TRUE(InMemoryStoreShadowAccess::writes_layout(with));
    EXPECT_EQ(InMemoryStoreShadowAccess::write_format(with), 2);
    EXPECT_NO_THROW(InMemoryStoreShadowAccess::install(with, check));
    EXPECT_NO_THROW(InMemoryStoreShadowAccess::set_plan_hook(with, {}));
    EXPECT_NO_THROW((void)InMemoryStoreShadowAccess::storage(with));
    EXPECT_NO_THROW((void)InMemoryStoreShadowAccess::layout_options(with));

    InMemoryStoreShadowAccess::InternalOptions v3_opts;
    v3_opts.write_format = 3;
    auto v3              = InMemoryStoreShadowAccess::make_store(v3_opts);
    EXPECT_TRUE(InMemoryStoreShadowAccess::writes_layout(v3));
    EXPECT_EQ(InMemoryStoreShadowAccess::write_format(v3), 3);
    EXPECT_THROW(InMemoryStoreShadowAccess::install(v3, check), std::invalid_argument);
    EXPECT_NO_THROW(InMemoryStoreShadowAccess::set_plan_hook(v3, {}));
    EXPECT_NO_THROW((void)InMemoryStoreShadowAccess::storage(v3));
    EXPECT_NO_THROW((void)InMemoryStoreShadowAccess::layout_options(v3));
}
#endif  // NEOGRAPH_PROGRAM_TESTING

#if defined(NEOGRAPH_PROGRAM_TESTING) && defined(NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE)
#include "fixtures/unique_temp_dir.h"
#include "sqlite_v3_store_shadow.h"

#include <exception>
#include <typeinfo>

namespace {
using namespace neograph::program;

// What a store's own-head hint of a run says: none, or its journal head, the latest command it knows (or that it does
// not know it) and the lineage head it holds.
std::string batch_hint_of(const SQLiteProgramTransitionStore& store, const std::string& run) {
    const auto hint = store.own_head_hint("owner-a", run);
    if (!hint) return "none";
    std::string latest = "unknown";
    if (hint->latest_command_known) latest = hint->latest_command ? hint->latest_command->id() : "none";
    return "head " + hint->journal_record.id + ", latest command " + latest + ", lineage head " +
           (hint->lineage ? hint->lineage->id() : "none");
}

// What a member was answered: its verdict, or the dynamic type of its error.
std::string batch_answer_of(const ProgramPublicationMemberResult& member) {
    if (!member.error) return "verdict " + std::to_string(static_cast<int>(member.result));
    try {
        std::rethrow_exception(member.error);
    } catch (const std::exception& error) {
        return std::string("error ") + typeid(error).name();
    } catch (...) {
        return "error of no std::exception type";
    }
}

std::vector<ProgramPublicationMemberResult> batch_one_by_one(SQLiteProgramTransitionStore&       store,
                                                             std::vector<ProgramPublicationCall> calls) {
    std::vector<ProgramPublicationMemberResult> out(calls.size());
    for (std::size_t i = 0; i < calls.size(); ++i) {
        try {
            out[i].result = store.compare_publish_sync(calls[i].owner_scope, calls[i].expected_journal_head,
                                                       calls[i].expected_fence, std::move(calls[i].publication));
        } catch (...) {
            out[i].error = std::current_exception();
        }
    }
    return out;
}

std::vector<std::string> batch_answers_of(const std::vector<ProgramPublicationMemberResult>& members) {
    std::vector<std::string> out;
    for (const auto& member : members) out.push_back(batch_answer_of(member));
    return out;
}

// Every row of every table of the store's file, each column as SQLite returns it (integers, text, blobs in hex, nulls),
// the rows of each table in sorted order.
std::vector<std::string> batch_rows_of(const SQLiteProgramTransitionStore& store) {
    sqlite3* const           db = detail::SqliteStoreShadowAccess::database_handle(store);
    std::vector<std::string> tables;
    sqlite3_stmt*            statement = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT name FROM main.sqlite_master WHERE type = 'table' ORDER BY name;", -1,
                           &statement, nullptr) != SQLITE_OK) {
        ADD_FAILURE() << "cannot list the tables: " << sqlite3_errmsg(db);
        return {};
    }
    while (sqlite3_step(statement) == SQLITE_ROW)
        tables.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0)));
    sqlite3_finalize(statement);
    std::vector<std::string> out;
    for (const auto& table : tables) {
        const std::string sql = "SELECT * FROM main.\"" + table + "\";";
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr) != SQLITE_OK) {
            ADD_FAILURE() << "cannot read " << table << ": " << sqlite3_errmsg(db);
            continue;
        }
        std::vector<std::string> rows;
        while (sqlite3_step(statement) == SQLITE_ROW) {
            std::string row = table + ":";
            for (int column = 0; column < sqlite3_column_count(statement); ++column) {
                row += " | ";
                switch (sqlite3_column_type(statement, column)) {
                    case SQLITE_NULL: row += "null"; break;
                    case SQLITE_INTEGER: row += std::to_string(sqlite3_column_int64(statement, column)); break;
                    case SQLITE_BLOB: {
                        const auto* bytes = static_cast<const unsigned char*>(sqlite3_column_blob(statement, column));
                        static constexpr char kHex[] = "0123456789abcdef";
                        for (int i = 0; i < sqlite3_column_bytes(statement, column); ++i) {
                            row += kHex[bytes[i] >> 4];
                            row += kHex[bytes[i] & 0x0f];
                        }
                        break;
                    }
                    default: row += reinterpret_cast<const char*>(sqlite3_column_text(statement, column)); break;
                }
            }
            rows.push_back(std::move(row));
        }
        sqlite3_finalize(statement);
        std::sort(rows.begin(), rows.end());
        out.insert(out.end(), rows.begin(), rows.end());
    }
    return out;
}

std::vector<std::string> batch_checks_of(const SQLiteProgramTransitionStore& store) {
    std::vector<std::string> out;
    for (const auto& evaluation : detail::SqliteStoreShadowAccess::publication_evaluations(store))
        out.push_back(evaluation.run_id + ": context histories " + std::to_string(evaluation.context_histories) +
                      ", hook heads " + std::to_string(evaluation.hook_heads) + ", latest commands read " +
                      std::to_string(evaluation.latest_commands_read) + ", seeded " +
                      std::to_string(evaluation.latest_commands_seeded));
    return out;
}

// A run's successor generation and the replaced run's next increment in one batch of the SQLite store at write format
// 3: the successor's first publication moves the lineage both runs belong to, so made one by one the replaced run reads
// no own-head hint at its turn and its stored histories are read in full before it is refused. The batch answers it,
// reads its histories and leaves the hints as the calls one by one do.
TEST(ProgramTransitionStoreBatchHints, TheReplacedRunAfterItsSuccessorInOneBatchIsCheckedAsOneByOne) {
    neograph::graph::test_support::UniqueTempDir dir("neograph-batch-hints-");
    SQLiteProgramTransitionStore::Options        options;
    options.write_format = 3;
    SQLiteProgramTransitionStore   batch(dir.file("batch.db"), options);
    SQLiteProgramTransitionStore   oracle(dir.file("oracle.db"), options);
    BlockingProgramTransitionStore batch_calls(batch);
    BlockingProgramTransitionStore oracle_calls(oracle);
    const auto                     boundary = publish_replacement_boundary(batch_calls);
    (void)publish_replacement_boundary(oracle_calls);
    ASSERT_NE(batch_hint_of(batch, "run-1"), "none") << "the replaced run holds no hint: nothing to check";
    ASSERT_EQ(batch_hint_of(batch, "run-1"), batch_hint_of(oracle, "run-1"));

    const auto lineage = batch_calls.load_run_lineage("owner-a", "run-1");
    ASSERT_TRUE(lineage);
    const auto predecessor = batch_calls.load_generation("owner-a", lineage->lineage_id(), lineage->active_generation());
    ASSERT_TRUE(predecessor);
    const auto input = json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}}, {"previous_run_id", "run-1"}};
    auto successor   = start_publication_for("run-2", digest('7'), digest('8'),
                                             program_replacement_remaining_budget(boundary.publication.run_record,
                                                                                  *lineage, 40),
                                             40, input);
    attach_replacement_successor(successor, *lineage, *predecessor, boundary.publication.run_record,
                                 boundary.completed_checkpoint);
    // The replaced run's next increment, on the lineage head it holds.
    const auto& previous = boundary.publication;
    auto        journal  = ProgramJournalRecord::create(
        {previous.journal_record.id, previous.run_record.run_id(), previous.run_record.program_version_id(),
         previous.run_record.bundle_id(), previous.journal_record.sequence + 1, previous.run_record.continuation(),
         previous.journal_record.remaining_budget, previous.journal_record.inflight_reservation,
         previous.journal_record.core_checkpoint, 50});
    auto data          = copy_run_record_data(previous.run_record);
    data.journal_head  = journal.id;
    data.updated_at_ms = 50;
    ProgramTransitionPublication replaced{ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
    attach_same_generation_lineage(replaced, *previous.run_lineage);

    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(ProgramPublicationCall{"owner-a", "", 1, successor, std::nullopt, std::nullopt});
        out.push_back(ProgramPublicationCall{"owner-a", previous.journal_record.id, 1, replaced, std::nullopt,
                                             std::nullopt});
        return out;
    };
    detail::SqliteStoreShadowAccess::reset_publication_evaluations(batch);
    detail::SqliteStoreShadowAccess::reset_publication_evaluations(oracle);
    const auto one_by_one = batch_one_by_one(oracle, calls());
    ASSERT_EQ(batch_answers_of(one_by_one),
              (std::vector<std::string>{"verdict " + std::to_string(static_cast<int>(ProgramTransitionPublishResult::Published)),
                                        "verdict " + std::to_string(static_cast<int>(ProgramTransitionPublishResult::Conflict))}))
        << "the successor was not published, or the replaced run was not refused: the pair checks nothing";
    const auto results = batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(batch_answers_of(results), batch_answers_of(one_by_one));
    const auto stored = batch_rows_of(batch);
    EXPECT_FALSE(stored.empty()) << "no rows read: the comparison would compare nothing";
    EXPECT_EQ(stored, batch_rows_of(oracle)) << "the batch stored other rows than the calls one by one";
    for (const std::string run : {"run-1", "run-2"})
        EXPECT_EQ(batch_hint_of(batch, run), batch_hint_of(oracle, run)) << "the own-head hint of " << run;
    EXPECT_EQ(batch_checks_of(batch), batch_checks_of(oracle)) << "the members' stored histories were read otherwise";
    const auto counts = detail::SqliteStoreShadowAccess::batch_hint_counts(batch);
    EXPECT_EQ(counts.stored_hint_not_one_by_one, 1U) << "the replaced run's hint was not one the calls one by one forget";
}
}  // namespace
#endif  // NEOGRAPH_PROGRAM_TESTING && NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE

namespace {

ProgramTransitionPublication scale_interrupt_pub(
    const std::string&                                  expected_journal_id,
    std::uint64_t                                       next_journal_sequence,
    const ProgramRunRecord&                             old_run,
    std::uint64_t                                       fence,
    std::uint64_t                                       attempt,
    std::uint64_t                                       eff_seq,
    std::uint64_t                                       ev_seq,
    std::int64_t                                        time,
    std::string                                         effect_id,
    std::optional<ProgramJavaScriptCommandJournalEntry> command = std::nullopt,
    std::optional<ProgramContextPublication>            context = std::nullopt,
    std::vector<neograph::HookOutboxEntry>              hooks   = {}) {
    ProgramPendingEffectData pending_data;
    pending_data.operation_id         = "root";
    pending_data.call_id              = "effect-call";
    pending_data.effect_id            = std::move(effect_id);
    pending_data.result_schema        = {{"type", "object"}, {"additionalProperties", true}};
    pending_data.payload              = {{"kind", "publish"}};
    pending_data.expires_at_unix_ms   = time + 5000;
    pending_data.effect_mode          = EffectMode::Brokered;
    pending_data.idempotency          = ProgramEffectIdempotency::NonIdempotent;
    pending_data.core_node            = "main";
    pending_data.core_interrupt_value = {{"value", "effect"}};
    const ProgramPendingEffect pending(std::move(pending_data));
    const auto cp      = checkpoint();
    auto       journal = ProgramJournalRecord::create({expected_journal_id,
                                                       old_run.run_id(),
                                                       old_run.program_version_id(),
                                                       old_run.bundle_id(),
                                                       next_journal_sequence,
                                                       {"root", ContinuationState::Interrupted, attempt, fence},
                                                       budget(),
                                                       {},
                                                       cp,
                                                       time});
    ProgramResultData result_data;
    result_data.status             = ProgramTerminalStatus::Interrupted;
    result_data.run_id             = old_run.run_id();
    result_data.program_version_id = old_run.program_version_id();
    result_data.bundle_id          = old_run.bundle_id();
    result_data.attempt            = attempt;
    result_data.output             = json::object();
    result_data.remaining_budget   = budget();
    result_data.checkpoint         = cp;
    result_data.interrupt          = ProgramInterrupt{"main", pending.core_interrupt_value(), std::nullopt, pending};

    ProgramRunRecordData data;
    data.owner_scope         = old_run.owner_scope();
    data.run_id              = old_run.run_id();
    data.program_version_id  = old_run.program_version_id();
    data.bundle_id           = old_run.bundle_id();
    data.binding_fingerprint = old_run.binding_fingerprint();
    data.invocation          = old_run.invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.exact_checkpoint    = cp;
    data.pending_effect      = pending;
    data.terminal_result     = ProgramResult::create(std::move(result_data));
    data.journal_head        = journal.id;
    data.event_sequence      = ev_seq;
    data.effect_sequence     = eff_seq;
    data.created_at_ms       = old_run.created_at_ms();
    data.updated_at_ms       = time;

    ProgramTransitionPublication pub{
        ProgramRunRecord::create(std::move(data)),
        std::move(journal),
        {event(ev_seq, ProgramEventKind::Terminal, ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, time,
               attempt)},
        {{eff_seq, pending}}};
    pub.context_publication = std::move(context);
    if (command) pub.commands.push_back(std::move(*command));
    pub.hook_outbox_entries = std::move(hooks);
    return pub;
}

ProgramTransitionPublication scale_resume_pub(
    const ProgramTransitionPublication&                 interrupted,
    std::uint64_t                                       fence,
    std::uint64_t                                       next_attempt,
    std::uint64_t                                       eff_seq,
    std::uint64_t                                       ev_seq,
    std::int64_t                                        time,
    std::optional<ProgramJavaScriptCommandJournalEntry> command = std::nullopt,
    std::optional<ProgramContextPublication>            context = std::nullopt,
    std::vector<neograph::HookOutboxEntry>              hooks   = {}) {
    const auto old_run  = interrupted.run_record;
    const auto pending  = *old_run.pending_effect();
    const auto consumed = pending.submit(pending.call_id(), pending.effect_id(), json{{"result", "recorded"}}, time)
                              .value;
    const auto cp       = checkpoint();
    auto       journal  = ProgramJournalRecord::create({interrupted.journal_record.id,
                                                        old_run.run_id(),
                                                        old_run.program_version_id(),
                                                        old_run.bundle_id(),
                                                        interrupted.journal_record.sequence + 1,
                                                        {"root", ContinuationState::Running, next_attempt, fence},
                                                        budget(),
                                                        {},
                                                        cp,
                                                        time});
    ProgramRunRecordData data;
    data.owner_scope         = old_run.owner_scope();
    data.run_id              = old_run.run_id();
    data.program_version_id  = old_run.program_version_id();
    data.bundle_id           = old_run.bundle_id();
    data.binding_fingerprint = old_run.binding_fingerprint();
    data.invocation          = old_run.invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.exact_checkpoint    = cp;
    data.pending_effect      = consumed;
    data.journal_head        = journal.id;
    data.event_sequence      = ev_seq;
    data.effect_sequence     = eff_seq;
    data.created_at_ms       = old_run.created_at_ms();
    data.updated_at_ms       = time;

    ProgramTransitionPublication pub{
        ProgramRunRecord::create(std::move(data)),
        std::move(journal),
        {event(ev_seq, ProgramEventKind::Started, ProgramStartedEvent{budget()}, time, next_attempt)},
        {}};
    pub.context_publication = std::move(context);
    if (command) pub.commands.push_back(std::move(*command));
    pub.hook_outbox_entries = std::move(hooks);
    return pub;
}

TEST(InMemoryProgramTransitionStoreScaleAndIndex, ScalingAndChunkedHistoryWithIndexedEffects) {
    auto store = detail::InMemoryStoreShadowAccess::make_store(detail::InMemoryStoreShadowAccess::InternalOptions{false});

    auto prev                    = start_publication();
    prev.hook_outbox_entries     = {pending_hook_outbox_entry('f')};
    auto prev_ctx                = context_publication(1);
    prev.context_publication     = prev_ctx;
    ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, prev), ProgramTransitionPublishResult::Published);

    std::uint64_t ev_seq  = 1;
    std::uint64_t cmd_seq = 0;
    std::uint64_t ctx_seq = 1;
    std::int64_t  time    = 10;

    for (std::uint64_t i = 1; i <= 260; ++i) {
        ev_seq += 1;
        cmd_seq += 1;
        ctx_seq += 1;
        time += 10;
        prev_ctx = context_publication(ctx_seq, prev_ctx.epoch.id());
        auto intr = scale_interrupt_pub(
            prev.journal_record.id, prev.journal_record.sequence + 1, prev.run_record, 1, i, i, ev_seq, time,
            "scale-eff-" + std::to_string(i), javascript_command_entry(cmd_seq, false, i), prev_ctx);
        ASSERT_EQ(store.compare_publish_sync("owner-a", prev.journal_record.id, 1, intr),
                  ProgramTransitionPublishResult::Published);

        ev_seq += 1;
        cmd_seq += 1;
        ctx_seq += 1;
        time += 10;
        prev_ctx = context_publication(ctx_seq, prev_ctx.epoch.id());
        auto res = scale_resume_pub(intr, 1, i + 1, i, ev_seq, time,
                                    javascript_command_entry(cmd_seq, true, i), prev_ctx);
        ASSERT_EQ(store.compare_publish_sync("owner-a", intr.journal_record.id, 1, res),
                  ProgramTransitionPublishResult::Published);
        prev = std::move(res);
    }

    const auto all_events = store.load_events_sync("owner-a", "run-1", 0);
    ASSERT_EQ(all_events.size(), 521U);
    const auto tail_events = store.load_events_sync("owner-a", "run-1", 510);
    ASSERT_EQ(tail_events.size(), 11U);
    EXPECT_EQ(tail_events.front().sequence, 511U);
    EXPECT_EQ(tail_events.back().sequence, 521U);

    const auto all_effects = store.load_effects_sync("owner-a", "run-1", 0);
    ASSERT_EQ(all_effects.size(), 260U);
    const auto tail_effects = store.load_effects_sync("owner-a", "run-1", 250);
    ASSERT_EQ(tail_effects.size(), 10U);
    EXPECT_EQ(tail_effects.front().sequence(), 251U);
    EXPECT_EQ(tail_effects.back().sequence(), 260U);

    const auto all_cmds = store.load_javascript_commands_sync("owner-a", "run-1", 0);
    ASSERT_EQ(all_cmds.size(), 520U);
    const auto tail_cmds = store.load_javascript_commands_sync("owner-a", "run-1", 490);
    ASSERT_EQ(tail_cmds.size(), 30U);
    EXPECT_EQ(tail_cmds.front().sequence(), 491U);
    EXPECT_EQ(tail_cmds.back().sequence(), 520U);
    const auto cmd_head = store.load_command_publication_head_sync("owner-a", "run-1");
    ASSERT_TRUE(cmd_head.has_value());
    ASSERT_TRUE(cmd_head->latest_command.has_value());
    EXPECT_EQ(cmd_head->latest_command->sequence(), 520U);

    const auto all_ctxs = store.load_context_publications_sync("owner-a", "run-1", 0);
    ASSERT_EQ(all_ctxs.size(), 521U);
    const auto tail_ctxs = store.load_context_publications_sync("owner-a", "run-1", 490);
    ASSERT_EQ(tail_ctxs.size(), 31U);
    EXPECT_EQ(tail_ctxs.front().epoch.sequence(), 491U);
    EXPECT_EQ(tail_ctxs.back().epoch.sequence(), 521U);

    const auto hooks = store.load_hook_outbox_entries_sync("owner-a", "run-1");
    ASSERT_EQ(hooks.size(), 1U);
    EXPECT_EQ(hooks.front().data().state, neograph::HookExecutionState::Pending);
    EXPECT_TRUE(store.load_child_syntheses_sync("owner-a", "run-1").empty());

    const std::string expected_head = prev.journal_record.id;
    for (const char* duplicate_id : {"scale-eff-1", "scale-eff-130", "scale-eff-260"}) {
        const auto dup = scale_interrupt_pub(
            expected_head, prev.journal_record.sequence + 1, prev.run_record, 1, 261, 261, ev_seq + 1,
            time + 10, duplicate_id);
        EXPECT_EQ(store.compare_publish_sync("owner-a", expected_head, 1, dup),
                  ProgramTransitionPublishResult::Conflict)
            << duplicate_id;
        EXPECT_EQ(store.latest_sync("owner-a", "run-1")->id, expected_head);
    }
}

TEST(InMemoryProgramTransitionStoreScaleAndIndex, FaultRollbackDoesNotLeakEffectIds) {
    auto store = detail::InMemoryStoreShadowAccess::make_store(detail::InMemoryStoreShadowAccess::InternalOptions{false});

    const auto start = start_publication();
    ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);

    const auto intr1 = scale_interrupt_pub(start.journal_record.id, start.journal_record.sequence + 1,
                                             start.run_record, 1, 1, 1, 2, 20, "fault-eff-1");
    store.fail_next_publication_for_testing(ProgramTransitionFaultPoint::AfterEffectSnapshot);
    EXPECT_THROW((void)store.compare_publish_sync("owner-a", start.journal_record.id, 1, intr1), std::runtime_error);
    EXPECT_EQ(store.latest_sync("owner-a", "run-1")->id, start.journal_record.id);
    EXPECT_TRUE(store.load_effects_sync("owner-a", "run-1", 0).empty());

    ASSERT_EQ(store.compare_publish_sync("owner-a", start.journal_record.id, 1, intr1),
              ProgramTransitionPublishResult::Published);

    const auto res1 = scale_resume_pub(intr1, 1, 2, 1, 3, 30);
    ASSERT_EQ(store.compare_publish_sync("owner-a", intr1.journal_record.id, 1, res1),
              ProgramTransitionPublishResult::Published);

    const auto intr2 = scale_interrupt_pub(res1.journal_record.id, res1.journal_record.sequence + 1,
                                             res1.run_record, 1, 2, 2, 4, 40, "fault-eff-2");
    store.fail_next_publication_for_testing(ProgramTransitionFaultPoint::BeforeCommit);
    EXPECT_THROW((void)store.compare_publish_sync("owner-a", res1.journal_record.id, 1, intr2), std::runtime_error);
    EXPECT_EQ(store.latest_sync("owner-a", "run-1")->id, res1.journal_record.id);
    EXPECT_EQ(store.load_effects_sync("owner-a", "run-1", 0).size(), 1U);

    ASSERT_EQ(store.compare_publish_sync("owner-a", res1.journal_record.id, 1, intr2),
              ProgramTransitionPublishResult::Published);

    const auto res2 = scale_resume_pub(intr2, 1, 3, 2, 5, 50);
    ASSERT_EQ(store.compare_publish_sync("owner-a", intr2.journal_record.id, 1, res2),
              ProgramTransitionPublishResult::Published);

    for (const char* dup_id : {"fault-eff-1", "fault-eff-2"}) {
        const auto dup = scale_interrupt_pub(res2.journal_record.id, res2.journal_record.sequence + 1,
                                             res2.run_record, 1, 3, 3, 6, 60, dup_id);
        EXPECT_EQ(store.compare_publish_sync("owner-a", res2.journal_record.id, 1, dup),
                  ProgramTransitionPublishResult::Conflict)
            << dup_id;
    }
}

TEST(InMemoryProgramTransitionStoreScaleAndIndex, WriteBinaryRecordLayoutShadowParityAcrossChunksHooksAndTakeover) {
    auto store = detail::InMemoryStoreShadowAccess::make_store(detail::InMemoryStoreShadowAccess::InternalOptions{true});
#if defined(NEOGRAPH_PROGRAM_TESTING)
    std::size_t shadow_checks = 0;
    detail::InMemoryStoreShadowAccess::install(
        store,
        [&](const InMemoryProgramTransitionStore& observed,
            const detail::memory_v3::MemoryV3Storage& storage,
            const detail::ShadowWrite& write) {
            const auto diffs = test_support::compare_after_write(observed, storage, write, true);
            for (const auto& diff : diffs) {
                ADD_FAILURE() << "shadow parity mismatch: " << diff;
            }
            ++shadow_checks;
        });
#endif

    const auto hook_pending = pending_hook_outbox_entry('f');
    auto       dispatched_data = hook_pending.data();
    dispatched_data.state            = neograph::HookExecutionState::Dispatched;
    dispatched_data.attempt_count    = 1;
    dispatched_data.fencing_token    = 1;
    dispatched_data.lease_expires_at = dispatched_data.deadline;
    const auto hook_dispatched       = neograph::HookOutboxEntry::create(std::move(dispatched_data));
    const auto hook_succeeded        = hook_outbox_entry_with_state(hook_pending, neograph::HookExecutionState::Succeeded);

    auto prev                = start_publication();
    prev.hook_outbox_entries = {hook_pending};
    auto prev_ctx            = context_publication(1);
    prev.context_publication = prev_ctx;
    ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, prev), ProgramTransitionPublishResult::Published);

    std::uint64_t ev_seq  = 1;
    std::uint64_t cmd_seq = 0;
    std::uint64_t ctx_seq = 1;
    std::int64_t  time    = 10;

    for (std::uint64_t i = 1; i <= 24; ++i) {
        ev_seq += 1;
        cmd_seq += 1;
        ctx_seq += 1;
        time += 10;
        prev_ctx = context_publication(ctx_seq, prev_ctx.epoch.id());
        std::vector<neograph::HookOutboxEntry> intr_hooks;
        if (i == 1) intr_hooks = {hook_dispatched};
        auto intr = scale_interrupt_pub(
            prev.journal_record.id, prev.journal_record.sequence + 1, prev.run_record, 1, i, i, ev_seq, time,
            "shadow-eff-" + std::to_string(i), javascript_command_entry(cmd_seq, false, i), prev_ctx,
            std::move(intr_hooks));
        ASSERT_EQ(store.compare_publish_sync("owner-a", prev.journal_record.id, 1, intr),
                  ProgramTransitionPublishResult::Published);

        ev_seq += 1;
        cmd_seq += 1;
        ctx_seq += 1;
        time += 10;
        prev_ctx = context_publication(ctx_seq, prev_ctx.epoch.id());
        std::vector<neograph::HookOutboxEntry> res_hooks;
        if (i == 1) res_hooks = {hook_succeeded};
        auto res = scale_resume_pub(
            intr, 1, i + 1, i, ev_seq, time, javascript_command_entry(cmd_seq, true, i), prev_ctx,
            std::move(res_hooks));
        ASSERT_EQ(store.compare_publish_sync("owner-a", intr.journal_record.id, 1, res),
                  ProgramTransitionPublishResult::Published);
        prev = std::move(res);
    }

    ASSERT_EQ(store.compare_publish_takeover_sync("owner-a", "run-1", prev.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    const auto after_takeover_run     = store.load_sync("owner-a", "run-1");
    const auto after_takeover_journal = store.latest_sync("owner-a", "run-1");
    ASSERT_TRUE(after_takeover_run.has_value());
    ASSERT_TRUE(after_takeover_journal.has_value());
    EXPECT_EQ(after_takeover_run->continuation().fence, 2U);

    ev_seq += 1;
    cmd_seq += 1;
    ctx_seq += 1;
    time += 10;
    prev_ctx = context_publication(ctx_seq, prev_ctx.epoch.id());
    const auto post_intr = scale_interrupt_pub(
        after_takeover_journal->id, after_takeover_journal->sequence + 1, *after_takeover_run, 2,
        after_takeover_run->continuation().attempt, 25, ev_seq, time, "shadow-post-takeover-eff",
        javascript_command_entry(cmd_seq, false, 25), prev_ctx);
    ASSERT_EQ(store.compare_publish_sync("owner-a", after_takeover_journal->id, 2, post_intr),
              ProgramTransitionPublishResult::Published);

    ev_seq += 1;
    cmd_seq += 1;
    ctx_seq += 1;
    time += 10;
    prev_ctx = context_publication(ctx_seq, prev_ctx.epoch.id());
    const auto post_res = scale_resume_pub(
        post_intr, 2, after_takeover_run->continuation().attempt + 1, 25, ev_seq, time,
        javascript_command_entry(cmd_seq, true, 25), prev_ctx);
    ASSERT_EQ(store.compare_publish_sync("owner-a", post_intr.journal_record.id, 2, post_res),
              ProgramTransitionPublishResult::Published);

    const auto dup = scale_interrupt_pub(
        post_res.journal_record.id, post_res.journal_record.sequence + 1, post_res.run_record, 2,
        post_res.run_record.continuation().attempt, 26, ev_seq + 1, time + 10, "shadow-eff-1");
    EXPECT_EQ(store.compare_publish_sync("owner-a", post_res.journal_record.id, 2, dup),
              ProgramTransitionPublishResult::Conflict);

    EXPECT_EQ(store.load_events_sync("owner-a", "run-1", 0).size(), 51U);
    EXPECT_EQ(store.load_effects_sync("owner-a", "run-1", 0).size(), 25U);
    EXPECT_EQ(store.load_javascript_commands_sync("owner-a", "run-1", 0).size(), 50U);
    EXPECT_EQ(store.load_context_publications_sync("owner-a", "run-1", 0).size(), 51U);
    const auto final_hooks = store.load_hook_outbox_entries_sync("owner-a", "run-1");
    ASSERT_EQ(final_hooks.size(), 1U);
    EXPECT_EQ(final_hooks.front().data().state, neograph::HookExecutionState::Succeeded);
#if defined(NEOGRAPH_PROGRAM_TESTING)
    EXPECT_GE(shadow_checks, 52U);
#endif
}

TEST(ProgramTransitionStoreTest, StoreMethodCountersTrackSyncAndBatchOperationsAcrossStores) {
    {
        OwnedTransitionStore<InMemoryProgramTransitionStore> warm;
        ASSERT_EQ(warm.compare_publish("owner-a", {}, 1, start_publication()),
                  ProgramTransitionPublishResult::Published);
        EXPECT_TRUE(warm.load("owner-a", "run-1").has_value());
        EXPECT_TRUE(warm.latest("owner-a", "run-1").has_value());
    }

    detail::StoreMethodCountScope scope;
    EXPECT_EQ(scope.elapsed().total(), 0U);

    {
        OwnedTransitionStore<InMemoryProgramTransitionStore> mem;
        const auto pub = start_publication();
        ASSERT_EQ(mem.compare_publish("owner-a", {}, 1, pub),
                  ProgramTransitionPublishResult::Published);
        EXPECT_TRUE(mem.load("owner-a", "run-1").has_value());
        EXPECT_TRUE(mem.latest("owner-a", "run-1").has_value());
        EXPECT_TRUE(mem.load_run_publication_head("owner-a", "run-1").has_value());
        EXPECT_TRUE(mem.load_command_publication_head("owner-a", "run-1").has_value());
        EXPECT_EQ(mem.load_events("owner-a", "run-1", 0).size(), 1U);
        EXPECT_TRUE(mem.load_effects("owner-a", "run-1", 0).empty());
        EXPECT_TRUE(mem.load_javascript_commands("owner-a", "run-1", 0).empty());
        EXPECT_TRUE(mem.load_context_publications("owner-a", "run-1", 0).empty());
        EXPECT_TRUE(mem.load_child_syntheses("owner-a", "run-1").empty());
        EXPECT_TRUE(mem.load_hook_outbox_entries("owner-a", "run-1").empty());
        EXPECT_FALSE(mem.load_migration_plan("owner-a", "run-1").has_value());
        EXPECT_FALSE(mem.load_run_lineage("owner-a", "run-1").has_value());
        EXPECT_TRUE(mem.load_child_relations("owner-a", "run-1", false).empty());
        EXPECT_EQ(mem.store().compare_publish_batch_sync(
                      {ProgramPublicationCall{"owner-a", "", 1,
                                              start_publication_for("mem-batch-2", digest('5'), digest('6'),
                                                                    budget(), 20)}})
                      .size(),
                  1U);

        const auto counts = scope.elapsed();
        EXPECT_EQ(counts.compare_publish, 2U);  // 1 direct + 1 inside Sync compare_publish_batch_sync
        EXPECT_EQ(counts.compare_publish_batch, 1U);
        EXPECT_EQ(counts.load, 1U);
        EXPECT_EQ(counts.latest, 1U);
        EXPECT_EQ(counts.load_run_publication_head, 1U);
        EXPECT_EQ(counts.load_command_publication_head, 1U);
        EXPECT_EQ(counts.load_events, 1U);
        EXPECT_EQ(counts.load_effects, 1U);
        EXPECT_EQ(counts.load_javascript_commands, 1U);
        EXPECT_EQ(counts.load_context_publications, 1U);
        EXPECT_EQ(counts.load_child_syntheses, 1U);
        EXPECT_EQ(counts.load_hook_outbox_entries, 1U);
        EXPECT_EQ(counts.load_migration_plan, 1U);
        EXPECT_EQ(counts.load_run_lineage, 1U);
        EXPECT_EQ(counts.load_child_relations, 1U);
    }

#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
    {
        scope.reset();
        EXPECT_EQ(scope.elapsed().total(), 0U);
        neograph::graph::test_support::UniqueTempDir dir("neograph-store-method-counters-");
        SQLiteProgramTransitionStore::Options        options;
        options.write_format = 3;
        SQLiteProgramTransitionStore store(dir.file("program.db"), options);
        auto                         first = start_publication_for("sqlite-cnt-1", digest('1'), digest('2'), budget(), 10);
        ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, first),
                  ProgramTransitionPublishResult::Published);
        EXPECT_TRUE(store.load_sync("owner-a", "sqlite-cnt-1").has_value());
        EXPECT_TRUE(store.latest_sync("owner-a", "sqlite-cnt-1").has_value());
        store.verify_stored_history_sync("owner-a", "sqlite-cnt-1");
        (void)store.load_effective_runtime_state_sync("owner-a", "sqlite-cnt-1");
        auto second = start_publication_for("sqlite-cnt-2", digest('3'), digest('4'), budget(), 10);
        auto third = start_publication_for("sqlite-cnt-3", digest('5'), digest('6'), budget(), 20);
        const auto batch = store.compare_publish_batch_sync(
            {ProgramPublicationCall{"owner-a", {}, 1, third},
             ProgramPublicationCall{"owner-a", {}, 1, second}});
        ASSERT_EQ(batch.size(), 2U);
        EXPECT_EQ(batch[0].result, ProgramTransitionPublishResult::Published);
        EXPECT_EQ(batch[1].result, ProgramTransitionPublishResult::Published);

        const auto counts = scope.elapsed();
        EXPECT_EQ(counts.compare_publish, 1U);  // prepared v3 batch executes once without per-member compare_publish_sync
        EXPECT_EQ(counts.compare_publish_batch, 1U);
        EXPECT_EQ(counts.verify_stored_history, 1U);
        EXPECT_EQ(counts.load_effective_runtime_state, 1U);
        EXPECT_GE(counts.load, 2U);
        EXPECT_EQ(counts.latest, 1U);
    }
#endif
}

TEST(ProgramTransitionStoreTest, VouchedHistorySkipsFullContextAndHookScansAndEnforcesAppendRules) {
    const auto make_step = [](const ProgramTransitionPublication& prev, std::int64_t time,
                              std::optional<ProgramContextPublication> ctx = std::nullopt,
                              std::vector<neograph::HookOutboxEntry>   hooks = {}) {
        const auto& old = prev.run_record;
        auto journal = ProgramJournalRecord::create({prev.journal_record.id,
                                                     old.run_id(),
                                                     old.program_version_id(),
                                                     old.bundle_id(),
                                                     prev.journal_record.sequence + 1,
                                                     old.continuation(),
                                                     budget(),
                                                     {},
                                                     prev.journal_record.core_checkpoint,
                                                     time});
        auto data          = copy_run_record_data(old);
        data.journal_head  = journal.id;
        data.updated_at_ms = time;
        ProgramTransitionPublication pub{
            ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
        pub.context_publication = std::move(ctx);
        pub.hook_outbox_entries = std::move(hooks);
        return pub;
    };

    const auto make_dispatched = [](const neograph::HookOutboxEntry& prev) {
        auto data             = prev.data();
        data.state            = neograph::HookExecutionState::Dispatched;
        data.attempt_count    = prev.data().attempt_count + 1;
        data.fencing_token    = prev.data().fencing_token + 1;
        data.lease_expires_at = data.deadline;
        data.receipt.reset();
        return neograph::HookOutboxEntry::create(std::move(data));
    };

    const auto exercise_store = [&](SyncProgramTransitionStore& store) {
        const auto hook_a_pending   = pending_hook_outbox_entry('a');
        const auto hook_b_pending   = pending_hook_outbox_entry('b');
        const auto hook_c_pending   = pending_hook_outbox_entry('c');
        const auto hook_a_disp      = make_dispatched(hook_a_pending);
        const auto hook_a_succeeded      = hook_outbox_entry_with_state(hook_a_pending, neograph::HookExecutionState::Succeeded);
        const auto hook_b_disp           = make_dispatched(hook_b_pending);
        auto       hook_b_cancelled_data = hook_b_disp.data();
        hook_b_cancelled_data.state            = neograph::HookExecutionState::Cancelled;
        hook_b_cancelled_data.lease_expires_at = {};
        hook_b_cancelled_data.receipt          = neograph::HookExecutionReceipt::create(
            {hook_b_pending.data().invocation.id(), 1, neograph::HookExecutionState::Cancelled, {}, "cancelled"});
        const auto hook_b_cancelled = neograph::HookOutboxEntry::create(std::move(hook_b_cancelled_data));

        auto prev      = start_publication();
        auto prev_ctx  = context_publication(1, std::nullopt, {}, "run-1");
        prev.context_publication = prev_ctx;
        prev.hook_outbox_entries = {hook_a_pending, hook_b_pending};
        ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, prev), ProgramTransitionPublishResult::Published);

        std::uint64_t ctx_seq = 1;
        std::int64_t  time    = 20;
        for (int i = 0; i < 20; ++i) {
            ctx_seq += 1;
            time += 10;
            prev_ctx = context_publication(ctx_seq, prev_ctx.epoch.id(), {}, "run-1");
            std::vector<neograph::HookOutboxEntry> hooks;
            if (i == 0) hooks = {hook_a_disp};
            else if (i == 1) hooks = {hook_a_succeeded, hook_b_disp};
            else if (i == 2) hooks = {hook_b_cancelled};
            else if (i == 19) hooks = {hook_c_pending};
            auto step = make_step(prev, time, prev_ctx, std::move(hooks));
            ASSERT_EQ(store.compare_publish_sync("owner-a", prev.journal_record.id, 1, step),
                      ProgramTransitionPublishResult::Published);
            prev = std::move(step);
        }

        // Wrong context sequence is rejected on vouched path.
        const auto bad_seq_ctx = context_publication(ctx_seq + 2, prev_ctx.epoch.id(), {}, "run-1");
        EXPECT_EQ(store.compare_publish_sync("owner-a", prev.journal_record.id, 1,
                                             make_step(prev, time + 10, bad_seq_ctx)),
                  ProgramTransitionPublishResult::Conflict);

        // Wrong predecessor id is rejected on vouched path.
        const auto bad_pred_ctx = context_publication(ctx_seq + 1, digest('f'), {}, "run-1");
        EXPECT_EQ(store.compare_publish_sync("owner-a", prev.journal_record.id, 1,
                                             make_step(prev, time + 10, bad_pred_ctx)),
                  ProgramTransitionPublishResult::Conflict);

        // Duplicate invocation within one publication is rejected on vouched path.
        EXPECT_EQ(store.compare_publish_sync("owner-a", prev.journal_record.id, 1,
                                             make_step(prev, time + 10, std::nullopt,
                                                       {make_dispatched(hook_c_pending),
                                                        make_dispatched(hook_c_pending)})),
                  ProgramTransitionPublishResult::Conflict);

        // Invalid transition from terminal hook state is rejected on vouched path.
        EXPECT_EQ(store.compare_publish_sync("owner-a", prev.journal_record.id, 1,
                                             make_step(prev, time + 10, std::nullopt,
                                                       {make_dispatched(hook_a_succeeded)})),
                  ProgramTransitionPublishResult::Conflict);

        EXPECT_EQ(store.load_context_publications_sync("owner-a", "run-1", 0).size(), 21U);
        EXPECT_EQ(store.load_hook_outbox_entries_sync("owner-a", "run-1").size(), 3U);
    };

    {
        auto mem = detail::InMemoryStoreShadowAccess::make_store(detail::InMemoryStoreShadowAccess::InternalOptions{false});
        exercise_store(mem);
    }

#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE)
    for (const std::int64_t format : {2, 3}) {
        neograph::graph::test_support::UniqueTempDir dir("neograph-vouched-tail-");
        SQLiteProgramTransitionStore::Options        opts;
        opts.write_format = format;
        {
            SQLiteProgramTransitionStore store(dir.file("program.db"), opts);
            exercise_store(store);
#if defined(NEOGRAPH_PROGRAM_TESTING)
            if (format == 3) {
                const auto evals = detail::SqliteStoreShadowAccess::publication_evaluations(store);
                ASSERT_GE(evals.size(), 21U);
                for (std::size_t i = 1; i <= 20; ++i) {
                    EXPECT_EQ(evals[i].context_histories, 0U) << "step " << i;
                    EXPECT_EQ(evals[i].hook_heads, 0U) << "step " << i;
                }
            }
#endif
        }
#if defined(NEOGRAPH_PROGRAM_TESTING)
        if (format == 3) {
            // Reopening clears own_head_hint -> first publish verifies full history once, next publish returns to O(1).
            SQLiteProgramTransitionStore reopened(dir.file("program.db"), opts);
            const auto head_rec = reopened.load_sync("owner-a", "run-1");
            const auto head_jrn = reopened.latest_sync("owner-a", "run-1");
            const auto ctxs     = reopened.load_context_publications_sync("owner-a", "run-1", 0);
            ASSERT_TRUE(head_rec && head_jrn);
            ASSERT_FALSE(ctxs.empty());

            const auto ctx22 = context_publication(ctxs.back().epoch.sequence() + 1, ctxs.back().epoch.id(), {}, "run-1");
            auto j22 = ProgramJournalRecord::create({head_jrn->id, "run-1", head_rec->program_version_id(),
                                                     head_rec->bundle_id(), head_jrn->sequence + 1,
                                                     head_rec->continuation(), budget(), {},
                                                     head_jrn->core_checkpoint, 500});
            auto d22 = copy_run_record_data(*head_rec);
            d22.journal_head  = j22.id;
            d22.updated_at_ms = 500;
            ProgramTransitionPublication p22{ProgramRunRecord::create(std::move(d22)), std::move(j22), {}, {}};
            p22.context_publication = ctx22;
            ASSERT_EQ(reopened.compare_publish_sync("owner-a", head_jrn->id, 1, p22),
                      ProgramTransitionPublishResult::Published);

            const auto ctx23 = context_publication(ctx22.epoch.sequence() + 1, ctx22.epoch.id(), {}, "run-1");
            auto p23         = make_step(p22, 510, ctx23);
            ASSERT_EQ(reopened.compare_publish_sync("owner-a", p22.journal_record.id, 1, p23),
                      ProgramTransitionPublishResult::Published);

            const auto post_evals = detail::SqliteStoreShadowAccess::publication_evaluations(reopened);
            ASSERT_EQ(post_evals.size(), 2U);
            EXPECT_GE(post_evals[0].context_histories, 1U);
            EXPECT_GE(post_evals[0].hook_heads, 1U);
            EXPECT_EQ(post_evals[1].context_histories, 0U);
            EXPECT_EQ(post_evals[1].hook_heads, 0U);
        }
#endif
    }
#endif
}

#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE) && defined(NEOGRAPH_PROGRAM_TESTING)
TEST(ProgramTransitionStoreTest, PostReopenUnvouchedVerifyStillRejectsTamperedEarlierContextAndHookRows) {
    const auto make_step = [](const ProgramTransitionPublication& prev, std::int64_t time,
                              std::optional<ProgramContextPublication> ctx = std::nullopt,
                              std::vector<neograph::HookOutboxEntry>   hooks = {}) {
        const auto& old = prev.run_record;
        auto journal = ProgramJournalRecord::create({prev.journal_record.id,
                                                     old.run_id(),
                                                     old.program_version_id(),
                                                     old.bundle_id(),
                                                     prev.journal_record.sequence + 1,
                                                     old.continuation(),
                                                     budget(),
                                                     {},
                                                     prev.journal_record.core_checkpoint,
                                                     time});
        auto data          = copy_run_record_data(old);
        data.journal_head  = journal.id;
        data.updated_at_ms = time;
        ProgramTransitionPublication pub{
            ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
        pub.context_publication = std::move(ctx);
        pub.hook_outbox_entries = std::move(hooks);
        return pub;
    };

    // 1. Corrupt an earlier context epoch row while keeping the newest context epoch intact.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-tamper-ctx-");
        SQLiteProgramTransitionStore::Options        opts;
        opts.write_format = 2;
        std::optional<ProgramTransitionPublication> last;
        std::optional<ProgramContextPublication>    ctx3;
        {
            SQLiteProgramTransitionStore store(dir.file("ctx.db"), opts);
            auto ctx1 = context_publication(1, std::nullopt, {}, "run-1");
            auto ctx2 = context_publication(2, ctx1.epoch.id(), {}, "run-1");
            ctx3.emplace(context_publication(3, ctx2.epoch.id(), {}, "run-1"));
            auto p1   = start_publication();
            p1.context_publication = ctx1;
            ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, p1), ProgramTransitionPublishResult::Published);
            auto p2 = make_step(p1, 20, ctx2);
            ASSERT_EQ(store.compare_publish_sync("owner-a", p1.journal_record.id, 1, p2),
                      ProgramTransitionPublishResult::Published);
            last.emplace(make_step(p2, 30, *ctx3));
            ASSERT_EQ(store.compare_publish_sync("owner-a", p2.journal_record.id, 1, *last),
                      ProgramTransitionPublishResult::Published);
        }
        {
            SQLiteProgramTransitionStore reopened(dir.file("ctx.db"), opts);
            sqlite3* const db = detail::SqliteStoreShadowAccess::database_handle(reopened);
            ASSERT_NE(db, nullptr);
            const auto bad_row = context_publication(2, digest('e'), {}, "run-1");
            json       artifacts = json::array();
            const std::string bad_bytes = detail::canonical_json_bytes(
                json{{"epoch", detail::parse_json_strict(bad_row.epoch.serialize_canonical())},
                     {"artifacts", std::move(artifacts)},
                     {"assembly_receipt",
                      detail::parse_json_strict(bad_row.assembly_receipt.serialize_canonical())}});
            sqlite3_stmt* stmt = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                          db,
                          "UPDATE program_transition_context_log_v1 SET canonical_bytes = ?1 "
                          "WHERE owner_scope = 'owner-a' AND run_id = 'run-1' AND sequence = 2",
                          -1, &stmt, nullptr),
                      SQLITE_OK);
            ASSERT_EQ(sqlite3_bind_blob(stmt, 1, bad_bytes.data(), static_cast<int>(bad_bytes.size()), SQLITE_TRANSIENT),
                      SQLITE_OK);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
            sqlite3_finalize(stmt);

            const auto ctx4 = context_publication(4, ctx3->epoch.id(), {}, "run-1");
            EXPECT_EQ(reopened.compare_publish_sync("owner-a", last->journal_record.id, 1,
                                                    make_step(*last, 40, ctx4)),
                      ProgramTransitionPublishResult::Conflict);
        }
    }

    // 2. Corrupt an unrelated hook row on disk while appending an update to a different invocation after reopen.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-tamper-hook-");
        SQLiteProgramTransitionStore::Options        opts;
        opts.write_format = 2;
        std::optional<ProgramTransitionPublication> last;
        const auto hook_a = pending_hook_outbox_entry('a');
        const auto hook_b = pending_hook_outbox_entry('b');
        {
            SQLiteProgramTransitionStore store(dir.file("hook.db"), opts);
            last.emplace(start_publication());
            last->hook_outbox_entries = {hook_a, hook_b};
            ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, *last), ProgramTransitionPublishResult::Published);
        }
        {
            SQLiteProgramTransitionStore reopened(dir.file("hook.db"), opts);
            sqlite3* const db = detail::SqliteStoreShadowAccess::database_handle(reopened);
            ASSERT_NE(db, nullptr);
            sqlite3_stmt* stmt = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                          db,
                          "UPDATE program_transition_hook_outbox_log_v1 SET invocation_id = 'corrupt-id' "
                          "WHERE owner_scope = 'owner-a' AND run_id = 'run-1' AND invocation_id = ?1",
                          -1, &stmt, nullptr),
                      SQLITE_OK);
            const auto inv_a = hook_a.data().invocation.id();
            ASSERT_EQ(sqlite3_bind_text(stmt, 1, inv_a.data(), static_cast<int>(inv_a.size()), SQLITE_TRANSIENT),
                      SQLITE_OK);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
            sqlite3_finalize(stmt);

            auto hook_b_disp_data = hook_b.data();
            hook_b_disp_data.state           = neograph::HookExecutionState::Dispatched;
            hook_b_disp_data.attempt_count   = 1;
            hook_b_disp_data.fencing_token   = 1;
            hook_b_disp_data.lease_expires_at = hook_b_disp_data.deadline;
            const auto hook_b_disp           = neograph::HookOutboxEntry::create(std::move(hook_b_disp_data));
            EXPECT_THROW((void)reopened.compare_publish_sync("owner-a", last->journal_record.id, 1,
                                                             make_step(*last, 20, std::nullopt, {hook_b_disp})),
                         std::invalid_argument);
        }
    }

    // 3. With write_format = 3, corrupting an earlier non-head-frame run_segment row after reopen still fails
    // unvouched verification on the first post-reopen publish.
    {
        neograph::graph::test_support::UniqueTempDir dir("neograph-tamper-v3-");
        SQLiteProgramTransitionStore::Options        opts;
        opts.write_format = 3;
        std::optional<ProgramTransitionPublication> last;
        std::optional<ProgramContextPublication>    last_ctx;
        const auto                                  hook_a = pending_hook_outbox_entry('a');
        {
            SQLiteProgramTransitionStore store(dir.file("v3.db"), opts);
            auto                         ctx = context_publication(1, std::nullopt, {}, "run-1");
            auto                         p   = start_publication();
            p.context_publication            = ctx;
            p.hook_outbox_entries            = {hook_a};
            ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, p), ProgramTransitionPublishResult::Published);
            // Advance past default restart_frame_k (8) so sequence 2 lies in an earlier frame outside the head frame.
            for (std::uint64_t seq = 2; seq <= 10; ++seq) {
                auto next_ctx = context_publication(seq, ctx.epoch.id(), {}, "run-1");
                auto next_p   = make_step(p, static_cast<std::int64_t>(seq * 10), next_ctx);
                ASSERT_EQ(store.compare_publish_sync("owner-a", p.journal_record.id, 1, next_p),
                          ProgramTransitionPublishResult::Published);
                ctx = std::move(next_ctx);
                p   = std::move(next_p);
            }
            last.emplace(std::move(p));
            last_ctx.emplace(std::move(ctx));
        }
        {
            SQLiteProgramTransitionStore reopened(dir.file("v3.db"), opts);
            sqlite3* const               db = detail::SqliteStoreShadowAccess::database_handle(reopened);
            ASSERT_NE(db, nullptr);
            sqlite3_stmt* stmt = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                          db, "UPDATE run_segment SET body = X'62726f6b656e' WHERE sequence = 2", -1, &stmt, nullptr),
                      SQLITE_OK);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
            ASSERT_EQ(sqlite3_changes(db), 1);
            sqlite3_finalize(stmt);

            const auto ctx11 = context_publication(11, last_ctx->epoch.id(), {}, "run-1");
            EXPECT_THROW((void)reopened.compare_publish_sync("owner-a", last->journal_record.id, 1,
                                                             make_step(*last, 110, ctx11)),
                         std::invalid_argument);
        }
    }
}
#endif

#if defined(NEOGRAPH_PROGRAM_TESTING)
TEST(InMemoryProgramTransitionStoreV3Authority, OptionsValidationAndCompatibility) {
    EXPECT_EQ(InMemoryProgramTransitionStore::default_write_format(), 3);

    {
        InMemoryProgramTransitionStore public_default;
        if (!InMemoryStoreShadowAccess::layout_written_by_default()) {
            EXPECT_EQ(InMemoryStoreShadowAccess::write_format(public_default), 3);
            EXPECT_TRUE(InMemoryStoreShadowAccess::writes_layout(public_default));
        }

        InMemoryProgramTransitionStore::Options pub_opts;
        pub_opts.own_head_hint_capacity   = 0;
        pub_opts.kept_scopes_budget_bytes = 0;
        InMemoryProgramTransitionStore public_custom(pub_opts);
        if (!InMemoryStoreShadowAccess::layout_written_by_default()) {
            EXPECT_EQ(InMemoryStoreShadowAccess::write_format(public_custom), 3);
            EXPECT_EQ(InMemoryStoreShadowAccess::storage(public_custom).codec().kept_scope_options().budget_bytes, 0U);
        }
        EXPECT_FALSE(public_custom.own_head_hint("owner-a", "run-1").has_value());
    }

    for (const std::int64_t bad : {std::int64_t{0}, std::int64_t{1}, std::int64_t{4}}) {
        InMemoryStoreShadowAccess::InternalOptions opts;
        opts.write_format = bad;
        EXPECT_THROW((void)InMemoryStoreShadowAccess::make_store(opts), std::invalid_argument);
    }

    {
        InMemoryStoreShadowAccess::InternalOptions conflicting;
        conflicting.write_format               = 3;
        conflicting.write_binary_record_layout = false;
        EXPECT_THROW((void)InMemoryStoreShadowAccess::make_store(conflicting), std::invalid_argument);
    }

    {
        auto legacy_false = InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{false});
        EXPECT_EQ(InMemoryStoreShadowAccess::write_format(legacy_false), 2);
        EXPECT_FALSE(InMemoryStoreShadowAccess::writes_layout(legacy_false));
    }
    {
        auto legacy_true = InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{true});
        EXPECT_EQ(InMemoryStoreShadowAccess::write_format(legacy_true), 2);
        EXPECT_TRUE(InMemoryStoreShadowAccess::writes_layout(legacy_true));
    }
    {
        InMemoryStoreShadowAccess::InternalOptions cold_budget;
        cold_budget.write_format             = 3;
        cold_budget.kept_scopes_budget_bytes = 0;
        auto store                           = InMemoryStoreShadowAccess::make_store(cold_budget);
        EXPECT_EQ(InMemoryStoreShadowAccess::write_format(store), 3);
        EXPECT_EQ(InMemoryStoreShadowAccess::storage(store).codec().kept_scope_options().budget_bytes, 0U);
    }
}

TEST(InMemoryProgramTransitionStoreV3Authority, OwnHeadHintLifecycleRollbackCapacityAndColdParity) {
    InMemoryStoreShadowAccess::InternalOptions opts;
    opts.write_format           = 3;
    opts.own_head_hint_capacity = 2;
    auto store                  = InMemoryStoreShadowAccess::make_store(opts);

    auto start = start_publication_for("run-1", digest('1'), digest('2'), budget(), 10);
    start.context_publication = context_publication(1, std::nullopt, {}, "run-1");
    start.hook_outbox_entries = {pending_hook_outbox_entry('a')};
    attach_initial_lineage(start);
    ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);

    const auto hint1 = store.own_head_hint("owner-a", "run-1");
    ASSERT_TRUE(hint1.has_value());
    EXPECT_EQ(hint1->journal_record.id, start.journal_record.id);
    EXPECT_TRUE(hint1->latest_command_known);
    EXPECT_FALSE(hint1->latest_command.has_value());
    ASSERT_TRUE(hint1->lineage.has_value());

    // Faults roll back both layout state and own_head_hint across v3 points and legacy snapshot aliases.
    auto cmd1 = javascript_command_publication(start, javascript_command_entry(1, false), 20);
    cmd1.context_publication = context_publication(2, start.context_publication->epoch.id(), {}, "run-1");
    attach_same_generation_lineage(cmd1, *start.run_lineage);
    for (const auto point : {ProgramTransitionFaultPoint::AfterValidate, ProgramTransitionFaultPoint::AfterEncode,
                             ProgramTransitionFaultPoint::AfterRunSegment, ProgramTransitionFaultPoint::AfterIndexRows,
                             ProgramTransitionFaultPoint::AfterRunRefMove, ProgramTransitionFaultPoint::AfterRunSnapshot,
                             ProgramTransitionFaultPoint::AfterLineageSnapshot,
                             ProgramTransitionFaultPoint::AfterEffectSnapshot,
                             ProgramTransitionFaultPoint::BeforeCommit}) {
        store.fail_next_publication_for_testing(point);
        EXPECT_THROW((void)store.compare_publish_sync("owner-a", start.journal_record.id, 1, cmd1),
                     std::runtime_error);
        EXPECT_FALSE(store.own_head_hint("owner-a", "run-1").has_value());
        EXPECT_EQ(store.latest_sync("owner-a", "run-1")->id, start.journal_record.id);
    }

    // Re-publish cleanly to repopulate own_head_hint, then verify AlreadyPresent and Stale clear the hint.
    ASSERT_EQ(store.compare_publish_sync("owner-a", start.journal_record.id, 1, cmd1),
              ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(store.own_head_hint("owner-a", "run-1").has_value());
    EXPECT_EQ(store.compare_publish_sync("owner-a", start.journal_record.id, 1, cmd1),
              ProgramTransitionPublishResult::AlreadyPresent);
    EXPECT_FALSE(store.own_head_hint("owner-a", "run-1").has_value());

    // Continue cleanly then check Stale clears any present hint and forget_own_head works.
    auto cmd2 = javascript_command_publication(cmd1, javascript_command_entry(2, true), 30);
    attach_same_generation_lineage(cmd2, *cmd1.run_lineage);
    ASSERT_EQ(store.compare_publish_sync("owner-a", cmd1.journal_record.id, 1, cmd2),
              ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(store.own_head_hint("owner-a", "run-1").has_value());
    store.forget_own_head("owner-a", "run-1");
    EXPECT_FALSE(store.own_head_hint("owner-a", "run-1").has_value());

    // Cold read parity after dropping all caches.
    const auto warm_head     = store.load_command_publication_head_sync("owner-a", "run-1");
    const auto warm_contexts = store.load_context_publications_sync("owner-a", "run-1", 0);
    const auto warm_hooks    = store.load_hook_outbox_entries_sync("owner-a", "run-1");
    const auto warm_gen      = store.load_generation_sync("owner-a", start.run_lineage->lineage_id(), 1);
    InMemoryStoreShadowAccess::drop_caches(store);
    EXPECT_FALSE(store.own_head_hint("owner-a", "run-1").has_value());
    EXPECT_EQ(InMemoryStoreShadowAccess::storage(store).codec().scope_stats().kept_streams, 0U);
    ASSERT_TRUE(warm_head.has_value());
    const auto cold_head     = store.load_command_publication_head_sync("owner-a", "run-1");
    const auto cold_contexts = store.load_context_publications_sync("owner-a", "run-1", 0);
    const auto cold_hooks    = store.load_hook_outbox_entries_sync("owner-a", "run-1");
    const auto cold_gen      = store.load_generation_sync("owner-a", start.run_lineage->lineage_id(), 1);
    ASSERT_TRUE(cold_head.has_value());
    EXPECT_EQ(cold_head->journal_record.id, warm_head->journal_record.id);
    EXPECT_EQ(cold_contexts.size(), warm_contexts.size());
    EXPECT_EQ(cold_hooks.size(), warm_hooks.size());
    ASSERT_TRUE(warm_gen.has_value() && cold_gen.has_value());
    EXPECT_EQ(cold_gen->id(), warm_gen->id());

    // Capacity = 2 evicts LRU entry when run-2 and run-3 publish.
    ASSERT_EQ(store.compare_publish_sync("owner-a", cmd2.journal_record.id, 1,
                                         javascript_command_publication(cmd2, javascript_command_entry(3, false, 2), 40)),
              ProgramTransitionPublishResult::Conflict);
    // Attach matching lineage and re-publish on run-1 cleanly so run-1 is oldest hint, then publish run-2 & run-3.
    auto cmd3 = javascript_command_publication(cmd2, javascript_command_entry(3, false, 2), 41);
    attach_same_generation_lineage(cmd3, *cmd2.run_lineage);
    ASSERT_EQ(store.compare_publish_sync("owner-a", cmd2.journal_record.id, 1, cmd3),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1,
                                         start_publication_for("run-2", digest('1'), digest('2'), budget(), 50)),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1,
                                         start_publication_for("run-3", digest('1'), digest('2'), budget(), 60)),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(store.own_head_hint("owner-a", "run-1").has_value());
    EXPECT_TRUE(store.own_head_hint("owner-a", "run-2").has_value());
    EXPECT_TRUE(store.own_head_hint("owner-a", "run-3").has_value());

    // Stale fence clears own_head_hint after takeover.
    ASSERT_EQ(store.compare_publish_takeover_sync("owner-a", "run-2",
                                                  store.own_head_hint("owner-a", "run-2")->journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(store.own_head_hint("owner-a", "run-2").has_value());
    const auto stale_after_takeover =
        start_publication_for("run-2", digest('1'), digest('2'), budget(), 70);
    EXPECT_EQ(store.compare_publish_sync("owner-a", {}, 1, stale_after_takeover),
              ProgramTransitionPublishResult::Stale);
}

ProgramChildRecord relation_child_for(std::string parent_id, std::string child_id) {
    return ProgramChildRecord{
        std::move(child_id), digest('7'), "link-receipt",
        ProgramPersistedInvocation{{{"child", true}}, relation_child_grant(), "child-trace", std::move(parent_id), 1},
        ProgramChildState::Publishing};
}

TEST(InMemoryProgramTransitionStoreV3Authority, ChildRelationsAndGenerationsAcrossReplacementWarmAndCold) {
    detail::InMemoryStoreShadowAccess::InternalOptions opts;
    opts.write_format = 3;
    auto store        = detail::InMemoryStoreShadowAccess::make_shared_store(opts);
    BlockingProgramTransitionStore blocking(store);

    const auto boundary = publish_replacement_boundary(blocking);
    ASSERT_EQ(store->compare_publish_sync(
                  "owner-a", {}, 1,
                  start_publication_for("rel-parent", digest('1'), digest('2'), relation_parent_budget(), 15)),
              ProgramTransitionPublishResult::Published);
    const auto c1 = relation_child_for("rel-parent", "child-1");
    ASSERT_EQ(store->insert_child_relation_sync("owner-a", "rel-parent", 1, c1).status,
              ProgramChildRelationStatus::Applied);
    ASSERT_EQ(store->update_child_relation_sync(
                  "owner-a", "rel-parent", 1, std::nullopt,
                  relation_child_after(c1, ProgramChildState::Completed))
                  .status,
              ProgramChildRelationStatus::Applied);

    const auto prev_lineage = *store->load_run_lineage_sync("owner-a", "run-1");
    const auto prev_gen     = *store->load_generation_sync("owner-a", prev_lineage.lineage_id(), 1);
    const auto input = json{{"handoff", json{{"cursor", 7}, {"state", "ready"}}}, {"previous_run_id", "run-1"}};
    const auto successor_budget = program_replacement_remaining_budget(boundary.publication.run_record, prev_lineage, 80);
    auto       successor        = start_publication_for("run-2", digest('4'), digest('5'), successor_budget, 80, input);
    attach_replacement_successor(successor, prev_lineage, prev_gen, boundary.publication.run_record,
                                 boundary.completed_checkpoint);
    ASSERT_EQ(store->compare_publish_sync("owner-a", {}, 1, successor),
              ProgramTransitionPublishResult::Published);

    InMemoryStoreShadowAccess::drop_caches(*store);
    const auto gen1     = store->load_generation_sync("owner-a", prev_lineage.lineage_id(), 1);
    const auto gen2     = store->load_generation_sync("owner-a", prev_lineage.lineage_id(), 2);
    const auto init_pub = store->load_generation_initial_publication_sync("owner-a", prev_lineage.lineage_id(), 2);
    const auto rels     = store->load_child_relations_sync("owner-a", "rel-parent", false);
    ASSERT_TRUE(gen1.has_value() && gen2.has_value() && init_pub.has_value());
    EXPECT_EQ(gen2->run_id(), "run-2");
    EXPECT_EQ(init_pub->run_record.run_id(), "run-2");
    ASSERT_EQ(rels.size(), 1U);
    EXPECT_EQ(rels.front().child().state, ProgramChildState::Completed);
}

TEST(InMemoryProgramTransitionStoreV3Authority, VerifyStoredHistoryValidAndDetectsTamper) {
    {
        detail::InMemoryStoreShadowAccess::InternalOptions wf2_opts;
        wf2_opts.write_format = 2;
        auto wf2              = detail::InMemoryStoreShadowAccess::make_store(wf2_opts);
        EXPECT_NO_THROW(wf2.verify_stored_history_sync("owner-a", "run-1"));
    }

    detail::InMemoryStoreShadowAccess::InternalOptions opts;
    opts.write_format = 3;
    auto store        = detail::InMemoryStoreShadowAccess::make_store(opts);
    auto                           p1 = start_publication();
    p1.context_publication            = context_publication(1, std::nullopt, {}, "run-1");
    p1.hook_outbox_entries            = {pending_hook_outbox_entry('a')};
    ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, p1), ProgramTransitionPublishResult::Published);
    EXPECT_NO_THROW(store.verify_stored_history_sync("owner-a", "run-1"));
    InMemoryStoreShadowAccess::drop_caches(store);
    EXPECT_NO_THROW(store.verify_stored_history_sync("owner-a", "run-1"));

    InMemoryStoreShadowAccess::set_plan_hook(
        store, [](detail::memory_v3::WritePlan& plan) {
            if (!plan.segments.empty()) plan.segments[0].segment.body = "corrupt-v3-segment-body";
        });
    auto p2                = javascript_command_publication(p1, javascript_command_entry(1, false), 20);
    p2.context_publication = context_publication(2, p1.context_publication->epoch.id(), {}, "run-1");
    const auto p2_result   = store.compare_publish_sync("owner-a", p1.journal_record.id, 1, p2);
    InMemoryStoreShadowAccess::set_plan_hook(store, {});
    ASSERT_EQ(p2_result, ProgramTransitionPublishResult::Published);
    InMemoryStoreShadowAccess::drop_caches(store);
    EXPECT_THROW(store.verify_stored_history_sync("owner-a", "run-1"), std::invalid_argument);
}

TEST(InMemoryProgramTransitionStoreV3Authority, KeptHeadAndChildRelationCacheHitsAndZeroBudget) {
    {
        detail::InMemoryStoreShadowAccess::InternalOptions opts;
        opts.write_format = 3;
        auto store        = detail::InMemoryStoreShadowAccess::make_store(opts);

        auto parent = start_publication_for("parent-1", digest('1'), digest('2'), relation_parent_budget(), 10);
        attach_initial_lineage(parent);
        ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, parent), ProgramTransitionPublishResult::Published);
        const auto c1 = relation_child_for("parent-1", "child-1");
        ASSERT_EQ(store.insert_child_relation_sync("owner-a", "parent-1", 1, c1).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(
            store.insert_child_relation_sync("owner-a", "parent-1", 1, relation_child_for("parent-1", "child-2")).status,
            ProgramChildRelationStatus::Applied);
        ASSERT_EQ(store.update_child_relation_sync(
                      "owner-a", "parent-1", 1, std::nullopt,
                      relation_child_after(c1, ProgramChildState::Completed))
                      .status,
                  ProgramChildRelationStatus::Applied);

        const auto& codec  = InMemoryStoreShadowAccess::storage(store).codec();
        const auto  before = codec.scope_stats();

        const auto loaded_parent = store.load_sync("owner-a", "parent-1");
        const auto rel_head      = store.load_child_relation_head_sync("owner-a", "parent-1");
        const auto rel_c1        = store.load_child_relation_sync("owner-a", "parent-1", "child-1");
        const auto rels          = store.load_child_relations_sync("owner-a", "parent-1", false);
        ASSERT_TRUE(loaded_parent.has_value());
        ASSERT_TRUE(rel_head.has_value());
        ASSERT_TRUE(rel_c1.has_value());
        EXPECT_EQ(rel_c1->child().state, ProgramChildState::Completed);
        ASSERT_EQ(rels.size(), 2U);
        EXPECT_EQ(rels[0].child().state, ProgramChildState::Completed);

        const auto after_warm = codec.scope_stats();
        EXPECT_GT(after_warm.content_hits, before.content_hits);
        EXPECT_GT(after_warm.relation_content_hits, before.relation_content_hits);
        EXPECT_GT(after_warm.kept, before.kept);

        InMemoryStoreShadowAccess::drop_caches(store);
        EXPECT_EQ(codec.scope_stats().kept_streams, 0U);

        // Cold read of historical/head child relations populates the child-relation sidecar LRU for warm reuse.
        const auto cold_c1   = store.load_child_relation_sync("owner-a", "parent-1", "child-1");
        const auto cold_rels = store.load_child_relations_sync("owner-a", "parent-1", false);
        ASSERT_TRUE(cold_c1.has_value());
        EXPECT_EQ(cold_c1->child().state, ProgramChildState::Completed);
        ASSERT_EQ(cold_rels.size(), 2U);
        const auto after_cold = codec.scope_stats();

        const auto warm2_c1   = store.load_child_relation_sync("owner-a", "parent-1", "child-1");
        const auto warm2_rels = store.load_child_relations_sync("owner-a", "parent-1", false);
        ASSERT_TRUE(warm2_c1.has_value());
        EXPECT_EQ(warm2_rels.size(), 2U);
        const auto after_warm2 = codec.scope_stats();
        EXPECT_GT(after_warm2.kept, after_cold.kept);
    }

    {
        detail::InMemoryStoreShadowAccess::InternalOptions zero_opts;
        zero_opts.write_format             = 3;
        zero_opts.kept_scopes_budget_bytes = 0;
        auto store                         = detail::InMemoryStoreShadowAccess::make_store(zero_opts);

        auto parent = start_publication_for("parent-zero", digest('1'), digest('2'), relation_parent_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, parent), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(
            store.insert_child_relation_sync("owner-a", "parent-zero", 1, relation_child_for("parent-zero", "child-1"))
                .status,
            ProgramChildRelationStatus::Applied);
        ASSERT_TRUE(store.load_sync("owner-a", "parent-zero").has_value());
        ASSERT_TRUE(store.load_child_relation_head_sync("owner-a", "parent-zero").has_value());
        ASSERT_TRUE(store.load_child_relation_sync("owner-a", "parent-zero", "child-1").has_value());

        const auto stats = InMemoryStoreShadowAccess::storage(store).codec().scope_stats();
        EXPECT_EQ(stats.content_hits, 0U);
        EXPECT_EQ(stats.relation_content_hits, 0U);
        EXPECT_EQ(stats.kept, 0U);
        EXPECT_EQ(stats.kept_streams, 0U);
    }
}

TEST(InMemoryProgramTransitionStoreV3Authority, DataVersionInvalidationOnGcAndDirectStorageMutation) {
    detail::InMemoryStoreShadowAccess::InternalOptions opts;
    opts.write_format = 3;
    auto store        = detail::InMemoryStoreShadowAccess::make_store(opts);

    auto p_keep   = start_publication_for("run-keep", digest('1'), digest('2'), relation_parent_budget(), 10);
    auto p_retire = start_publication_for("run-retire", digest('1'), digest('2'), budget(), 11);
    ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, p_keep), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, p_retire), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(
        store.insert_child_relation_sync("owner-a", "run-keep", 1, relation_child_for("run-keep", "child-k1")).status,
        ProgramChildRelationStatus::Applied);

    const auto& storage     = InMemoryStoreShadowAccess::storage(store);
    const auto  dv_initial  = storage.layout().data_version();
    ASSERT_TRUE(store.load_sync("owner-a", "run-keep").has_value());
    ASSERT_TRUE(store.load_child_relation_sync("owner-a", "run-keep", "child-k1").has_value());
    const auto warm_stats = storage.codec().scope_stats();
    EXPECT_GT(warm_stats.content_hits, 0U);

    ProgramTransitionGcOptions gc_opts;
    gc_opts.retire_run_ids.emplace_back("run-retire");
    const auto gc = store.collect_garbage_sync("owner-a", gc_opts);
    EXPECT_EQ(gc.status, ProgramTransitionGcStatus::Collected);
    EXPECT_GT(storage.layout().data_version(), dv_initial);
    EXPECT_EQ(storage.codec().scope_stats().kept_streams, 0U);

    // First read after GC decodes fresh; second hits the newly populated cache.
    const auto post_gc_cold = store.load_sync("owner-a", "run-keep");
    ASSERT_TRUE(post_gc_cold.has_value());
    const auto after_post_gc_cold = storage.codec().scope_stats();
    EXPECT_GT(after_post_gc_cold.content_decoded, warm_stats.content_decoded);
    ASSERT_TRUE(store.load_sync("owner-a", "run-keep").has_value());
    EXPECT_GT(storage.codec().scope_stats().content_hits, after_post_gc_cold.content_hits);

    // Direct storage mutation via mutable_storage bumps data_version, drops caches/hints, and exposes new state.
    const auto dv_before_tamper = storage.layout().data_version();
    {
        const auto run     = *store.load_sync("owner-a", "run-keep");
        const auto journal = *store.latest_sync("owner-a", "run-keep");
        auto       taken   = detail::transition::prepare_takeover(
            "owner-a", "run-keep", journal.id, run.continuation().fence, run, journal);
        ASSERT_TRUE(taken.has_value());
        detail::memory_v3::MemoryV3Storage& mut = InMemoryStoreShadowAccess::mutable_storage(store);
        const detail::memory_v3::TakeoverWrite write{"owner-a", journal.id, run.continuation().fence, *taken, nullptr};
        detail::memory_v3::Stage               stage = mut.codec().write_takeover(mut.layout(), write);
        ASSERT_TRUE(stage.check().ok());
        ASSERT_TRUE(stage.commit());
    }
    EXPECT_GT(storage.layout().data_version(), dv_before_tamper);
    EXPECT_FALSE(store.own_head_hint("owner-a", "run-keep").has_value());
    const auto after_takeover = store.load_sync("owner-a", "run-keep");
    ASSERT_TRUE(after_takeover.has_value());
    EXPECT_EQ(after_takeover->continuation().fence, 2U);

    // Corrupting a newly staged segment body is detected once caches are cleared.
    InMemoryStoreShadowAccess::set_plan_hook(
        store, [](detail::memory_v3::WritePlan& plan) {
            if (!plan.segments.empty()) plan.segments[0].segment.body = "corrupt-v3-segment-body";
        });
    auto bad_pub = start_publication_for("run-tamper", digest('1'), digest('2'), budget(), 20);
    ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, bad_pub), ProgramTransitionPublishResult::Published);
    InMemoryStoreShadowAccess::set_plan_hook(store, {});
    InMemoryStoreShadowAccess::drop_caches(store);
    EXPECT_THROW((void)store.load_sync("owner-a", "run-tamper"), detail::record_v3::RecordV3Error);
}

#if NEOGRAPH_BUILD_THREADS
TEST(InMemoryProgramTransitionStoreV3Authority, ConcurrentPublishCasAndReaderGcRace) {
    detail::InMemoryStoreShadowAccess::InternalOptions opts;
    opts.write_format = 3;
    auto store        = detail::InMemoryStoreShadowAccess::make_store(opts);

    auto start = start_publication_for("race-run", digest('1'), digest('2'), budget(), 10);
    ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, start), ProgramTransitionPublishResult::Published);

    auto rel_parent = start_publication_for("rel-parent", digest('1'), digest('2'), relation_parent_budget(), 11);
    ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1, rel_parent), ProgramTransitionPublishResult::Published);
    const auto rel_c0 = relation_child_for("rel-parent", "rel-c0");
    ASSERT_EQ(store.insert_child_relation_sync("owner-a", "rel-parent", 1, rel_c0).status,
              ProgramChildRelationStatus::Applied);
    ASSERT_EQ(
        store.insert_child_relation_sync("owner-a", "rel-parent", 1, relation_child_for("rel-parent", "rel-c1")).status,
        ProgramChildRelationStatus::Applied);

    // Seed an independent retired run in the same owner scope for concurrent GC.
    ASSERT_EQ(store.compare_publish_sync("owner-a", {}, 1,
                                         start_publication_for("retire-run", digest('1'), digest('2'), budget(), 12)),
              ProgramTransitionPublishResult::Published);

    constexpr std::size_t kCasWriters      = 4;
    constexpr std::size_t kDistinctWriters = 3;
    constexpr int         kDistinctSteps   = 4;
    std::barrier          gate(kCasWriters + kDistinctWriters + 3);
    std::atomic<int>      winners{0};
    std::atomic<int>      conflicts{0};
    std::atomic<bool>     workers_ok{true};

    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < kCasWriters; ++i) {
        threads.emplace_back([&, i] {
            auto candidate = javascript_command_publication(
                start, javascript_command_entry(1, false, 1),
                20 + static_cast<std::int64_t>(i));
            gate.arrive_and_wait();
            const auto res = store.compare_publish_sync("owner-a", start.journal_record.id, 1, std::move(candidate));
            if (res == ProgramTransitionPublishResult::Published)
                winners.fetch_add(1, std::memory_order_relaxed);
            else if (res == ProgramTransitionPublishResult::Conflict)
                conflicts.fetch_add(1, std::memory_order_relaxed);
        });
    }
    std::vector<std::string> distinct_expected_heads(kDistinctWriters);
    for (std::size_t d = 0; d < kDistinctWriters; ++d) {
        threads.emplace_back([&, d] {
            const std::string run_id = "distinct-" + std::to_string(d);
            gate.arrive_and_wait();
            auto pub = start_publication_for(run_id, digest('1'), digest('2'), budget(),
                                             100 + static_cast<std::int64_t>(d) * 20);
            if (store.compare_publish_sync("owner-a", {}, 1, pub) != ProgramTransitionPublishResult::Published) {
                workers_ok.store(false, std::memory_order_relaxed);
                return;
            }
            for (int step = 1; step < kDistinctSteps; ++step) {
                const auto seq  = static_cast<std::uint64_t>(step);
                const auto cmd  = javascript_command_entry(seq, seq % 2 == 0, (seq + 1) / 2);
                auto       next = javascript_command_publication(
                    pub, cmd, 100 + static_cast<std::int64_t>(d) * 20 + step);
                if (store.compare_publish_sync("owner-a", pub.journal_record.id, 1, next) !=
                    ProgramTransitionPublishResult::Published) {
                    workers_ok.store(false, std::memory_order_relaxed);
                    return;
                }
                pub = std::move(next);
            }
            distinct_expected_heads[d] = pub.journal_record.id;
        });
    }
    threads.emplace_back([&] {
        gate.arrive_and_wait();
        if (store.update_child_relation_sync(
                "owner-a", "rel-parent", 1, std::nullopt,
                relation_child_after(rel_c0, ProgramChildState::Completed))
                .status != ProgramChildRelationStatus::Applied) {
            workers_ok.store(false, std::memory_order_relaxed);
        }
        for (const char* child_id : {"rel-c2", "rel-c3"}) {
            if (store.insert_child_relation_sync("owner-a", "rel-parent", 1,
                                                 relation_child_for("rel-parent", child_id))
                    .status != ProgramChildRelationStatus::Applied) {
                workers_ok.store(false, std::memory_order_relaxed);
            }
        }
    });
    threads.emplace_back([&] {
        gate.arrive_and_wait();
        for (int iter = 0; iter < 16; ++iter) {
            const auto head     = store.load_sync("owner-a", "race-run");
            const auto rel_head = store.load_child_relation_head_sync("owner-a", "rel-parent");
            const auto rel_c0   = store.load_child_relation_sync("owner-a", "rel-parent", "rel-c0");
            const auto rels     = store.load_child_relations_sync("owner-a", "rel-parent", false);
            (void)store.own_head_hint("owner-a", "race-run");
            (void)store.load_events_sync("owner-a", "race-run", 0);
            if (!head || !rel_head || !rel_c0 || rels.size() < 2U) {
                workers_ok.store(false, std::memory_order_relaxed);
            }
        }
    });
    threads.emplace_back([&] {
        gate.arrive_and_wait();
        ProgramTransitionGcOptions gc_opts;
        gc_opts.retire_run_ids.emplace_back("retire-run");
        const auto gc = store.collect_garbage_sync("owner-a", gc_opts);
        if (gc.status != ProgramTransitionGcStatus::Collected &&
            gc.status != ProgramTransitionGcStatus::NothingToCollect) {
            workers_ok.store(false, std::memory_order_relaxed);
        }
    });
    for (auto& t : threads) t.join();

    EXPECT_EQ(winners.load(), 1);
    EXPECT_EQ(conflicts.load(), static_cast<int>(kCasWriters - 1));
    EXPECT_TRUE(workers_ok.load());
    EXPECT_FALSE(store.load_sync("owner-a", "retire-run").has_value());
    for (std::size_t d = 0; d < kDistinctWriters; ++d) {
        const auto loaded = store.latest_sync("owner-a", "distinct-" + std::to_string(d));
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(loaded->id, distinct_expected_heads[d]);
    }
    const auto final_rels = store.load_child_relations_sync("owner-a", "rel-parent", false);
    EXPECT_EQ(final_rels.size(), 4U);
    const auto final_c0 = store.load_child_relation_sync("owner-a", "rel-parent", "rel-c0");
    ASSERT_TRUE(final_c0.has_value());
    EXPECT_EQ(final_c0->child().state, ProgramChildState::Completed);
}
#endif
#endif

}  // namespace
